#include "function/fts_config.h"

#include <optional>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "common/string_utils.h"
#include "function/stem.h"
#include "re2.h"
#include "transaction/transaction.h"
#include "utils/fts_utils.h"
#include "utils/unicode_tokenizer.h"
#include <format>

namespace lbug {
namespace fts_extension {

static constexpr std::string_view UNICODE_STEMMER_SUFFIX = "+unicode";

[[noreturn]] static void throwUnknownOptions() {
    throw common::BinderException{"This full text search index uses options that this version of "
                                  "the fts extension doesn't know. Use a newer version."};
}

void Stemmer::validate(const std::string& stemmer) {
    if (stemmer.ends_with(UNICODE_STEMMER_SUFFIX)) {
        throwUnknownOptions();
    }
    StemFunction::validateStemmer(stemmer);
}

StopWordsTableInfo::StopWordsTableInfo()
    : stopWords{StopWords::DEFAULT_VALUE}, tableName{FTSUtils::getDefaultStopWordsTableName()},
      source{StopWordsSource::DEFAULT} {}

const std::unordered_set<std::string>& StopWords::getDefaultStopWords() {
    static const std::unordered_set<std::string> defaultStopWords = {"a", "a's", "able", "about",
        "above", "according", "accordingly", "across", "actually", "after", "afterwards", "again",
        "against", "ain't", "all", "allow", "allows", "almost", "alone", "along", "already", "also",
        "although", "always", "am", "among", "amongst", "an", "and", "another", "any", "anybody",
        "anyhow", "anyone", "anything", "anyway", "anyways", "anywhere", "apart", "appear",
        "appreciate", "appropriate", "are", "aren't", "around", "as", "aside", "ask", "asking",
        "associated", "at", "available", "away", "awfully", "b", "be", "became", "because",
        "become", "becomes", "becoming", "been", "before", "beforehand", "behind", "being",
        "believe", "below", "beside", "besides", "best", "better", "between", "beyond", "both",
        "brief", "but", "by", "c", "c'mon", "c's", "came", "can", "can't", "cannot", "cant",
        "cause", "causes", "certain", "certainly", "changes", "clearly", "co", "com", "come",
        "comes", "concerning", "consequently", "consider", "considering", "contain", "containing",
        "contains", "corresponding", "could", "couldn't", "course", "currently", "d", "definitely",
        "described", "despite", "did", "didn't", "different", "do", "does", "doesn't", "doing",
        "don't", "done", "down", "downwards", "during", "e", "each", "edu", "eg", "eight", "either",
        "else", "elsewhere", "enough", "entirely", "especially", "et", "etc", "even", "ever",
        "every", "everybody", "everyone", "everything", "everywhere", "ex", "exactly", "example",
        "except", "f", "far", "few", "fifth", "first", "five", "followed", "following", "follows",
        "for", "former", "formerly", "forth", "four", "from", "further", "furthermore", "g", "get",
        "gets", "getting", "given", "gives", "go", "goes", "going", "gone", "got", "gotten",
        "greetings", "h", "had", "hadn't", "happens", "hardly", "has", "hasn't", "have", "haven't",
        "having", "he", "he's", "hello", "help", "hence", "her", "here", "here's", "hereafter",
        "hereby", "herein", "hereupon", "hers", "herself", "hi", "him", "himself", "his", "hither",
        "hopefully", "how", "howbeit", "however", "i", "i'd", "i'll", "i'm", "i've", "ie", "if",
        "ignored", "immediate", "in", "inasmuch", "inc", "indeed", "indicate", "indicated",
        "indicates", "inner", "insofar", "instead", "into", "inward", "is", "isn't", "it", "it'd",
        "it'll", "it's", "its", "itself", "j", "just", "k", "keep", "keeps", "kept", "know",
        "knows", "known", "l", "last", "lately", "later", "latter", "latterly", "least", "less",
        "lest", "let", "let's", "like", "liked", "likely", "little", "look", "looking", "looks",
        "ltd", "m", "mainly", "many", "may", "maybe", "me", "mean", "meanwhile", "merely", "might",
        "more", "moreover", "most", "mostly", "much", "must", "my", "myself", "n", "name", "namely",
        "nd", "near", "nearly", "necessary", "need", "needs", "neither", "never", "nevertheless",
        "new", "next", "nine", "no", "nobody", "non", "none", "noone", "nor", "normally", "not",
        "nothing", "novel", "now", "nowhere", "o", "obviously", "of", "off", "often", "oh", "ok",
        "okay", "old", "on", "once", "one", "ones", "only", "onto", "or", "other", "others",
        "otherwise", "ought", "our", "ours", "ourselves", "out", "outside", "over", "overall",
        "own", "p", "particular", "particularly", "per", "perhaps", "placed", "please", "plus",
        "possible", "presumably", "probably", "provides", "q", "que", "quite", "qv", "r", "rather",
        "rd", "re", "really", "reasonably", "regarding", "regardless", "regards", "relatively",
        "respectively", "right", "s", "said", "same", "saw", "say", "saying", "says", "second",
        "secondly", "see", "seeing", "seem", "seemed", "seeming", "seems", "seen", "self", "selves",
        "sensible", "sent", "serious", "seriously", "seven", "several", "shall", "she", "should",
        "shouldn't", "since", "six", "so", "some", "somebody", "somehow", "someone", "something",
        "sometime", "sometimes", "somewhat", "somewhere", "soon", "sorry", "specified", "specify",
        "specifying", "still", "sub", "such", "sup", "sure", "t", "t's", "take", "taken", "tell",
        "tends", "th", "than", "thank", "thanks", "thanx", "that", "that's", "thats", "the",
        "their", "theirs", "them", "themselves", "then", "thence", "there", "there's", "thereafter",
        "thereby", "therefore", "therein", "theres", "thereupon", "these", "they", "they'd",
        "they'll", "they're", "they've", "think", "third", "this", "thorough", "thoroughly",
        "those", "though", "three", "through", "throughout", "thru", "thus", "to", "together",
        "too", "took", "toward", "towards", "tried", "tries", "truly", "try", "trying", "twice",
        "two", "u", "un", "under", "unfortunately", "unless", "unlikely", "until", "unto", "up",
        "upon", "us", "use", "used", "useful", "uses", "using", "usually", "uucp", "v", "value",
        "various", "very", "via", "viz", "vs", "w", "want", "wants", "was", "wasn't", "way", "we",
        "we'd", "we'll", "we're", "we've", "welcome", "well", "went", "were", "weren't", "what",
        "what's", "whatever", "when", "whence", "whenever", "where", "where's", "whereafter",
        "whereas", "whereby", "wherein", "whereupon", "wherever", "whether", "which", "while",
        "whither", "who", "who's", "whoever", "whole", "whom", "whose", "why", "will", "willing",
        "wish", "with", "within", "without", "won't", "wonder", "would", "wouldn't", "x", "y",
        "yes", "yet", "you", "you'd", "you'll", "you're", "you've", "your", "yours", "yourself",
        "yourselves", "z", "zero"};
    return defaultStopWords;
};

std::string IgnorePattern::getDefault(const std::string& tokenizer) {
    return tokenizer == UnicodeTokenizer::NAME ? MATCH_NOTHING : DEFAULT_VALUE;
}

void IgnorePattern::validate(const std::string& ignorePattern) {
    const RE2 regexPattern(ignorePattern);
    if (!regexPattern.ok()) {
        throw common::BinderException{
            std::format("An error occurred while compiling the regex: \"{}\"."
                        "\nError: \"{}\".",
                ignorePattern, regexPattern.error())};
    }
}

StopWordsTableInfo StopWords::bind(main::ClientContext& context, common::table_id_t tableID,
    const std::string& indexName, const std::string& stopWords) {
    auto catalog = catalog::Catalog::Get(context);
    if (stopWords == DEFAULT_VALUE) {
        return StopWordsTableInfo{stopWords, FTSUtils::getDefaultStopWordsTableName(),
            StopWordsSource::DEFAULT};
    } else if (catalog->containsTable(transaction::Transaction::Get(context), stopWords)) {
        auto entry =
            catalog->getTableCatalogEntry(transaction::Transaction::Get(context), stopWords);
        if (entry->getTableType() != common::TableType::NODE) {
            throw common::BinderException{"The stop words table must be a node table."};
        }
        auto& nodeTableEntry = entry->constCast<catalog::NodeTableCatalogEntry>();
        if (nodeTableEntry.getNumProperties() != 1 ||
            nodeTableEntry.getPrimaryKeyDefinition().getType() != common::LogicalType::STRING()) {
            throw common::BinderException{
                "The stop words table must have exactly one string column."};
        }
        return StopWordsTableInfo{stopWords,
            FTSUtils::getNonDefaultStopWordsTableName(tableID, indexName), StopWordsSource::TABLE};
    } else {
        if (!common::VirtualFileSystem::GetUnsafe(context)->fileOrPathExists(stopWords, &context)) {
            throw common::BinderException{
                std::format("Given stopwords: '{}' is not a node table name nor a valid file path.",
                    stopWords)};
        }
        return StopWordsTableInfo{stopWords,
            FTSUtils::getNonDefaultStopWordsTableName(tableID, indexName), StopWordsSource::FILE};
    }
}

// Builds without the unicode tokenizer would index new rows with the simple one. They also drop
// config fields they don't know when they rewrite the catalog. So the options are stored inside
// existing fields, and the suffix on the stemmer makes those builds refuse to use the index:
//   stemmer = "english+unicode", tokenizer = "unicode@1;strip_accents;keep_original;token_chars=-_"
// strip_accents and keep_original are only there if they are set.
static std::string getStoredUnicodeTokenizer(bool stripAccents, bool keepOriginal) {
    return std::format("{}@{};{}{}{}=", UnicodeTokenizer::NAME, UnicodeTokenizer::VERSION,
        stripAccents ? std::string{StripAccents::NAME} + ";" : "",
        keepOriginal ? std::string{KeepOriginal::NAME} + ";" : "", TokenChars::NAME);
}

// Returns nothing for options or a version this build doesn't know.
static std::optional<FTSConfig> decodeUnicodeOptions(const std::string& stemmer,
    const std::string& tokenizer) {
    if (!stemmer.ends_with(UNICODE_STEMMER_SUFFIX)) {
        return std::nullopt;
    }
    for (auto stripAccents : {false, true}) {
        for (auto keepOriginal : {false, true}) {
            const auto stored = getStoredUnicodeTokenizer(stripAccents, keepOriginal);
            if (tokenizer.starts_with(stored)) {
                FTSConfig config;
                config.stemmer = stemmer.substr(0, stemmer.size() - UNICODE_STEMMER_SUFFIX.size());
                config.tokenizer = UnicodeTokenizer::NAME;
                config.tokenChars = tokenizer.substr(stored.size());
                config.keepOriginal = keepOriginal;
                config.stripAccents = stripAccents;
                return config;
            }
        }
    }
    return std::nullopt;
}

// EXPORT DATABASE of a build without the unicode tokenizer writes the options as they are stored.
static std::optional<FTSConfig> getOptionsOfOlderExport(
    const function::optional_params_t& optionalParams) {
    std::string stemmer;
    std::string tokenizer;
    for (auto& [name, value] : optionalParams) {
        const auto lowerCaseName = common::StringUtils::getLower(name);
        if (value.getDataType().getLogicalTypeID() != common::LogicalTypeID::STRING) {
            continue;
        }
        if (Stemmer::NAME == lowerCaseName) {
            stemmer = value.getValue<std::string>();
        } else if (Tokenizer::NAME == lowerCaseName) {
            tokenizer = value.getValue<std::string>();
        }
    }
    return decodeUnicodeOptions(stemmer, tokenizer);
}

CreateFTSConfig::CreateFTSConfig(main::ClientContext& context, common::table_id_t tableID,
    const std::string& indexName, const function::optional_params_t& optionalParams) {
    auto hasIgnorePattern = false;
    const auto exported = getOptionsOfOlderExport(optionalParams);
    for (auto& [name, value] : optionalParams) {
        auto lowerCaseName = common::StringUtils::getLower(name);
        if (exported && (Stemmer::NAME == lowerCaseName || Tokenizer::NAME == lowerCaseName)) {
            continue;
        }
        if (Stemmer::NAME == lowerCaseName) {
            value.validateType(Stemmer::TYPE);
            stemmer = common::StringUtils::getLower(value.getValue<std::string>());
            Stemmer::validate(stemmer);
        } else if (StopWords::NAME == lowerCaseName) {
            value.validateType(StopWords::TYPE);
            stopWordsTableInfo =
                StopWords::bind(context, tableID, indexName, value.getValue<std::string>());
        } else if (IgnorePattern::NAME == lowerCaseName) {
            value.validateType(IgnorePattern::TYPE);
            ignorePattern = value.getValue<std::string>();
            // Wildcard characters ('*' and '?') are protected from the ignore pattern during
            // query normalization (see FTSUtils::normalizeQuery), so the same pattern is used
            // for indexing and for queries.
            ignorePatternQuery = ignorePattern;
            IgnorePattern::validate(ignorePattern);
            hasIgnorePattern = true;
        } else if (lowerCaseName == "tokenizer") {
            value.validateType(common::LogicalTypeID::STRING);
            tokenizerInfo.tokenizer = common::StringUtils::getLower(value.getValue<std::string>());
            Tokenizer::validate(tokenizerInfo.tokenizer);
        } else if (lowerCaseName == "jieba_dict_dir") {
            value.validateType(common::LogicalTypeID::STRING);
            // NOTE: dictionary paths are case-sensitive on some filesystems, so the
            // value must be used verbatim (only the parameter *name* is lowercased).
            tokenizerInfo.jiebaDictDir = value.getValue<std::string>();
        } else if (StripAccents::NAME == lowerCaseName) {
            value.validateType(StripAccents::TYPE);
            tokenizerInfo.stripAccents = value.getValue<bool>();
        } else if (KeepOriginal::NAME == lowerCaseName) {
            value.validateType(KeepOriginal::TYPE);
            keepOriginal = value.getValue<bool>();
        } else if (TokenChars::NAME == lowerCaseName) {
            value.validateType(TokenChars::TYPE);
            tokenizerInfo.tokenChars = value.getValue<std::string>();
            UnicodeTokenizer::validateTokenChars(tokenizerInfo.tokenChars);
        } else {
            throw common::BinderException{"Unrecognized optional parameter: " + name};
        }
    }
    if (exported) {
        stemmer = exported->stemmer;
        tokenizerInfo.tokenizer = exported->tokenizer;
        tokenizerInfo.tokenChars = exported->tokenChars;
        keepOriginal = exported->keepOriginal;
        tokenizerInfo.stripAccents = exported->stripAccents;
        Stemmer::validate(stemmer);
    }
    if (tokenizerInfo.tokenizer == UnicodeTokenizer::NAME) {
        if (!hasIgnorePattern || ignorePattern.empty()) {
            ignorePattern = IgnorePattern::MATCH_NOTHING;
            ignorePatternQuery = ignorePattern;
        }
    } else if (!tokenizerInfo.tokenChars.empty()) {
        throw common::BinderException{"token_chars requires tokenizer := 'unicode'."};
    }
    if (tokenizerInfo.stripAccents && tokenizerInfo.tokenizer != UnicodeTokenizer::NAME) {
        throw common::BinderException{"strip_accents requires tokenizer := 'unicode'."};
    }
    if (keepOriginal && tokenizerInfo.tokenizer != UnicodeTokenizer::NAME) {
        throw common::BinderException{"keep_original requires tokenizer := 'unicode'."};
    }
    if (keepOriginal && stemmer == "none") {
        throw common::BinderException{
            "keep_original requires a stemmer. With stemmer := 'none' the index already stores "
            "words as written."};
    }
}

FTSConfig CreateFTSConfig::getFTSConfig() const {
    return FTSConfig{stemmer, stopWordsTableInfo.tableName, stopWordsTableInfo.stopWords,
        ignorePattern, ignorePatternQuery, tokenizerInfo.tokenizer, tokenizerInfo.jiebaDictDir,
        tokenizerInfo.tokenChars, keepOriginal, tokenizerInfo.stripAccents};
}

void FTSConfig::serialize(common::Serializer& serializer) const {
    const auto isUnicode = tokenizer == UnicodeTokenizer::NAME;
    serializer.serializeValue(isUnicode ? stemmer + std::string{UNICODE_STEMMER_SUFFIX} : stemmer);
    serializer.serializeValue(stopWordsTableName);
    serializer.serializeValue(stopWordsSource);
    serializer.serializeValue(ignorePattern);
    serializer.serializeValue(ignorePatternQuery);
    serializer.serializeValue(
        isUnicode ? getStoredUnicodeTokenizer(stripAccents, keepOriginal) + tokenChars : tokenizer);
    serializer.serializeValue(jiebaDictDir);
}

FTSConfig FTSConfig::deserialize(common::Deserializer& deserializer) {
    auto config = FTSConfig{};
    deserializer.deserializeValue(config.stemmer);
    deserializer.deserializeValue(config.stopWordsTableName);
    deserializer.deserializeValue(config.stopWordsSource);
    deserializer.deserializeValue(config.ignorePattern);
    deserializer.deserializeValue(config.ignorePatternQuery);
    deserializer.deserializeValue(config.tokenizer);
    deserializer.deserializeValue(config.jiebaDictDir);
    // Otherwise the suffix stays, so using the index fails.
    if (const auto options = decodeUnicodeOptions(config.stemmer, config.tokenizer)) {
        config.stemmer = options->stemmer;
        config.tokenizer = options->tokenizer;
        config.tokenChars = options->tokenChars;
        config.keepOriginal = options->keepOriginal;
        config.stripAccents = options->stripAccents;
    }
    return config;
}

void K::validate(double value) {
    if (value < 0) {
        throw common::BinderException{
            "BM25 model requires the Term Frequency Saturation(k) value to be a positive number."};
    }
}

void B::validate(double value) {
    if (value < 0 || value > 1) {
        throw common::BinderException{
            "BM25 model requires the Document Length Normalization(b) value to be in the range "
            "[0,1]."};
    }
}

void Syntax::validate(std::string value) {
    if (value != DEFAULT_VALUE && value != BOOLEAN) {
        throw common::BinderException{
            std::format("Unsupported syntax: {}. Supported values: '{}' (default), '{}'.", value,
                DEFAULT_VALUE, BOOLEAN)};
    }
}

void TopK::validate(uint64_t value) {
    if (value == 0) {
        throw common::BinderException{
            "QUERY_FTS_INDEX requires a positive non-zero value for the 'top' parameter."};
    }
}

void Tokenizer::validate(const std::string& tokenizer) {
    if (tokenizer == "simple" || tokenizer == "jieba" || tokenizer == UnicodeTokenizer::NAME) {
        return;
    }
    if (tokenizer.starts_with(std::string{UnicodeTokenizer::NAME} + "@")) {
        throwUnknownOptions();
    }
    throw common::BinderException{getUnsupportedMessage(tokenizer)};
}

std::string Tokenizer::getUnsupportedMessage(const std::string& tokenizer) {
    return "Unsupported tokenizer: " + tokenizer +
           ".\nSupported tokenizers: 'simple' (default), 'jieba' (advanced Chinese), "
           "'unicode' (words of any script that separates them)";
}

} // namespace fts_extension
} // namespace lbug
