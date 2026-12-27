#pragma once

#include <unordered_map>
#include <variant>

#include "function/boolean_search.h"
#include "graph/graph.h"
#include "processor/execution_context.h"
#include "re2.h"

namespace lbug {
namespace fts_extension {

// A dictionary term the query matched. A wildcard can match many dictionary terms, and one
// dictionary term can match several query terms ("foo" matches both "foo" and "fo*").
struct MatchedTerm {
    uint64_t df = 0;
    std::vector<uint32_t> queryTermIdxs;
};
using matched_terms_t = std::unordered_map<common::offset_t, MatchedTerm>;

// A matched term in a document. termIdx refers to Postings::terms.
struct Posting {
    common::offset_t docOffset;
    uint32_t termIdx;
    uint32_t tf;
};

struct Postings {
    std::vector<const MatchedTerm*> terms;
    // Sorted by document.
    std::vector<Posting> postings;
};

struct FuzzyTerm {
    std::u32string text;
    uint32_t maxDistance;
};

// A term, a pattern that matches a whole term, or a term with typos.
using VCQueryTerm = std::variant<std::string, std::unique_ptr<regex::RE2>, FuzzyTerm>;

std::vector<VCQueryTerm> getBooleanTerms(const std::vector<SearchTerm>& terms);

// Looks the query terms up in the dictionary of an index.
matched_terms_t getMatchedTerms(main::ClientContext& context,
    processor::ExecutionContext* executionContext, graph::Graph* graph,
    catalog::TableCatalogEntry* termsEntry, const FTSConfig& config,
    std::vector<VCQueryTerm> queryTerms);

Postings getPostings(main::ClientContext& context, graph::Graph& graph,
    common::table_id_t termsTableID, const matched_terms_t& matchedTerms);

} // namespace fts_extension
} // namespace lbug
