#pragma once

#include <functional>
#include <optional>

#include "index/fts_index.h"
#include "index/fts_update_state.h"
#include "utils/boolean_query.h"

namespace regex {
class RE2;
}

namespace lbug {
namespace fts_extension {

// What a query looks up in the dictionary of an index.
struct SearchTerm {
    enum class Type : uint8_t { EXACT, PREFIX, FUZZY };

    Type type;
    std::string text;
    // The indexed form of a prefix, so that "running*" finds what "running" finds.
    std::string stem;
    uint32_t maxDistance = 0;
};

// Words that must follow each other in one property, compared before stemming.
struct SearchPhrase {
    std::vector<std::string> words;
};

// A node of a query after its words were turned into terms.
struct SearchClause {
    // Terms that must all be in the document. Empty for a group. The optional clauses next to them
    // only add to the score.
    std::vector<uint32_t> termIdxs;
    std::optional<uint32_t> phraseIdx;

    std::vector<SearchClause> required;
    std::vector<SearchClause> optional;
    std::vector<SearchClause> excluded;

    bool isEmpty() const { return termIdxs.empty() && required.empty() && optional.empty(); }

    // phraseMatches gets a phrase and whether a match can make the document match (true) or
    // exclude it (false).
    using phrase_matches_t = std::function<bool(uint32_t phraseIdx, bool isWanted)>;

    // Returns no score if the document doesn't match. A term that is not in the document has no
    // score.
    std::optional<double> getScore(const std::vector<std::optional<double>>& termScores,
        const phrase_matches_t& phraseMatches, bool isWanted = true) const;
};

// A word, prefix or phrase of a query, for explaining how it was understood.
struct SearchedWord {
    // As written in the query, with its quotes or '*'.
    std::string text;
    bool isExcluded;
    // Its words before stemming, without stopwords.
    std::vector<std::string> words;
    SearchClause clause;
    // Why nothing is searched for. Empty if the clause is used.
    std::string whyIgnored;
};

struct BooleanSearch {
    std::vector<SearchedWord> words;
    std::vector<SearchTerm> terms;
    std::vector<SearchPhrase> phrases;
    SearchClause root;

    static BooleanSearch create(main::ClientContext& context, FTSIndex& index,
        const FTSConfig& config, const std::string& query, bool conjunctive);
};

// Stems words and leaves out stopwords, like indexing a document does.
std::vector<std::string> getIndexedTerms(main::ClientContext& context, FTSIndex& index,
    const FTSConfig& config, std::vector<std::string> words);

// Checks the text of a document for the phrases of a query.
class PhraseMatcher {
public:
    PhraseMatcher(main::ClientContext& context, FTSIndex& index, const FTSConfig& config,
        const std::vector<SearchPhrase>& phrases);
    ~PhraseMatcher();

    void setDoc(common::offset_t nodeOffset);
    bool matches(uint32_t phraseIdx);

private:
    void readDoc();

private:
    transaction::Transaction* transaction;
    FTSIndex& index;
    const FTSConfig& config;
    const std::vector<SearchPhrase>& phrases;
    std::unique_ptr<regex::RE2> ignorePattern;
    std::shared_ptr<common::DataChunkState> state;
    common::ValueVector nodeIDVector;
    IndexTableState tableState;
    common::offset_t nodeOffset = common::INVALID_OFFSET;
    bool isDocRead = false;
    std::vector<std::vector<std::string>> properties;
};

} // namespace fts_extension
} // namespace lbug
