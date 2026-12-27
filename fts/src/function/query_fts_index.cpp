#include "function/query_fts_index.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/query/reading_clause/bound_table_function_call.h"
#include "catalog/catalog.h"
#include "catalog/fts_index_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/exception/interrupt.h"
#include "function/boolean_search.h"
#include "function/fts_index_utils.h"
#include "function/fts_postings.h"
#include "function/gds/gds_utils.h"
#include "function/query_fts_bind_data.h"
#include "graph/on_disk_graph.h"
#include "index/fts_index.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_table_function_call.h"
#include "planner/planner.h"
#include "processor/execution_context.h"
#include "re2.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "utils/edit_distance.h"
#include "utils/fts_utils.h"

namespace lbug {
namespace fts_extension {

using namespace storage;
using namespace function;
using namespace binder;
using namespace common;
using namespace planner;

struct DocScore {
    offset_t offset;
    double score;
};

// Keeps the k best documents. Among equal scores the smaller offset is better.
class TopKDocs {
public:
    explicit TopKDocs(uint64_t k) : k{k} {}

    void add(const DocScore& doc) {
        if (heap.size() < k) {
            heap.push(doc);
        } else if (IsBetter{}(doc, heap.top())) {
            heap.pop();
            heap.push(doc);
        }
    }

    bool empty() const { return heap.empty(); }

    bool canAdd(const DocScore& doc) const {
        return heap.size() < k || IsBetter{}(doc, heap.top());
    }

    DocScore popWorst() {
        auto doc = heap.top();
        heap.pop();
        return doc;
    }

    struct IsBetter {
        bool operator()(const DocScore& left, const DocScore& right) const {
            return left.score != right.score ? left.score > right.score :
                                               left.offset < right.offset;
        }
    };

private:
    uint64_t k;
    std::priority_queue<DocScore, std::vector<DocScore>, IsBetter> heap;
};

struct ScoreFTInsertState {
    ValueVector docsVector;
    ValueVector scoreVector;
    std::vector<ValueVector*> vectors;

    ScoreFTInsertState();

    void set(sel_t pos, nodeID_t nodeID, double score) {
        docsVector.setValue(pos, nodeID);
        scoreVector.setValue(pos, score);
    }
    void append(processor::FactorizedTable& table, sel_t numDocs) {
        docsVector.state->getSelVectorUnsafe().setToUnfiltered(numDocs);
        table.append(vectors);
    }
};

ScoreFTInsertState::ScoreFTInsertState()
    : docsVector{LogicalType::INTERNAL_ID()}, scoreVector{LogicalType::DOUBLE()} {
    auto state = std::make_shared<DataChunkState>();
    docsVector.state = state;
    scoreVector.state = state;
    vectors.push_back(&docsVector);
    vectors.push_back(&scoreVector);
}

struct QFTSSharedState : public GDSFuncSharedState {
    common::table_id_t outputTableID;

    QFTSSharedState(std::shared_ptr<processor::FactorizedTable> fTable,
        std::unique_ptr<graph::Graph> graph, common::table_id_t outputTableID)
        : GDSFuncSharedState{std::move(fTable), std::move(graph)}, outputTableID{outputTableID} {}

    // Returns nullptr if every matching document is part of the result.
    virtual TopKDocs* claimLocalTopK() { return nullptr; }

    virtual void finalizeResult() { factorizedTablePool.mergeLocalTables(); }
};

// This sharedState is only used when the user sets the top parameter.
struct QFTSTopKSharedState : public QFTSSharedState {
    std::mutex mtx;
    uint64_t topK = UINT64_MAX;
    std::vector<std::unique_ptr<TopKDocs>> localTopKs;

    QFTSTopKSharedState(std::shared_ptr<processor::FactorizedTable> fTable,
        std::unique_ptr<graph::Graph> graph, common::table_id_t outputTableID)
        : QFTSSharedState{std::move(fTable), std::move(graph), outputTableID} {}

    void setTopK(uint64_t topK_) {
        topK = topK_;
        localTopKs.clear();
    }

    TopKDocs* claimLocalTopK() override {
        std::lock_guard guard{mtx};
        localTopKs.push_back(std::make_unique<TopKDocs>(topK));
        return localTopKs.back().get();
    }

    void finalizeResult() override {
        TopKDocs result{topK};
        for (auto& localTopK : localTopKs) {
            while (!localTopK->empty()) {
                result.add(localTopK->popWorst());
            }
        }
        localTopKs.clear();
        ScoreFTInsertState insertState;
        auto globalTable = factorizedTablePool.getGlobalTable();
        sel_t numDocs = 0;
        while (!result.empty()) {
            const auto doc = result.popWorst();
            insertState.set(numDocs++, nodeID_t{doc.offset, outputTableID}, doc.score);
            if (numDocs == DEFAULT_VECTOR_CAPACITY || result.empty()) {
                insertState.append(*globalTable, numDocs);
                numDocs = 0;
            }
        }
    }
};

// A radix sort, because a common term appears in a large part of all documents.
static void sortByDoc(std::vector<Posting>& postings) {
    constexpr uint32_t BITS_PER_PASS = 11;
    constexpr uint64_t NUM_BUCKETS = 1ull << BITS_PER_PASS;
    offset_t maxOffset = 0;
    auto sorted = true;
    for (auto& posting : postings) {
        sorted &= posting.docOffset >= maxOffset;
        maxOffset = std::max(maxOffset, posting.docOffset);
    }
    if (sorted) {
        return;
    }
    std::vector<Posting> buffer(postings.size());
    for (auto shift = 0u; shift < 64 && (maxOffset >> shift) != 0; shift += BITS_PER_PASS) {
        std::array<uint64_t, NUM_BUCKETS> positions{};
        for (auto& posting : postings) {
            positions[(posting.docOffset >> shift) % NUM_BUCKETS]++;
        }
        std::exclusive_scan(positions.begin(), positions.end(), positions.begin(), uint64_t{0});
        for (auto& posting : postings) {
            buffer[positions[(posting.docOffset >> shift) % NUM_BUCKETS]++] = posting;
        }
        postings.swap(buffer);
    }
}

// A document that matches a query except for its phrases, which are not checked yet.
struct PhraseCandidate {
    // The score is an upper bound.
    DocScore doc;
    offset_t docOffset;
    uint64_t len;
};

struct PhraseCandidates {
    std::mutex mtx;
    std::vector<PhraseCandidate> candidates;
};

// A query in the boolean syntax and what scoring it needs.
struct BooleanScoring {
    const BooleanSearch& search;
    FTSIndex& index;
    main::ClientContext& context;
    // Of the terms of the search. A prefix counts as one term, whatever it expands to.
    std::vector<double> idfs;
    // Set if the phrases are checked later, best documents first.
    PhraseCandidates* phraseCandidates;
};

// Scores the documents of an offset range.
class QFTSVertexCompute final : public VertexCompute {
public:
    QFTSVertexCompute(MemoryManager* mm, QFTSSharedState& sharedState, const Postings& postings,
        const QueryFTSBindData& bindData, uint64_t numQueryTerms,
        catalog::TableCatalogEntry* docsEntry, const BooleanScoring* boolean);

    ~QFTSVertexCompute() override { sharedState.factorizedTablePool.returnLocalTable(localFT); }

    void vertexCompute(offset_t beginOffset, offset_t endOffset, table_id_t) override;

    std::unique_ptr<VertexCompute> copy() override {
        return std::make_unique<QFTSVertexCompute>(mm, sharedState, postings, bindData,
            numQueryTerms, docsEntry, boolean);
    }

    // The final score of a document, with its phrases checked.
    std::optional<double> getScore(const PhraseCandidate& candidate);

private:
    using posting_iterator_t = std::vector<Posting>::const_iterator;

    void scoreDocs(const graph::VertexScanState::Chunk& chunk, posting_iterator_t& posting,
        posting_iterator_t end);
    bool matchesAllQueryTerms(posting_iterator_t begin, posting_iterator_t end);
    double getScore(posting_iterator_t begin, posting_iterator_t end, uint64_t len) const;
    std::optional<double> getBooleanScore(posting_iterator_t begin, posting_iterator_t end,
        uint64_t len, const SearchClause::phrase_matches_t& phraseMatches);
    double getTermScore(double idf, uint64_t tf, uint64_t len) const;

private:
    MemoryManager* mm;
    QFTSSharedState& sharedState;
    const Postings& postings;
    const QueryFTSBindData& bindData;
    uint64_t numQueryTerms;
    catalog::TableCatalogEntry* docsEntry;
    const BooleanScoring* boolean;
    std::vector<uint64_t> termFrequencies;
    std::vector<std::optional<double>> termScores;
    std::unique_ptr<PhraseMatcher> phraseMatcher;
    double k;
    double b;
    bool conjunctive;
    std::vector<double> idfs;
    std::vector<bool> coveredQueryTerms;
    std::unique_ptr<graph::VertexScanState> scanState;
    processor::FactorizedTable* localFT;
    TopKDocs* localTopK;
    ScoreFTInsertState insertState;
};

static constexpr char DOC_LEN_PROP_NAME[] = "len";
static constexpr char DOC_ID_PROP_NAME[] = "docID";

static double getIDF(uint64_t df, uint64_t numDocs) {
    return log10((numDocs - df + 0.5) / (df + 0.5) + 1);
}

QFTSVertexCompute::QFTSVertexCompute(MemoryManager* mm, QFTSSharedState& sharedState,
    const Postings& postings, const QueryFTSBindData& bindData, uint64_t numQueryTerms,
    catalog::TableCatalogEntry* docsEntry, const BooleanScoring* boolean)
    : mm{mm}, sharedState{sharedState}, postings{postings}, bindData{bindData},
      numQueryTerms{numQueryTerms}, docsEntry{docsEntry}, boolean{boolean},
      coveredQueryTerms(numQueryTerms), scanState{sharedState.graph->prepareVertexScan(docsEntry,
                                            {DOC_LEN_PROP_NAME, DOC_ID_PROP_NAME})},
      localFT{sharedState.factorizedTablePool.claimLocalTable(mm)},
      localTopK{sharedState.claimLocalTopK()} {
    auto& params = bindData.optionalParams->constCast<QueryFTSOptionalParams>();
    k = params.k.getParamVal();
    b = params.b.getParamVal();
    conjunctive = params.conjunctive.getParamVal();
    if (boolean) {
        termFrequencies.resize(boolean->search.terms.size());
        termScores.resize(boolean->search.terms.size());
        if (!boolean->search.phrases.empty()) {
            phraseMatcher = std::make_unique<PhraseMatcher>(boolean->context, boolean->index,
                bindData.auxInfo.config, boolean->search.phrases);
        }
        return;
    }
    for (auto term : postings.terms) {
        idfs.push_back(getIDF(term->df, bindData.numDocs));
    }
}

static auto findDoc(std::vector<Posting>::const_iterator begin,
    std::vector<Posting>::const_iterator end, offset_t docOffset) {
    return std::lower_bound(begin, end, docOffset,
        [](const Posting& posting, offset_t offset) { return posting.docOffset < offset; });
}

void QFTSVertexCompute::vertexCompute(offset_t beginOffset, offset_t endOffset, table_id_t) {
    auto posting = findDoc(postings.postings.begin(), postings.postings.end(), beginOffset);
    const auto rangeEnd = findDoc(posting, postings.postings.end(), endOffset);
    while (posting != rangeEnd) {
        // One scan reads the documents that are at most a vector apart.
        const auto scanBegin = posting->docOffset;
        const auto scanEnd = findDoc(posting, rangeEnd, scanBegin + DEFAULT_VECTOR_CAPACITY);
        for (auto chunk : sharedState.graph->scanVertices(scanBegin,
                 std::prev(scanEnd)->docOffset + 1, *scanState)) {
            scoreDocs(chunk, posting, scanEnd);
        }
        posting = scanEnd;
    }
}

void QFTSVertexCompute::scoreDocs(const graph::VertexScanState::Chunk& chunk,
    posting_iterator_t& posting, posting_iterator_t end) {
    const auto nodeIDs = chunk.getNodeIDs();
    const auto docLens = chunk.getProperties<uint64_t>(0);
    const auto docIDs = chunk.getProperties<int64_t>(1);
    sel_t numScoredDocs = 0;
    std::vector<PhraseCandidate> candidates;
    for (auto i = 0u; i < nodeIDs.size() && posting != end; i++) {
        while (posting != end && posting->docOffset < nodeIDs[i].offset) {
            ++posting;
        }
        const auto docBegin = posting;
        while (posting != end && posting->docOffset == nodeIDs[i].offset) {
            ++posting;
        }
        if (docBegin == posting) {
            continue;
        }
        const auto offset = static_cast<offset_t>(docIDs[i]);
        double score = 0;
        if (boolean) {
            const auto checkLater = boolean->phraseCandidates != nullptr;
            if (phraseMatcher) {
                phraseMatcher->setDoc(offset);
            }
            const auto booleanScore = getBooleanScore(docBegin, posting, docLens[i],
                [&](uint32_t phraseIdx, bool isWanted) {
                    return checkLater ? isWanted : phraseMatcher->matches(phraseIdx);
                });
            if (!booleanScore) {
                continue;
            }
            score = *booleanScore;
            if (checkLater) {
                candidates.push_back({{offset, score}, nodeIDs[i].offset, docLens[i]});
                continue;
            }
        } else {
            if (conjunctive && !matchesAllQueryTerms(docBegin, posting)) {
                continue;
            }
            score = getScore(docBegin, posting, docLens[i]);
        }
        if (localTopK) {
            localTopK->add({offset, score});
        } else {
            insertState.set(numScoredDocs++, nodeID_t{offset, sharedState.outputTableID}, score);
        }
    }
    if (numScoredDocs > 0) {
        insertState.append(*localFT, numScoredDocs);
    }
    if (!candidates.empty()) {
        std::lock_guard guard{boolean->phraseCandidates->mtx};
        auto& shared = boolean->phraseCandidates->candidates;
        shared.insert(shared.end(), candidates.begin(), candidates.end());
    }
}

std::optional<double> QFTSVertexCompute::getScore(const PhraseCandidate& candidate) {
    const auto begin =
        findDoc(postings.postings.begin(), postings.postings.end(), candidate.docOffset);
    const auto end = findDoc(begin, postings.postings.end(), candidate.docOffset + 1);
    phraseMatcher->setDoc(candidate.doc.offset);
    return getBooleanScore(begin, end, candidate.len,
        [&](uint32_t phraseIdx, bool) { return phraseMatcher->matches(phraseIdx); });
}

double QFTSVertexCompute::getTermScore(double idf, uint64_t tf, uint64_t len) const {
    const auto lenNorm = k * (1 - b + b * (len / bindData.avgDocLen));
    return idf * (tf * (k + 1) / (tf + lenNorm));
}

std::optional<double> QFTSVertexCompute::getBooleanScore(posting_iterator_t begin,
    posting_iterator_t end, uint64_t len, const SearchClause::phrase_matches_t& phraseMatches) {
    std::fill(termFrequencies.begin(), termFrequencies.end(), 0);
    for (auto posting = begin; posting != end; ++posting) {
        for (auto idx : postings.terms[posting->termIdx]->queryTermIdxs) {
            termFrequencies[idx] += posting->tf;
        }
    }
    for (auto i = 0u; i < termFrequencies.size(); i++) {
        termScores[i] = termFrequencies[i] == 0 ?
                            std::nullopt :
                            std::optional{getTermScore(boolean->idfs[i], termFrequencies[i], len)};
    }
    return boolean->search.root.getScore(termScores, phraseMatches);
}

// A conjunctive query needs every query term matched by one of the doc's terms.
bool QFTSVertexCompute::matchesAllQueryTerms(posting_iterator_t begin, posting_iterator_t end) {
    std::fill(coveredQueryTerms.begin(), coveredQueryTerms.end(), false);
    for (auto posting = begin; posting != end; ++posting) {
        for (auto idx : postings.terms[posting->termIdx]->queryTermIdxs) {
            coveredQueryTerms[idx] = true;
        }
    }
    return std::find(coveredQueryTerms.begin(), coveredQueryTerms.end(), false) ==
           coveredQueryTerms.end();
}

double QFTSVertexCompute::getScore(posting_iterator_t begin, posting_iterator_t end,
    uint64_t len) const {
    double score = 0;
    const auto lenNorm = k * (1 - b + b * (len / bindData.avgDocLen));
    for (auto posting = begin; posting != end; ++posting) {
        score += idfs[posting->termIdx] * ((posting->tf * (k + 1) / (posting->tf + lenNorm)));
    }
    return score;
}

class MatchTermsVertexCompute final : public VertexCompute {
public:
    MatchTermsVertexCompute(matched_terms_t& resTerms, std::vector<VCQueryTerm>& queryTerms,
        const FTSConfig& config,
        std::shared_ptr<std::mutex> resTermsMutex = std::make_shared<std::mutex>())
        : resTerms{resTerms}, queryTerms{queryTerms}, config{config},
          resTermsMutex{std::move(resTermsMutex)} {
        for (auto& queryTerm : queryTerms) {
            ranges.push_back(getRange(queryTerm));
        }
    }
    MatchTermsVertexCompute(const MatchTermsVertexCompute& other) = default;

    void vertexCompute(const graph::VertexScanState::Chunk& chunk) override {
        auto terms = chunk.getProperties<string_t>(0);
        auto dfs = chunk.getProperties<uint64_t>(1);
        auto nodeIds = chunk.getNodeIDs();
        for (auto idx = 0u; idx < queryTerms.size(); idx++) {
            for (auto i = 0u; i < chunk.size(); ++i) {
                if (matches(idx, terms[i].getAsStringView())) {
                    std::lock_guard guard{*resTermsMutex};
                    auto& matchedTerm = resTerms[nodeIds[i].offset];
                    matchedTerm.df = dfs[i];
                    matchedTerm.queryTermIdxs.push_back(idx);
                }
            }
        }
    }
    std::unique_ptr<VertexCompute> copy() override {
        return std::make_unique<MatchTermsVertexCompute>(*this);
    }

private:
    // Every term that matches lies between min and max.
    struct TermRange {
        std::string min;
        std::string max;
    };

    static std::optional<TermRange> getRange(const VCQueryTerm& queryTerm) {
        static constexpr int MAX_BOUND_LENGTH = 16;
        TermRange range;
        if (queryTerm.index() != 1 ||
            !std::get<1>(queryTerm)->PossibleMatchRange(&range.min, &range.max, MAX_BOUND_LENGTH)) {
            return std::nullopt;
        }
        return range;
    }

    bool matches(idx_t idx, std::string_view term) const {
        auto& queryTerm = queryTerms[idx];
        if (auto exact = std::get_if<std::string>(&queryTerm)) {
            return *exact == term;
        }
        // Patterns and typos are about words as written.
        if (config.isStem(term)) {
            return false;
        }
        if (auto fuzzy = std::get_if<FuzzyTerm>(&queryTerm)) {
            return EditDistance::get(fuzzy->text, EditDistance::decode(term), fuzzy->maxDistance) <=
                   fuzzy->maxDistance;
        }
        auto& range = ranges[idx];
        if (range && (term < range->min || term > range->max)) {
            return false;
        }
        return RE2::FullMatch(term, *std::get<1>(queryTerm));
    }

private:
    matched_terms_t& resTerms;
    std::vector<VCQueryTerm>& queryTerms;
    const FTSConfig& config;
    std::vector<std::optional<TermRange>> ranges;
    std::shared_ptr<std::mutex> resTermsMutex;
};

static constexpr char SCORE_PROP_NAME[] = "score";
static constexpr char DOC_FREQUENCY_PROP_NAME[] = "df";
static constexpr char TERM_FREQUENCY_PROP_NAME[] = "tf";
static std::string wildcardToRegex(const std::string& wildcard) {
    std::string regex;
    for (auto start = 0u; start < wildcard.size();) {
        if (wildcard[start] == '*') {
            regex += ".*";
            start++;
        } else if (wildcard[start] == '?') {
            regex += ".";
            start++;
        } else {
            auto end = std::min(wildcard.find_first_of("*?", start), wildcard.size());
            regex += RE2::QuoteMeta(wildcard.substr(start, end - start));
            start = end;
        }
    }
    return regex;
}

static std::vector<VCQueryTerm> getPlainTerms(const std::vector<std::string>& queryTerms) {
    std::vector<VCQueryTerm> result;
    for (auto& queryTerm : queryTerms) {
        if (FTSUtils::hasWildcardPattern(queryTerm)) {
            result.emplace_back(std::make_unique<RE2>(wildcardToRegex(queryTerm)));
        } else {
            result.emplace_back(queryTerm);
        }
    }
    return result;
}

std::vector<VCQueryTerm> getBooleanTerms(const std::vector<SearchTerm>& terms) {
    std::vector<VCQueryTerm> result;
    for (auto& term : terms) {
        if (term.type == SearchTerm::Type::EXACT) {
            result.emplace_back(term.text);
            continue;
        }
        if (term.type == SearchTerm::Type::FUZZY) {
            result.emplace_back(FuzzyTerm{EditDistance::decode(term.text), term.maxDistance});
            continue;
        }
        auto regex = "(?s)" + RE2::QuoteMeta(term.text) + ".*";
        if (!term.stem.empty() && !term.stem.starts_with(term.text)) {
            regex += "|" + RE2::QuoteMeta(term.stem);
        }
        result.emplace_back(std::make_unique<RE2>(regex));
    }
    return result;
}

matched_terms_t getMatchedTerms(main::ClientContext& context,
    processor::ExecutionContext* executionContext, graph::Graph* graph,
    catalog::TableCatalogEntry* termsEntry, const FTSConfig& config,
    std::vector<VCQueryTerm> queryTerms) {
    auto storageManager = StorageManager::Get(context);
    auto tableID = termsEntry->getTableID();
    auto& termsNodeTable = storageManager->getTable(tableID)->cast<NodeTable>();
    auto tx = transaction::Transaction::Get(context);
    auto dfColumnID = termsEntry->getColumnID(DOC_FREQUENCY_PROP_NAME);
    std::vector<LogicalType> vectorTypes;
    vectorTypes.push_back(LogicalType::INTERNAL_ID());
    vectorTypes.push_back(LogicalType::UINT64());
    auto dataChunk = Table::constructDataChunk(MemoryManager::Get(context), std::move(vectorTypes));
    dataChunk.state->getSelVectorUnsafe().setSelSize(1);
    auto nodeIDVector = &dataChunk.getValueVectorMutable(0);
    auto dfVector = &dataChunk.getValueVectorMutable(1);
    auto termsVector = ValueVector(LogicalType::STRING(), MemoryManager::Get(context));
    termsVector.state = dataChunk.state;
    auto nodeTableScanState =
        NodeTableScanState(nodeIDVector, std::vector{dfVector}, dataChunk.state);
    nodeTableScanState.setToTable(transaction::Transaction::Get(context), &termsNodeTable,
        {dfColumnID}, {});
    matched_terms_t matchedTerms;
    const auto hasPattern = std::any_of(queryTerms.begin(), queryTerms.end(),
        [](auto& queryTerm) { return queryTerm.index() != 0; });
    if (hasPattern) {
        auto matchVc = MatchTermsVertexCompute{matchedTerms, queryTerms, config};
        GDSUtils::runVertexCompute(executionContext, GDSDensityState::DENSE, graph, matchVc,
            termsEntry, std::vector<std::string>{"term", DOC_FREQUENCY_PROP_NAME});
    } else {
        for (auto idx = 0u; idx < queryTerms.size(); idx++) {
            termsVector.setValue(0, std::get<0>(queryTerms[idx]));
            offset_t offset = 0;
            if (!termsNodeTable.lookupPK(tx, &termsVector, 0 /* vectorPos */, offset)) {
                continue;
            }
            auto nodeID = nodeID_t{offset, tableID};
            nodeIDVector->setValue(0, nodeID);
            termsNodeTable.initScanState(tx, nodeTableScanState, tableID, offset);
            [[maybe_unused]] auto res = termsNodeTable.lookup(tx, nodeTableScanState);
            auto& matchedTerm = matchedTerms[offset];
            matchedTerm.df = dfVector->getValue<uint64_t>(0);
            matchedTerm.queryTermIdxs.push_back(idx);
        }
    }
    return matchedTerms;
}

static std::vector<std::string> getUniqueTerms(std::vector<std::string> terms) {
    std::unordered_set<std::string> seen;
    std::erase_if(terms, [&](const std::string& term) { return !seen.insert(term).second; });
    return terms;
}

Postings getPostings(main::ClientContext& context, graph::Graph& graph, table_id_t termsTableID,
    const matched_terms_t& matchedTerms) {
    Postings result;
    const auto relInfos = graph.getRelInfos(termsTableID);
    DASSERT(relInfos.size() == 1);
    const auto& relInfo = relInfos[0];
    auto scanState = graph.prepareRelScan(*relInfo.relGroupEntry, relInfo.relTableID,
        relInfo.dstTableID, {TERM_FREQUENCY_PROP_NAME});
    for (auto& [offset, term] : matchedTerms) {
        if (context.interrupted()) {
            throw InterruptException{};
        }
        const auto termIdx = static_cast<uint32_t>(result.terms.size());
        result.terms.push_back(&term);
        for (auto chunk : graph.scanFwd(nodeID_t{offset, termsTableID}, *scanState)) {
            chunk.forEach([&](auto docs, auto properties, auto i) {
                // A document is far too small to contain a term 2^32 times.
                const auto tf = properties[0]->template getValue<uint64_t>(i);
                result.postings.push_back({docs[i].offset, termIdx, static_cast<uint32_t>(tf)});
            });
        }
    }
    sortByDoc(result.postings);
    return result;
}

static std::vector<double> getBooleanIDFs(const Postings& postings, uint64_t numTerms,
    uint64_t numDocs) {
    std::vector<uint64_t> dfs(numTerms, 0);
    std::vector<offset_t> lastDocs(numTerms, INVALID_OFFSET);
    for (auto& posting : postings.postings) {
        for (auto idx : postings.terms[posting.termIdx]->queryTermIdxs) {
            dfs[idx] += lastDocs[idx] != posting.docOffset;
            lastDocs[idx] = posting.docOffset;
        }
    }
    std::vector<double> idfs;
    for (auto df : dfs) {
        idfs.push_back(getIDF(df, numDocs));
    }
    return idfs;
}

// Scoring this many postings takes well under a millisecond, so fewer are scored on this thread.
static constexpr uint64_t MIN_NUM_POSTINGS_FOR_PARALLEL_SCORING = 20000;

// Reading the text of a document is slow, so it stops at the first candidate that cannot be among
// the best documents even if its phrases match.
static void addBestCandidates(main::ClientContext& context, QFTSVertexCompute& vc, TopKDocs& topK,
    std::vector<PhraseCandidate>& candidates) {
    auto isWorse = [](const PhraseCandidate& left, const PhraseCandidate& right) {
        return TopKDocs::IsBetter{}(right.doc, left.doc);
    };
    std::make_heap(candidates.begin(), candidates.end(), isWorse);
    while (!candidates.empty() && topK.canAdd(candidates.front().doc)) {
        if (context.interrupted()) {
            throw InterruptException{};
        }
        std::pop_heap(candidates.begin(), candidates.end(), isWorse);
        if (const auto score = vc.getScore(candidates.back())) {
            topK.add({candidates.back().doc.offset, *score});
        }
        candidates.pop_back();
    }
}

static void scoreMatchedDocs(processor::ExecutionContext* context, QFTSSharedState& sharedState,
    const Postings& postings, const QueryFTSBindData& bindData, uint64_t numQueryTerms,
    catalog::TableCatalogEntry* docsEntry, const BooleanScoring* boolean) {
    auto clientContext = context->clientContext;
    QFTSVertexCompute vc{MemoryManager::Get(*clientContext), sharedState, postings, bindData,
        numQueryTerms, docsEntry, boolean};
    offset_t numScoredDocs = 0;
    if (postings.postings.size() >= MIN_NUM_POSTINGS_FOR_PARALLEL_SCORING) {
        GDSUtils::runVertexCompute(context, GDSDensityState::DENSE, sharedState.graph.get(), vc,
            docsEntry, {} /* propertiesToScan */);
        numScoredDocs = sharedState.graph->getMaxOffset(
            transaction::Transaction::Get(*clientContext), docsEntry->getTableID());
    }
    // Documents this transaction added have offsets far above the number of documents.
    vc.vertexCompute(numScoredDocs, INVALID_OFFSET, docsEntry->getTableID());
    if (boolean && boolean->phraseCandidates) {
        addBestCandidates(*clientContext, vc, *sharedState.claimLocalTopK(),
            boolean->phraseCandidates->candidates);
    }
}

static void runBooleanQuery(processor::ExecutionContext* context, QFTSSharedState& sharedState,
    const QueryFTSBindData& bindData, catalog::TableCatalogEntry* termsEntry,
    catalog::TableCatalogEntry* docsEntry) {
    auto& clientContext = *context->clientContext;
    auto& params = bindData.optionalParams->constCast<QueryFTSOptionalParams>();
    auto& index =
        FTSIndexUtils::getIndex(clientContext, bindData.outputTableID, bindData.indexName);
    const auto search = BooleanSearch::create(clientContext, index, bindData.auxInfo.config,
        bindData.getQuery(clientContext), params.conjunctive.getParamVal());
    auto& graph = *sharedState.graph;
    const auto matchedTerms = getMatchedTerms(clientContext, context, &graph, termsEntry,
        bindData.auxInfo.config, getBooleanTerms(search.terms));
    const auto postings = getPostings(clientContext, graph, termsEntry->getTableID(), matchedTerms);
    PhraseCandidates phraseCandidates;
    const BooleanScoring boolean{search, index, clientContext,
        getBooleanIDFs(postings, search.terms.size(), bindData.numDocs),
        params.topK.isSet() && !search.phrases.empty() ? &phraseCandidates : nullptr};
    scoreMatchedDocs(context, sharedState, postings, bindData, search.terms.size(), docsEntry,
        &boolean);
}

static offset_t tableFunc(const TableFuncInput& input, TableFuncOutput&) {
    auto& clientContext = *input.context->clientContext;
    auto& qFTSBindData = input.bindData->cast<QueryFTSBindData>();
    // The prepared-plan cache reuses this bind data across executions, so re-resolve the
    // index on every execution. This throws when the index was dropped (matching the
    // literal path) and picks up the new backing tables after a recreate.
    qFTSBindData.refreshFromCatalog(&clientContext);
    auto sharedState = input.sharedState->ptrCast<QFTSSharedState>();
    // The cached physical plan also reuses the shared state (and its graph) across
    // executions, so rebuild the graph when the backing tables changed.
    {
        auto cachedEntry = sharedState->graph->getGraphEntry();
        bool stale = cachedEntry->nodeInfos.size() != qFTSBindData.graphEntry.nodeInfos.size() ||
                     cachedEntry->relInfos.size() != qFTSBindData.graphEntry.relInfos.size();
        for (size_t i = 0; !stale && i < cachedEntry->nodeInfos.size(); ++i) {
            if (cachedEntry->nodeInfos[i].entry->getTableID() !=
                qFTSBindData.graphEntry.nodeInfos[i].entry->getTableID()) {
                stale = true;
            }
        }
        for (size_t i = 0; !stale && i < cachedEntry->relInfos.size(); ++i) {
            if (cachedEntry->relInfos[i].entry->getTableID() !=
                qFTSBindData.graphEntry.relInfos[i].entry->getTableID()) {
                stale = true;
            }
        }
        if (stale) {
            sharedState->graph = std::make_unique<graph::OnDiskGraph>(&clientContext,
                qFTSBindData.graphEntry.copy());
            sharedState->outputTableID = qFTSBindData.outputTableID;
        }
    }
    auto graph = sharedState->graph.get();
    auto graphEntry = graph->getGraphEntry();
    auto qFTSOptionalParams = qFTSBindData.optionalParams->constCast<QueryFTSOptionalParams>();
    if (qFTSOptionalParams.topK.isSet()) {
        sharedState->ptrCast<QFTSTopKSharedState>()->setTopK(qFTSOptionalParams.topK.getParamVal());
    }
    auto termsEntry = graphEntry->nodeInfos[0].entry;
    auto docsEntry = graphEntry->nodeInfos[1].entry;
    if (qFTSOptionalParams.syntax.getParamVal() == Syntax::BOOLEAN) {
        runBooleanQuery(input.context, *sharedState, qFTSBindData, termsEntry, docsEntry);
        sharedState->finalizeResult();
        return 0;
    }
    auto queryTerms = getUniqueTerms(qFTSBindData.getQueryTerms(clientContext));
    auto matchedTerms = getMatchedTerms(clientContext, input.context, graph, termsEntry,
        qFTSBindData.auxInfo.config, getPlainTerms(queryTerms));
    const auto postings =
        getPostings(clientContext, *graph, termsEntry->getTableID(), matchedTerms);
    scoreMatchedDocs(input.context, *sharedState, postings, qFTSBindData, queryTerms.size(),
        docsEntry, nullptr /* boolean */);
    sharedState->finalizeResult();
    return 0;
}

static std::string getParamVal(const TableFuncBindInput& input, idx_t idx) {
    if (input.getParam(idx)->expressionType != ExpressionType::LITERAL) {
        throw BinderException{"The table and index name must be literal expressions."};
    }
    return ExpressionUtil::getLiteralValue<std::string>(
        input.getParam(idx)->constCast<LiteralExpression>());
}

static std::unique_ptr<TableFuncBindData> bindFunc(main::ClientContext* context,
    const TableFuncBindInput* input) {
    context->setUseInternalCatalogEntry(true /* useInternalCatalogEntry */);
    // For queryFTS, the table and index name must be given at compile time while the user
    // can give the query at runtime.
    auto inputTableName = getParamVal(*input, 0);
    auto indexName = getParamVal(*input, 1);
    auto query = input->getParam(2);

    auto tableEntry = FTSIndexUtils::bindNodeTable(*context, inputTableName, indexName,
        FTSIndexUtils::IndexOperation::QUERY);
    auto catalog = catalog::Catalog::Get(*context);
    auto transaction = transaction::Transaction::Get(*context);
    auto ftsIndexEntry = catalog->getIndex(transaction, tableEntry->getTableID(), indexName);
    auto entry = catalog->getTableCatalogEntry(transaction, inputTableName);
    auto nodeOutput = GDSFunction::bindNodeOutput(*input, {entry});

    auto termsEntry = catalog->getTableCatalogEntry(transaction,
        FTSUtils::getTermsTableName(tableEntry->getTableID(), indexName));
    auto docsEntry = catalog->getTableCatalogEntry(transaction,
        FTSUtils::getDocsTableName(tableEntry->getTableID(), indexName));
    auto appearsInEntry = catalog->getTableCatalogEntry(transaction,
        FTSUtils::getAppearsInTableName(tableEntry->getTableID(), indexName));
    auto graphEntry = graph::NativeGraphEntry({termsEntry, docsEntry}, {appearsInEntry});

    expression_vector columns;
    auto& docsNode = nodeOutput->constCast<NodeExpression>();
    columns.push_back(docsNode.getInternalID());
    std::string scoreColumnName = SCORE_PROP_NAME;
    if (!input->yieldVariables.empty()) {
        scoreColumnName = GDSFunction::bindColumnName(input->yieldVariables[1], scoreColumnName);
    }
    auto scoreColumn = input->binder->createVariable(scoreColumnName, LogicalType::DOUBLE());
    columns.push_back(scoreColumn);
    auto nodeTable =
        StorageManager::Get(*context)->getTable(ftsIndexEntry->getTableID())->ptrCast<NodeTable>();
    auto index = nodeTable->getIndex(indexName);
    DASSERT(index.has_value());
    auto& ftsIndex = index.value()->cast<FTSIndex>();
    auto [numDocs, avgDocLen] = ftsIndex.getStats(transaction);
    auto bindData = std::make_unique<QueryFTSBindData>(std::move(columns), std::move(graphEntry),
        nodeOutput, std::move(query), ftsIndexEntry->getAuxInfo().cast<FTSIndexAuxInfo>(),
        inputTableName, indexName,
        std::make_unique<QueryFTSOptionalParams>(input->optionalParamsLegacy), numDocs, avgDocLen);
    context->setUseInternalCatalogEntry(false /* useInternalCatalogEntry */);
    return bindData;
}

static void getLogicalPlan(Planner* planner, const BoundReadingClause& readingClause,
    const expression_vector& predicates, LogicalPlan& plan) {
    auto& call = readingClause.constCast<BoundTableFunctionCall>();
    auto bindData = call.getBindData()->constPtrCast<GDSBindData>();
    auto op = std::make_shared<LogicalTableFunctionCall>(call.getTableFunc(), bindData->copy());
    op->computeFactorizedSchema();
    planner->planReadOp(std::move(op), predicates, plan);

    auto nodeOutput = bindData->output[0]->ptrCast<NodeExpression>();
    DASSERT(nodeOutput != nullptr);
    planner->getCardinliatyEstimatorUnsafe().init(*nodeOutput);
    auto scanPlan = planner->getNodePropertyScanPlan(*nodeOutput);
    if (scanPlan.isEmpty()) {
        return;
    }
    expression_vector joinConditions;
    joinConditions.push_back(nodeOutput->getInternalID());
    planner->appendHashJoin(joinConditions, JoinType::INNER, scanPlan, plan, plan);
    plan.getLastOperator()->cast<LogicalHashJoin>().getSIPInfoUnsafe().direction =
        SIPDirection::FORCE_BUILD_TO_PROBE;
}

std::shared_ptr<TableFuncSharedState> initSharedState(const TableFuncInitSharedStateInput& input) {
    auto& bindData = input.bindData->cast<QueryFTSBindData>();
    bindData.refreshFromCatalog(input.context->clientContext);
    auto graph = std::make_unique<graph::OnDiskGraph>(input.context->clientContext,
        bindData.graphEntry.copy());
    if (!bindData.optionalParams->constCast<QueryFTSOptionalParams>().topK.isSet()) {
        // The user does not give a topK parameter, skip topK optimization.
        return std::make_shared<QFTSSharedState>(bindData.getResultTable(), std::move(graph),
            bindData.outputTableID);
    } else {
        return std::make_shared<QFTSTopKSharedState>(bindData.getResultTable(), std::move(graph),
            bindData.outputTableID);
    }
}

function_set QueryFTSFunction::getFunctionSet() {
    function_set result;
    // inputs are tableName, indexName, query
    auto func = std::make_unique<TableFunction>(QueryFTSFunction::name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING,
            LogicalTypeID::STRING});
    func->bindFunc = bindFunc;
    func->tableFunc = tableFunc;
    func->initSharedStateFunc = initSharedState;
    func->initLocalStateFunc = TableFunction::initEmptyLocalState;
    func->canParallelFunc = [] { return false; };
    func->getLogicalPlanFunc = getLogicalPlan;
    func->getPhysicalPlanFunc = GDSFunction::getPhysicalPlan;
    result.push_back(std::move(func));
    return result;
}

} // namespace fts_extension
} // namespace lbug
