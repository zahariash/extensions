#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lbug {
namespace fts_extension {

// A query in the 'boolean' syntax:
//   a b            documents with either word
//   +a -b          a is required, b is excluded
//   a AND b, a OR b, a AND NOT b, (a OR b) AND c
//   "a b"          the words next to each other, exactly as written
//   abc*           words that start with abc
//   abc~1, abc~2   words that differ from abc by up to one or two typos
struct QueryNode {
    enum class Type : uint8_t { WORD, PREFIX, FUZZY, PHRASE, GROUP };

    Type type = Type::GROUP;
    // Without the operators around it. Empty for a group.
    std::string text;
    // 1-based character position in the query.
    uint64_t position = 1;
    // Whether '+' or AND requires it, rather than a conjunctive query.
    bool isRequiredByOperator = false;
    // Of a FUZZY node.
    uint32_t maxDistance = 0;

    // A group matches if every required child matches, no excluded child does, and at least one
    // optional child does if nothing is required.
    std::vector<QueryNode> required;
    std::vector<QueryNode> optional;
    std::vector<QueryNode> excluded;
};

struct BooleanQueryParser {
    // Words without an operator are required if conjunctive is set, and optional otherwise.
    static QueryNode parse(const std::string& query, bool conjunctive);

    [[noreturn]] static void throwError(uint64_t position, const std::string& message);
};

} // namespace fts_extension
} // namespace lbug
