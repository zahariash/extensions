#include "api_test/api_test.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

TEST_F(ApiTest, PrepareFTSTest) {
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/fts/build/libfts.lbug_extension")))
                    ->isSuccess());
#endif
    ASSERT_TRUE(
        conn->query("CALL CREATE_FTS_INDEX('person', 'personIdx', ['fName'])")->isSuccess());
    auto prepared =
        conn->prepare("CALL QUERY_FTS_INDEX('person', 'personIdx', $q) RETURN node.ID, score;");
    auto preparedResult = TestHelper::convertResultToString(
        *conn->execute(prepared.get(), std::make_pair(std::string("q"), std::string("alice"))));
    auto nonPreparedResult = TestHelper::convertResultToString(*conn->query(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice') RETURN node.ID, score;"));
    sortAndCheckTestResults(preparedResult, nonPreparedResult);

    // The query parameter has to be a literal/parameter expression.
    prepared = conn->prepare("MATCH (d:person) CALL QUERY_FTS_INDEX('person', 'personIdx', "
                             "d.fName) RETURN node.ID, score;");
    auto result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Binder exception: d.fName has type PROPERTY but LITERAL,PARAMETER,PATTERN was expected.");

    // User must have to give a value when executing the QUERY_FTS_INDEX.
    prepared =
        conn->prepare("CALL QUERY_FTS_INDEX('person', 'personIdx', $1) RETURN node.ID, score;");
    result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Parameter 1 not found.");

    // Table name can't be a parameter expression.
    prepared =
        conn->prepare("CALL QUERY_FTS_INDEX($3, 'personIdx', 'alice') RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), std::string("person")));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Binder exception: The table and index name must be literal expressions.");

    // TOP-K can be a parameter expression.
    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', top:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), 1));
    ASSERT_TRUE(result->isSuccess());

    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', top:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), std::string("1")));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Binder exception: Expression 1 has data type STRING but "
                                         "expected UINT64. Implicit cast is not supported.");

    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', top:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Parameter 3 not found.");

    // K can be a parameter expression.
    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', k:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), 0.29));
    ASSERT_TRUE(result->isSuccess());

    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', k:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), std::string("0.77")));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Binder exception: Expression 0.77 has data type STRING but "
        "expected DOUBLE. Implicit cast is not supported.");

    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', k:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Parameter 3 not found.");

    // B can be a parameter expression.
    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', b:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), 0.88));
    ASSERT_TRUE(result->isSuccess());

    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', k:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), std::string("0.99")));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Binder exception: Expression 0.99 has data type STRING but "
        "expected DOUBLE. Implicit cast is not supported.");

    prepared = conn->prepare(
        "CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', b:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Parameter 3 not found.");

    // conjunctive can be a parameter expression.
    prepared = conn->prepare("CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', "
                             "conjunctive:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), true));
    ASSERT_TRUE(result->isSuccess());

    prepared = conn->prepare("CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', "
                             "conjunctive:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get(), std::make_pair(std::string("3"), 5));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Binder exception: Expression 5 has data type INT32 but "
                                         "expected BOOL. Implicit cast is not supported.");

    prepared = conn->prepare("CALL QUERY_FTS_INDEX('person', 'personIdx', 'alice', "
                             "conjunctive:=$3) RETURN node.ID, score;");
    result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Parameter 3 not found.");
}

// The bind data and shared state of a prepared statement are reused, so nothing of one query may be
// left in the next one.
TEST_F(ApiTest, PrepareBooleanFTSTest) {
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/fts/build/libfts.lbug_extension")))
                    ->isSuccess());
#endif
    ASSERT_TRUE(
        conn->query("CALL CREATE_FTS_INDEX('person', 'personIdx', ['fName'])")->isSuccess());
    const std::string search = "CALL QUERY_FTS_INDEX('person', 'personIdx', {}, syntax := "
                               "'boolean', top := 5) RETURN node.ID, score;";
    const std::string explain = "CALL FTS_EXPLAIN('person', 'personIdx', {}) RETURN *;";
    for (auto& statement : {search, explain}) {
        auto prepared = conn->prepare(std::vformat(statement, std::make_format_args("$q")));
        for (std::string query : {"alice OR bob", "\"alice\"", "alice -alice bob", "car*"}) {
            auto result = conn->execute(prepared.get(), std::make_pair(std::string("q"), query));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
            ASSERT_GT(result->getNumTuples(), 0);
            const auto literal = "'" + query + "'";
            auto expected = conn->query(std::vformat(statement, std::make_format_args(literal)));
            auto actualRows = TestHelper::convertResultToString(*result);
            auto expectedRows = TestHelper::convertResultToString(*expected);
            sortAndCheckTestResults(actualRows, expectedRows);
        }
        auto result =
            conn->execute(prepared.get(), std::make_pair(std::string("q"), std::string("alice)")));
        ASSERT_EQ(result->getErrorMessage(),
            "Binder exception: Invalid full text query at position 6: ')' has no matching '('.");
    }
}

} // namespace testing
} // namespace lbug
