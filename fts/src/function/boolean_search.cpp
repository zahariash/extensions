#include "function/boolean_search.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

#include "main/client_context.h"
#include "re2.h"
#include "storage/buffer_manager/memory_manager.h"
#include "transaction/transaction.h"
#include "utils/edit_distance.h"
#include "utils/fts_utils.h"
#include <format>

namespace lbug {
namespace fts_extension {

using namespace lbug::common;
using namespace lbug::storage;
using namespace lbug::transaction;

std::optional<double> SearchClause::getScore(const std::vector<std::optional<double>>& termScores,
    const phrase_matches_t& phraseMatches, bool isWanted) const {
    double score = 0;
    for (auto idx : termIdxs) {
        if (!termScores[idx]) {
            return std::nullopt;
        }
        score += *termScores[idx];
    }
    if (phraseIdx && !phraseMatches(*phraseIdx, isWanted)) {
        return std::nullopt;
    }
    for (auto& clause : required) {
        const auto clauseScore = clause.getScore(termScores, phraseMatches, isWanted);
        if (!clauseScore) {
            return std::nullopt;
        }
        score += *clauseScore;
    }
    auto matchesOptional = false;
    for (auto& clause : optional) {
        if (const auto clauseScore = clause.getScore(termScores, phraseMatches, isWanted)) {
            matchesOptional = true;
            score += *clauseScore;
        }
    }
    if (termIdxs.empty() && required.empty() && !optional.empty() && !matchesOptional) {
        return std::nullopt;
    }
    for (auto& clause : excluded) {
        if (clause.getScore(termScores, phraseMatches, !isWanted)) {
            return std::nullopt;
        }
    }
    return score;
}

static std::vector<std::string> getWords(std::string text, const FTSConfig& config,
    const RE2& ignorePattern) {
    FTSUtils::normalizeQuery(text, ignorePattern);
    auto words = FTSUtils::tokenizeString(text, config, false /* isQuery */);
    std::erase_if(words, [](const std::string& word) { return word.empty(); });
    return words;
}

std::vector<std::string> getIndexedTerms(main::ClientContext& context, FTSIndex& index,
    const FTSConfig& config, std::vector<std::string> words) {
    return FTSUtils::stemTerms(std::move(words), config, MemoryManager::Get(context),
        index.getInternalTableInfo().stopWordsTable, Transaction::Get(context),
        true /* isConjunctive */, false /* isQuery */);
}

namespace {

class SearchBuilder {
public:
    SearchBuilder(main::ClientContext& context, FTSIndex& index, const FTSConfig& config,
        BooleanSearch& search)
        : context{context}, index{index}, config{config}, ignorePattern{config.ignorePattern},
          search{search} {}

    // Returns nothing if no part of the node can be searched for, e.g. for a stopword.
    std::optional<SearchClause> build(const QueryNode& node, bool isRequired, bool isExcluded);

private:
    SearchClause buildGroup(const QueryNode& node, bool isExcluded);
    SearchClause buildWord(const QueryNode& node, bool isRequired);
    SearchClause buildPrefix(const QueryNode& node);
    SearchClause buildPhrase(const QueryNode& node, bool isRequired);
    SearchClause buildFuzzy(const QueryNode& node);

    // Requires all words that are not stopwords.
    void addWords(SearchClause& clause, const std::vector<std::string>& words);
    // Adds to the score of documents that have the word as written.
    void addOriginal(SearchClause& clause, const std::string& word);
    uint32_t addTerm(SearchTerm term);
    void validateSearchable(const QueryNode& node, bool isRequired) const;

private:
    main::ClientContext& context;
    FTSIndex& index;
    const FTSConfig& config;
    const RE2 ignorePattern;
    BooleanSearch& search;
    std::map<std::tuple<SearchTerm::Type, std::string, uint32_t>, uint32_t> termIdxs;
    std::map<std::vector<std::string>, uint32_t> phraseIdxs;
};

} // namespace

std::optional<SearchClause> SearchBuilder::build(const QueryNode& node, bool isRequired,
    bool isExcluded) {
    if (node.type == QueryNode::Type::GROUP) {
        auto group = buildGroup(node, isExcluded);
        return group.isEmpty() ? std::nullopt : std::optional{std::move(group)};
    }
    search.words.push_back({node.text, isExcluded, {}, {}, ""});
    SearchClause clause;
    switch (node.type) {
    case QueryNode::Type::WORD:
        clause = buildWord(node, isRequired);
        break;
    case QueryNode::Type::PREFIX:
        search.words.back().text += "*";
        clause = buildPrefix(node);
        break;
    case QueryNode::Type::FUZZY:
        search.words.back().text += "~" + std::to_string(node.maxDistance);
        clause = buildFuzzy(node);
        break;
    case QueryNode::Type::PHRASE:
        search.words.back().text = "\"" + node.text + "\"";
        clause = buildPhrase(node, isRequired);
        break;
    default:
        UNREACHABLE_CODE;
    }
    search.words.back().clause = clause;
    // Ignoring an operator returns documents that the query ruled out.
    if (clause.isEmpty() && (isExcluded || node.isRequiredByOperator)) {
        BooleanQueryParser::throwError(node.position,
            std::format("'{}' cannot be {}, because it has only stopwords or characters that this "
                        "index does not store. Leave it out, or filter with CONTAINS.",
                node.text, isExcluded ? "excluded" : "required"));
    }
    return clause.isEmpty() ? std::nullopt : std::optional{std::move(clause)};
}

// Identifies what a word, prefix or phrase searches for.
static std::vector<uint32_t> getKey(const SearchClause& clause) {
    auto key = clause.termIdxs;
    key.push_back(clause.phraseIdx ? *clause.phraseIdx + 1 : 0);
    for (auto& original : clause.optional) {
        key.insert(key.end(), original.termIdxs.begin(), original.termIdxs.end());
    }
    return key;
}

SearchClause SearchBuilder::buildGroup(const QueryNode& node, bool isExcluded) {
    SearchClause result;
    // A repeated word doesn't count twice.
    std::set<std::vector<uint32_t>> seen;
    auto addAll = [&](const std::vector<QueryNode>& nodes, std::vector<SearchClause>& clauses,
                      bool isRequired) {
        for (auto& child : nodes) {
            auto clause = build(child, isRequired, isExcluded);
            if (clause &&
                (child.type == QueryNode::Type::GROUP || seen.insert(getKey(*clause)).second)) {
                clauses.push_back(std::move(*clause));
            }
        }
    };
    addAll(node.required, result.required, true /* isRequired */);
    addAll(node.optional, result.optional, false /* isRequired */);
    for (auto& child : node.excluded) {
        if (auto clause = build(child, true /* isRequired */, !isExcluded)) {
            result.excluded.push_back(std::move(*clause));
        }
    }
    if (result.isEmpty() && !result.excluded.empty()) {
        BooleanQueryParser::throwError(node.position,
            "apart from excluded words, this has only stopwords or characters that this index does "
            "not store. Add another word.");
    }
    return result;
}

SearchClause SearchBuilder::buildWord(const QueryNode& node, bool isRequired) {
    auto words = getWords(node.text, config, ignorePattern);
    if (words.empty()) {
        validateSearchable(node, isRequired);
        search.words.back().whyIgnored = "not stored by this index";
        return {};
    }
    SearchClause clause;
    addWords(clause, words);
    if (clause.isEmpty()) {
        search.words.back().whyIgnored = "stopword";
    }
    return clause;
}

SearchClause SearchBuilder::buildPrefix(const QueryNode& node) {
    static constexpr uint64_t MIN_PREFIX_LENGTH = 2;
    // Splitting the text together with the '*' shows whether its last word reaches the '*'.
    auto text = node.text + "*";
    FTSUtils::normalizeQuery(text, ignorePattern, true /* protectWildcardChars */);
    auto words = FTSUtils::tokenizeString(text, config, true /* isQuery */);
    std::erase_if(words, [](const std::string& word) { return word.empty(); });
    if (config.tokenizer == "jieba" && words.size() > 1 && words.back() == "*") {
        // It always makes '*' a word of its own.
        words.pop_back();
        words.back() += "*";
    }
    if (words.empty() || words.back() == "*") {
        BooleanQueryParser::throwError(node.position,
            std::format("'{}*' ends with a character that this index does not store.", node.text));
    }
    auto prefix = words.back().substr(0, words.back().size() - 1);
    words.pop_back();
    if (EditDistance::decode(prefix).size() < MIN_PREFIX_LENGTH) {
        BooleanQueryParser::throwError(node.position,
            std::format("'{}*' needs at least {} characters before the '*'.", prefix,
                MIN_PREFIX_LENGTH));
    }
    SearchClause clause;
    addWords(clause, words);
    std::string stem;
    if (!config.keepOriginal) {
        auto stems = getIndexedTerms(context, index, config, {prefix});
        stem = stems.empty() ? "" : std::move(stems[0]);
    }
    search.words.back().words.push_back(prefix);
    clause.termIdxs.push_back(
        addTerm({SearchTerm::Type::PREFIX, std::move(prefix), std::move(stem)}));
    return clause;
}

SearchClause SearchBuilder::buildFuzzy(const QueryNode& node) {
    static constexpr uint32_t MIN_LENGTHS[] = {3, 6};
    if (!config.keepOriginal && config.stemmer != "none") {
        BooleanQueryParser::throwError(node.position,
            std::format("'~{}' needs an index that stores words as written. Create it with "
                        "keep_original := true or stemmer := 'none'.",
                node.maxDistance));
    }
    const auto words = getWords(node.text, config, ignorePattern);
    if (words.size() != 1) {
        BooleanQueryParser::throwError(node.position,
            std::format("'~{}' works only after a single word, but this index splits '{}' into {}.",
                node.maxDistance, node.text, words.size()));
    }
    const auto minLength = MIN_LENGTHS[node.maxDistance - 1];
    if (EditDistance::decode(words[0]).size() < minLength) {
        BooleanQueryParser::throwError(node.position,
            std::format("'~{}' needs a word of at least {} characters.", node.maxDistance,
                minLength));
    }
    search.words.back().words = words;
    SearchClause clause;
    clause.termIdxs.push_back(addTerm({SearchTerm::Type::FUZZY, words[0], "", node.maxDistance}));
    addOriginal(clause, words[0]);
    return clause;
}

static void addTermIdx(SearchClause& clause, uint32_t termIdx) {
    if (std::find(clause.termIdxs.begin(), clause.termIdxs.end(), termIdx) ==
        clause.termIdxs.end()) {
        clause.termIdxs.push_back(termIdx);
    }
}

SearchClause SearchBuilder::buildPhrase(const QueryNode& node, bool isRequired) {
    auto words = getWords(node.text, config, ignorePattern);
    if (words.empty()) {
        validateSearchable(node, isRequired);
        search.words.back().whyIgnored = "not stored by this index";
        return {};
    }
    SearchClause clause;
    if (config.keepOriginal) {
        for (auto& word : FTSUtils::removeStopWords(words, config, MemoryManager::Get(context),
                 index.getInternalTableInfo().stopWordsTable, Transaction::Get(context))) {
            search.words.back().words.push_back(word);
            addTermIdx(clause, addTerm({SearchTerm::Type::EXACT, word, ""}));
        }
    } else {
        addWords(clause, words);
    }
    if (clause.termIdxs.empty()) {
        BooleanQueryParser::throwError(node.position,
            std::format("the phrase \"{}\" has only stopwords or characters that this index does "
                        "not store. Add another word, or filter with CONTAINS.",
                node.text));
    }
    const auto [it, isNew] = phraseIdxs.try_emplace(words, search.phrases.size());
    if (isNew) {
        search.phrases.push_back({std::move(words)});
    }
    clause.phraseIdx = it->second;
    return clause;
}

void SearchBuilder::addWords(SearchClause& clause, const std::vector<std::string>& words) {
    for (auto& word : words) {
        for (auto& term : getIndexedTerms(context, index, config, {word})) {
            search.words.back().words.push_back(word);
            addTermIdx(clause, addTerm({SearchTerm::Type::EXACT, std::move(term), ""}));
            if (config.keepOriginal) {
                addOriginal(clause, word);
            }
        }
    }
}

void SearchBuilder::addOriginal(SearchClause& clause, const std::string& word) {
    SearchClause original;
    original.termIdxs.push_back(addTerm({SearchTerm::Type::EXACT, word, ""}));
    clause.optional.push_back(std::move(original));
}

uint32_t SearchBuilder::addTerm(SearchTerm term) {
    // The stem of a prefix follows from its text.
    const auto [it, isNew] = termIdxs.try_emplace(
        std::tuple{term.type, term.text, term.maxDistance}, search.terms.size());
    if (isNew) {
        search.terms.push_back(std::move(term));
    }
    return it->second;
}

// Dropping an optional word only affects the ranking. Dropping a required or excluded one returns
// documents that the query ruled out.
void SearchBuilder::validateSearchable(const QueryNode& node, bool isRequired) const {
    if (isRequired) {
        BooleanQueryParser::throwError(node.position,
            std::format("this index does not store '{}', because its tokenizer or ignore_pattern "
                        "removes it. Leave it out, or filter with CONTAINS.",
                node.text));
    }
}

BooleanSearch BooleanSearch::create(main::ClientContext& context, FTSIndex& index,
    const FTSConfig& config, const std::string& query, bool conjunctive) {
    const auto node = BooleanQueryParser::parse(query, conjunctive);
    BooleanSearch search;
    auto root = SearchBuilder{context, index, config, search}.build(node,
        conjunctive /* isRequired */, false /* isExcluded */);
    if (!root) {
        BooleanQueryParser::throwError(node.position,
            "it has only stopwords or characters that this index does not store.");
    }
    search.root = std::move(*root);
    return search;
}

PhraseMatcher::PhraseMatcher(main::ClientContext& context, FTSIndex& index, const FTSConfig& config,
    const std::vector<SearchPhrase>& phrases)
    : transaction{Transaction::Get(context)}, index{index}, config{config}, phrases{phrases},
      ignorePattern{std::make_unique<RE2>(config.ignorePattern)},
      state{DataChunkState::getSingleValueDataChunkState()},
      nodeIDVector{LogicalType::INTERNAL_ID(), MemoryManager::Get(context), state},
      tableState{MemoryManager::Get(context), transaction, index.getInternalTableInfo(),
          index.getIndexInfo().columnIDs, nodeIDVector, state} {}

PhraseMatcher::~PhraseMatcher() = default;

void PhraseMatcher::setDoc(offset_t offset) {
    nodeOffset = offset;
    isDocRead = false;
}

void PhraseMatcher::readDoc() {
    const auto table = index.getInternalTableInfo().table;
    nodeIDVector.setValue(0, nodeID_t{nodeOffset, table->getTableID()});
    table->initScanState(transaction, *tableState.scanState, table->getTableID(), nodeOffset);
    [[maybe_unused]] const auto found = table->lookup(transaction, *tableState.scanState);
    DASSERT(found);
    properties.clear();
    for (auto vector : tableState.indexVectors) {
        const auto pos = vector->state->getSelVector()[0];
        if (!vector->isNull(pos)) {
            properties.push_back(
                getWords(vector->getValue<string_t>(pos).getAsString(), config, *ignorePattern));
        }
    }
    isDocRead = true;
}

bool PhraseMatcher::matches(uint32_t phraseIdx) {
    if (!isDocRead) {
        readDoc();
    }
    auto& words = phrases[phraseIdx].words;
    return std::any_of(properties.begin(), properties.end(), [&](auto& property) {
        return std::search(property.begin(), property.end(), words.begin(), words.end()) !=
               property.end();
    });
}

} // namespace fts_extension
} // namespace lbug
