#include "function/tokenize.h"

#include "binder/expression/expression_util.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "common/types/string_t.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "cppjieba/Jieba.hpp"
#include "expression_evaluator/expression_evaluator_utils.h"
#include "function/scalar_function.h"
#include "re2.h"
#include "utils/fts_utils.h"
#include "utils/unicode_tokenizer.h"
#include <format>

namespace lbug {
namespace fts_extension {

using namespace function;
using namespace common;

struct JiebaBindData final : public FunctionBindData {
    std::shared_ptr<const cppjieba::Jieba> jieba;

    JiebaBindData(common::logical_type_vec_t paramTypes,
        std::shared_ptr<const cppjieba::Jieba> jieba)
        : FunctionBindData{std::move(paramTypes),
              common::LogicalType::LIST(common::LogicalType::STRING())},
          jieba{std::move(jieba)} {}

    std::unique_ptr<FunctionBindData> copy() const override {
        return std::make_unique<JiebaBindData>(copyVector(paramTypes), jieba);
    }
};

static void addTokensToVector(const std::vector<std::string>& tokens, list_entry_t& result,
    common::ValueVector& resultVector) {
    result = ListVector::addList(&resultVector, tokens.size());
    for (auto i = 0u; i < tokens.size(); i++) {
        ListVector::getDataVector(&resultVector)->setValue(result.offset + i, tokens[i]);
    }
}

struct JiebaTokenizer {
    static void operation(string_t& text, string_t& /*tokenizerName*/, string_t& /*extraParam*/,
        list_entry_t& result, common::ValueVector& resultVector, void* dataPtr) {
        std::vector<std::string> tokens;
        auto bindData = reinterpret_cast<JiebaBindData*>(dataPtr);
        bindData->jieba->CutForSearch(text.getAsString(), tokens);
        addTokensToVector(tokens, result, resultVector);
    }
};

template<bool STRIP_ACCENTS>
struct UnicodeTokenizerOperation {
    static void operation(string_t& text, string_t& /*tokenizerName*/, string_t& tokenChars,
        list_entry_t& result, common::ValueVector& resultVector, void* /*dataPtr*/) {
        addTokensToVector(
            UnicodeTokenizer::tokenize(text.getAsString(), tokenChars.getAsString(), STRIP_ACCENTS),
            result, resultVector);
    }
};

struct SimpleTokenizer {
    static void operation(string_t& text, string_t& /*tokenizerName*/, string_t& /*extraParam*/,
        list_entry_t& result, common::ValueVector& resultVector, void* /*dataPtr*/) {
        auto tokens =
            StringUtils::split(text.getAsString(), " ", true /* ignoreEmptyStringParts */);
        addTokensToVector(tokens, result, resultVector);
    }
};

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    if (input.arguments[1]->expressionType != ExpressionType::LITERAL) {
        throw BinderException{"The tokenizer parameter must be a literal expression."};
    }
    if (input.arguments[2]->expressionType != ExpressionType::LITERAL) {
        throw BinderException{"The third argument of TOKENIZE must be a literal expression."};
    }
    auto value = evaluator::ExpressionEvaluatorUtils::evaluateConstantExpression(input.arguments[1],
        input.context);
    auto tokenizer = common::StringUtils::getLower(value.getValue<std::string>());
    if (tokenizer == "jieba") {
        std::string dictDir = evaluator::ExpressionEvaluatorUtils::evaluateConstantExpression(
            input.arguments[2], input.context)
                                  .getValue<std::string>();
        auto jieba = FTSUtils::getCachedJieba(dictDir);
        input.definition->ptrCast<ScalarFunction>()->execFunc =
            ScalarFunction::TernaryRegexExecFunction<string_t, string_t, string_t, list_entry_t,
                JiebaTokenizer>;
        return std::make_unique<JiebaBindData>(
            binder::ExpressionUtil::getDataTypes(input.arguments), std::move(jieba));
    } else if (tokenizer == UnicodeTokenizer::NAME ||
               tokenizer == UnicodeTokenizer::NAME_WITHOUT_ACCENTS) {
        if (input.arguments[2]->getDataType().getLogicalTypeID() != LogicalTypeID::STRING) {
            throw BinderException{std::format("Argument 3 of TOKENIZE must be a STRING, not {}.",
                input.arguments[2]->getDataType().toString())};
        }
        UnicodeTokenizer::validateTokenChars(
            evaluator::ExpressionEvaluatorUtils::evaluateConstantExpression(input.arguments[2],
                input.context)
                .getValue<std::string>());
        input.definition->ptrCast<ScalarFunction>()->execFunc =
            tokenizer == UnicodeTokenizer::NAME ?
                ScalarFunction::TernaryRegexExecFunction<string_t, string_t, string_t, list_entry_t,
                    UnicodeTokenizerOperation<false>> :
                ScalarFunction::TernaryRegexExecFunction<string_t, string_t, string_t, list_entry_t,
                    UnicodeTokenizerOperation<true>>;
        return FunctionBindData::getSimpleBindData(input.arguments,
            LogicalType::LIST(LogicalType::STRING()));
    } else if (tokenizer == "simple" || tokenizer == "") {
        input.definition->ptrCast<ScalarFunction>()->execFunc =
            ScalarFunction::TernaryRegexExecFunction<string_t, string_t, string_t, list_entry_t,
                SimpleTokenizer>;
        return FunctionBindData::getSimpleBindData(input.arguments,
            LogicalType::LIST(LogicalType::STRING()));
    } else {
        throw BinderException{Tokenizer::getUnsupportedMessage(tokenizer)};
    }
}

function::function_set TokenizeFunction::getFunctionSet() {
    function_set result;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING,
            LogicalTypeID::STRING},
        LogicalTypeID::LIST);
    function->bindFunc = bindFunc;
    result.push_back(std::move(function));
    return result;
}

} // namespace fts_extension
} // namespace lbug
