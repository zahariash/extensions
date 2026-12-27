#include "function/fts_explain.h"

#include <algorithm>
#include <mutex>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "catalog/catalog.h"
#include "catalog/fts_index_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/exception/interrupt.h"
#include "function/fts_index_utils.h"
#include "function/fts_postings.h"
#include "function/gds/gds_utils.h"
#include "function/query_fts_bind_data.h"
#include "function/table/bind_input.h"
#include "graph/on_disk_graph.h"
#include "storage/storage_manager.h"
#include "utils/edit_distance.h"
#include "utils/fts_utils.h"
#include <format>

namespace lbug {
namespace fts_extension {

using namespace lbug::common;
using namespace lbug::function;
using namespace lbug::binder;
using namespace lbug::storage;

struct ExplainFTSBindData final : TableFuncBindData {
    std::string tableName;
    std::string indexName;
    std::shared_ptr<Expression> query;

    ExplainFTSBindData(expression_vector columns, std::string tableName, std::string indexName,
        std::shared_ptr<Expression> query, std::unique_ptr<OptionalParams> params)
        : TableFuncBindData{std::move(columns)}, tableName{std::move(tableName)},
          indexName{std::move(indexName)}, query{std::move(query)} {
        optionalParams = std::move(params);
    }
    ExplainFTSBindData(const ExplainFTSBindData& other) = default;

    std::unique_ptr<TableFuncBindData> copy() const override {
        return std::make_unique<ExplainFTSBindData>(*this);
    }
};

struct ExplainedPart {
    std::string part;
    std::vector<std::string> terms;
    uint64_t numDocs;
    std::string note;
    std::vector<std::string> similar;
};

struct ExplainFTSLocalState final : TableFuncLocalState {
    bool isDone = false;
    std::vector<ExplainedPart> parts;
    size_t numPartsOutput = 0;
};

static std::unique_ptr<TableFuncBindData> bindFunc(main::ClientContext* context,
    const TableFuncBindInput* input) {
    auto tableName = input->getLiteralVal<std::string>(0);
    auto indexName = input->getLiteralVal<std::string>(1);
    FTSIndexUtils::bindNodeTable(*context, tableName, indexName,
        FTSIndexUtils::IndexOperation::QUERY);
    std::vector<std::string> names{"part", "terms", "documents", "note", "similar"};
    std::vector<LogicalType> types;
    types.push_back(LogicalType::STRING());
    types.push_back(LogicalType::LIST(LogicalType::STRING()));
    types.push_back(LogicalType::UINT64());
    types.push_back(LogicalType::STRING());
    types.push_back(LogicalType::LIST(LogicalType::STRING()));
    names = TableFunction::extractYieldVariables(names, input->yieldVariables);
    auto columns = input->binder->createVariables(names, types);
    return std::make_unique<ExplainFTSBindData>(std::move(columns), std::move(tableName),
        std::move(indexName), input->getParam(2),
        std::make_unique<QueryFTSOptionalParams>(input->optionalParamsLegacy));
}

namespace {

struct SimilarTerm {
    std::string term;
    uint32_t distance;
    uint64_t numDocs;

    bool operator<(const SimilarTerm& other) const {
        return std::tie(distance, other.numDocs, term) <
               std::tie(other.distance, numDocs, other.term);
    }
};

// Finds the terms of the dictionary closest to words that it doesn't contain.
class SimilarTermsVertexCompute final : public VertexCompute {
public:
    struct Search {
        // The word and its indexed form.
        std::vector<std::u32string> spellings;
        uint32_t maxDistance;
        std::vector<SimilarTerm> result;
    };

    SimilarTermsVertexCompute(std::vector<Search>& searches, const FTSConfig& config,
        std::shared_ptr<std::mutex> mtx)
        : searches{searches}, config{config}, mtx{std::move(mtx)} {}

    void vertexCompute(const graph::VertexScanState::Chunk& chunk) override {
        const auto terms = chunk.getProperties<string_t>(0);
        const auto dfs = chunk.getProperties<uint64_t>(1);
        for (auto i = 0u; i < chunk.size(); i++) {
            if (config.isStem(terms[i].getAsStringView())) {
                continue;
            }
            const auto term = EditDistance::decode(terms[i].getAsStringView());
            for (auto& search : searches) {
                auto distance = search.maxDistance + 1;
                for (auto& spelling : search.spellings) {
                    distance =
                        std::min(distance, EditDistance::get(spelling, term, search.maxDistance));
                }
                if (distance <= search.maxDistance) {
                    std::lock_guard guard{*mtx};
                    search.result.push_back({terms[i].getAsString(), distance, dfs[i]});
                }
            }
        }
    }

    std::unique_ptr<VertexCompute> copy() override {
        return std::make_unique<SimilarTermsVertexCompute>(searches, config, mtx);
    }

private:
    std::vector<Search>& searches;
    const FTSConfig& config;
    std::shared_ptr<std::mutex> mtx;
};

class Explainer {
public:
    Explainer(processor::ExecutionContext* executionContext, const ExplainFTSBindData& bindData);

    std::vector<ExplainedPart> explain();

private:
    void countDocs(const Postings& postings, std::vector<ExplainedPart>& parts);
    void addSimilarTerms(std::vector<ExplainedPart>& parts);

private:
    processor::ExecutionContext* executionContext;
    main::ClientContext& context;
    FTSIndex& index;
    FTSConfig config;
    std::unique_ptr<graph::OnDiskGraph> graph;
    catalog::TableCatalogEntry* termsEntry;
    catalog::TableCatalogEntry* docsEntry;
    std::string query;
    BooleanSearch search;
};

} // namespace

static FTSIndex& getIndex(main::ClientContext& context, const ExplainFTSBindData& bindData) {
    const auto tableEntry = FTSIndexUtils::bindNodeTable(context, bindData.tableName,
        bindData.indexName, FTSIndexUtils::IndexOperation::QUERY);
    return FTSIndexUtils::getIndex(context, tableEntry->getTableID(), bindData.indexName);
}

Explainer::Explainer(processor::ExecutionContext* executionContext,
    const ExplainFTSBindData& bindData)
    : executionContext{executionContext}, context{*executionContext->clientContext},
      index{getIndex(context, bindData)} {
    const auto catalog = catalog::Catalog::Get(context);
    const auto transaction = transaction::Transaction::Get(context);
    const auto tableID = index.getIndexInfo().tableID;
    config = catalog->getIndex(transaction, tableID, bindData.indexName)
                 ->getAuxInfo()
                 .cast<FTSIndexAuxInfo>()
                 .config;
    auto getEntry = [&](const std::string& name) {
        return catalog->getTableCatalogEntry(transaction, name, true /* useInternal */);
    };
    termsEntry = getEntry(FTSUtils::getTermsTableName(tableID, bindData.indexName));
    docsEntry = getEntry(FTSUtils::getDocsTableName(tableID, bindData.indexName));
    auto appearsInEntry = getEntry(FTSUtils::getAppearsInTableName(tableID, bindData.indexName));
    graph = std::make_unique<graph::OnDiskGraph>(&context,
        graph::NativeGraphEntry({termsEntry, docsEntry}, {appearsInEntry}));
    query = ExpressionUtil::evaluateLiteral<std::string>(&context, bindData.query,
        LogicalType::STRING());
    auto& params = bindData.optionalParams->constCast<QueryFTSOptionalParams>();
    if (params.syntax.isSet() && params.syntax.getParamVal() != Syntax::BOOLEAN) {
        throw BinderException{"FTS_EXPLAIN explains queries in the 'boolean' syntax only."};
    }
    search = BooleanSearch::create(context, index, config, query, params.conjunctive.getParamVal());
}

static std::string getDisplayedTerm(const SearchTerm& term, const FTSConfig& config) {
    switch (term.type) {
    case SearchTerm::Type::PREFIX:
        return term.text + "*";
    case SearchTerm::Type::FUZZY:
        return std::format("{}~{}", term.text, term.maxDistance);
    default:
        return config.isStem(term.text) ? term.text.substr(1) : term.text;
    }
}

std::vector<ExplainedPart> Explainer::explain() {
    std::vector<ExplainedPart> parts;
    parts.push_back({query, {}, 0, "", {}});
    for (auto& word : search.words) {
        ExplainedPart part{word.text, {}, 0, "", {}};
        for (auto idx : word.clause.termIdxs) {
            auto& term = search.terms[idx];
            part.terms.push_back(getDisplayedTerm(term, config));
        }
        if (!word.whyIgnored.empty()) {
            part.note = "ignored: " + word.whyIgnored;
        } else if (word.isExcluded) {
            part.note = "excluded";
        }
        parts.push_back(std::move(part));
    }
    const auto matchedTerms = getMatchedTerms(context, executionContext, graph.get(), termsEntry,
        config, getBooleanTerms(search.terms));
    countDocs(getPostings(context, *graph, termsEntry->getTableID(), matchedTerms), parts);
    addSimilarTerms(parts);
    const auto storesStems = config.stemmer != "none" && !config.keepOriginal;
    for (auto i = 1u; i < parts.size(); i++) {
        auto& part = parts[i];
        if (storesStems && part.numDocs == 0 && part.part.ends_with('*') && part.note.empty()) {
            part.note = "this index stores stems; keep_original := true finds all prefixes";
        }
    }
    return parts;
}

void Explainer::countDocs(const Postings& postings, std::vector<ExplainedPart>& parts) {
    PhraseMatcher phraseMatcher{context, index, config, search.phrases};
    auto phraseMatches = [&](uint32_t phraseIdx, bool) { return phraseMatcher.matches(phraseIdx); };
    const auto scanState = graph->prepareVertexScan(docsEntry, {"docID"});
    std::vector<std::optional<double>> termScores;
    auto& all = postings.postings;
    for (auto begin = all.begin(); begin != all.end();) {
        if (context.interrupted()) {
            throw InterruptException{};
        }
        const auto docOffset = begin->docOffset;
        termScores.assign(search.terms.size(), std::nullopt);
        for (; begin != all.end() && begin->docOffset == docOffset; ++begin) {
            for (auto idx : postings.terms[begin->termIdx]->queryTermIdxs) {
                termScores[idx] = 1;
            }
        }
        if (!search.phrases.empty()) {
            for (auto chunk : graph->scanVertices(docOffset, docOffset + 1, *scanState)) {
                phraseMatcher.setDoc(chunk.getProperties<int64_t>(0)[0]);
            }
        }
        parts[0].numDocs += search.root.getScore(termScores, phraseMatches).has_value();
        for (auto i = 0u; i < search.words.size(); i++) {
            auto& clause = search.words[i].clause;
            parts[i + 1].numDocs +=
                !clause.isEmpty() && clause.getScore(termScores, phraseMatches).has_value();
        }
    }
}

void Explainer::addSimilarTerms(std::vector<ExplainedPart>& parts) {
    static constexpr auto MAX_NUM_SIMILAR_TERMS = 3u;
    static constexpr auto MIN_LENGTH = 4u;
    static constexpr auto MIN_LENGTH_FOR_TWO_TYPOS = 9u;
    std::vector<SimilarTermsVertexCompute::Search> searches;
    std::vector<uint32_t> partIdxs;
    for (auto i = 0u; i < search.words.size(); i++) {
        auto& part = parts[i + 1];
        if (part.numDocs > 0) {
            continue;
        }
        for (auto& word : search.words[i].words) {
            auto spelling = EditDistance::decode(word);
            if (spelling.size() < MIN_LENGTH) {
                continue;
            }
            const auto maxDistance = spelling.size() < MIN_LENGTH_FOR_TWO_TYPOS ? 1u : 2u;
            searches.push_back({{std::move(spelling)}, maxDistance, {}});
            // An index without the original words can only compare stems.
            for (auto& term : getIndexedTerms(context, index, config, {word})) {
                searches.back().spellings.push_back(EditDistance::decode(term));
            }
            partIdxs.push_back(i + 1);
        }
    }
    if (searches.empty()) {
        return;
    }
    SimilarTermsVertexCompute vc{searches, config, std::make_shared<std::mutex>()};
    GDSUtils::runVertexCompute(executionContext, GDSDensityState::DENSE, graph.get(), vc,
        termsEntry, std::vector<std::string>{"term", "df"});
    for (auto i = 0u; i < searches.size(); i++) {
        auto& result = searches[i].result;
        // A word of the query that is in the index is not a typo.
        if (std::any_of(result.begin(), result.end(),
                [](const SimilarTerm& term) { return term.distance == 0; })) {
            continue;
        }
        std::sort(result.begin(), result.end());
        for (auto j = 0u; j < std::min<size_t>(result.size(), MAX_NUM_SIMILAR_TERMS); j++) {
            auto& term = result[j].term;
            // Searching for a stem would stem it again, so it is suggested as a prefix.
            const auto findsItself = config.keepOriginal || getIndexedTerms(context, index, config,
                                                                {term}) == std::vector{term};
            parts[partIdxs[i]].similar.push_back(findsItself ? term : term + "*");
        }
    }
}

static void setList(ValueVector& vector, uint64_t pos, const std::vector<std::string>& values) {
    const auto entry = ListVector::addList(&vector, values.size());
    vector.setValue(pos, entry);
    for (auto i = 0u; i < values.size(); i++) {
        ListVector::getDataVector(&vector)->setValue(entry.offset + i, values[i]);
    }
}

static offset_t tableFunc(const TableFuncInput& input, TableFuncOutput& output) {
    auto& state = *input.localState->ptrCast<ExplainFTSLocalState>();
    if (!state.isDone) {
        state.parts =
            Explainer{input.context, *input.bindData->constPtrCast<ExplainFTSBindData>()}.explain();
        state.isDone = true;
    }
    const auto numRows =
        std::min<uint64_t>(state.parts.size() - state.numPartsOutput, DEFAULT_VECTOR_CAPACITY);
    for (auto i = 0u; i < numRows; i++) {
        auto& part = state.parts[state.numPartsOutput + i];
        output.dataChunk.getValueVectorMutable(0).setValue(i, part.part);
        setList(output.dataChunk.getValueVectorMutable(1), i, part.terms);
        output.dataChunk.getValueVectorMutable(2).setValue(i, part.numDocs);
        output.dataChunk.getValueVectorMutable(3).setValue(i, part.note);
        setList(output.dataChunk.getValueVectorMutable(4), i, part.similar);
    }
    state.numPartsOutput += numRows;
    return numRows;
}

function_set ExplainFTSFunction::getFunctionSet() {
    function_set result;
    auto func = std::make_unique<TableFunction>(name,
        std::vector{LogicalTypeID::STRING, LogicalTypeID::STRING, LogicalTypeID::STRING});
    func->bindFunc = bindFunc;
    func->tableFunc = tableFunc;
    func->initSharedStateFunc = [](const TableFuncInitSharedStateInput&) {
        return std::make_shared<TableFuncSharedState>();
    };
    func->initLocalStateFunc = [](const TableFuncInitLocalStateInput&) {
        return std::make_unique<ExplainFTSLocalState>();
    };
    func->canParallelFunc = [] { return false; };
    result.push_back(std::move(func));
    return result;
}

} // namespace fts_extension
} // namespace lbug
