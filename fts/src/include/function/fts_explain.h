#pragma once

#include "function/table/table_function.h"

namespace lbug {
namespace fts_extension {

// CALL FTS_EXPLAIN(table, index, query) shows how QUERY_FTS_INDEX reads a query in the boolean
// syntax: a row for the whole query, then one per word.
struct ExplainFTSFunction {
    static constexpr const char* name = "FTS_EXPLAIN";

    static function::function_set getFunctionSet();
};

} // namespace fts_extension
} // namespace lbug
