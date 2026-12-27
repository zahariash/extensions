#include "utils/boolean_query.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string_view>

#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "utf8proc.h"
#include <format>

namespace lbug {
namespace fts_extension {

using namespace lbug::common;

void BooleanQueryParser::throwError(uint64_t position, const std::string& message) {
    throw BinderException{
        std::format("Invalid full text query at position {}: {}", position, message)};
}

// The length of the white space at a position, 0 if there is none.
static size_t getSpaceLength(std::string_view text, size_t pos) {
    if (text[pos] == ' ' || (text[pos] >= '\t' && text[pos] <= '\r')) {
        return 1;
    }
    if (static_cast<unsigned char>(text[pos]) < 0x80) {
        return 0;
    }
    utf8proc::utf8proc_int32_t codepoint = 0;
    const auto length =
        utf8proc::utf8proc_iterate(reinterpret_cast<const utf8proc::utf8proc_uint8_t*>(&text[pos]),
            static_cast<utf8proc::utf8proc_ssize_t>(text.size() - pos), &codepoint);
    if (length <= 0) {
        return 0;
    }
    const auto category = utf8proc::utf8proc_category(codepoint);
    const auto isSpace =
        category >= utf8proc::UTF8PROC_CATEGORY_ZS && category <= utf8proc::UTF8PROC_CATEGORY_ZP;
    static constexpr auto NEXT_LINE = 0x85;
    static constexpr auto ZERO_WIDTH_SPACE = 0x200B;
    return isSpace || codepoint == NEXT_LINE || codepoint == ZERO_WIDTH_SPACE ? length : 0;
}

// Bytes of non-ASCII characters count as word characters.
static bool isWordByte(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80;
}

static uint64_t getNumCharacters(std::string_view text) {
    return std::count_if(text.begin(), text.end(),
        [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; });
}

namespace {

enum class TokenType : uint8_t { OPERAND, PLUS, MINUS, NOT, AND, OR, OPEN, CLOSE, END };

struct Token {
    TokenType type;
    size_t begin;
    size_t end;
    QueryNode node;
};

class Parser {
public:
    Parser(const std::string& query, bool conjunctive) : query{query}, conjunctive{conjunctive} {}

    QueryNode parse() {
        advance();
        auto node = parseGroup(0 /* depth */);
        if (token.type == TokenType::CLOSE) {
            throwAt(token.begin, "')' has no matching '('.");
        }
        return node;
    }

private:
    enum class Occur : uint8_t { DEFAULT, REQUIRED, EXCLUDED };
    enum class Joiner : uint8_t { NONE, AND, OR };

    struct Item {
        Joiner joiner;
        Occur occur;
        size_t begin;
        size_t end;
        QueryNode node;
    };

    [[noreturn]] void throwAt(size_t offset, const std::string& message) const {
        BooleanQueryParser::throwError(getPosition(offset), message);
    }

    uint64_t getPosition(size_t offset) const {
        if (offset < countedOffset) {
            countedOffset = 0;
            numCharacters = 0;
        }
        numCharacters +=
            getNumCharacters(std::string_view{query}.substr(countedOffset, offset - countedOffset));
        countedOffset = offset;
        return numCharacters + 1;
    }

    QueryNode parseGroup(uint32_t depth);
    Item parseItem(uint32_t depth, Joiner joiner);
    QueryNode combine(std::vector<Item> items, size_t begin) const;
    [[noreturn]] void throwMixedJoiners(const std::vector<Item>& items, size_t idx,
        Joiner joiner) const;
    std::string groupByAnd(const std::vector<Item>& items) const;

    void advance();
    // Whether a word, phrase or group can end at a position.
    bool isEnd(size_t offset) const {
        return offset == query.size() || query[offset] == ')' || getSpaceLength(query, offset) > 0;
    }
    void validateEnd(size_t offset, const std::string& what) const;
    Token readPhrase(size_t begin) const;
    Token readWord(size_t begin) const;
    void validateFirstCharacter(std::string_view word, size_t begin) const;
    void validateWord(std::string_view word, size_t begin) const;

private:
    static constexpr uint32_t MAX_DEPTH = 50;
    static constexpr const char* EXCLUDED_NEXT_TO_OR =
        "an excluded word cannot be next to OR, because almost every document would match. Use AND "
        "NOT.";

    const std::string& query;
    bool conjunctive;
    size_t pos = 0;
    Token token{};
    // Positions are mostly asked for from left to right.
    mutable size_t countedOffset = 0;
    mutable uint64_t numCharacters = 0;
};

} // namespace

void Parser::advance() {
    while (pos < query.size() && getSpaceLength(query, pos) > 0) {
        pos += getSpaceLength(query, pos);
    }
    if (pos == query.size()) {
        token = {TokenType::END, pos, pos, {}};
        return;
    }
    const auto c = query[pos];
    if (c == '(' || c == ')') {
        if (c == ')') {
            validateEnd(pos + 1, "parentheses");
        }
        token = {c == '(' ? TokenType::OPEN : TokenType::CLOSE, pos, pos + 1, {}};
    } else if (c == '"') {
        token = readPhrase(pos);
    } else if (c == '+' || c == '-') {
        if (isEnd(pos + 1)) {
            throwAt(pos, std::format("'{}' must be directly before a word. To search for words "
                                     "around it, leave it out.",
                             c));
        }
        const auto next = query[pos + 1];
        if (next == '+' || next == '-') {
            throwAt(pos, std::format("'{}{}' is not an operator. To search for text that starts "
                                     "with it, put the text in double quotes.",
                             c, next));
        }
        token = {c == '+' ? TokenType::PLUS : TokenType::MINUS, pos, pos + 1, {}};
    } else {
        token = readWord(pos);
    }
    pos = token.end;
}

void Parser::validateEnd(size_t offset, const std::string& what) const {
    if (isEnd(offset)) {
        return;
    }
    if (query[offset] == '^') {
        throwAt(offset, "boosts ('word^2') are not supported.");
    }
    if (query[offset] == '~') {
        throwAt(offset, std::format("'~' is not supported after {}.", what));
    }
    throwAt(offset, std::format("a space is missing after {}.", what));
}

Token Parser::readPhrase(size_t begin) const {
    const auto close = query.find('"', begin + 1);
    if (close == std::string::npos) {
        throwAt(begin, "the double quote is never closed.");
    }
    if (query[close - 1] == '\\') {
        throwAt(close, "a phrase cannot contain a double quote. Leave it out.");
    }
    validateEnd(close + 1, "a phrase");
    if (close == begin + 1) {
        throwAt(begin, "the phrase is empty.");
    }
    QueryNode node;
    node.type = QueryNode::Type::PHRASE;
    node.text = query.substr(begin + 1, close - begin - 1);
    node.position = getPosition(begin);
    return {TokenType::OPERAND, begin, close + 1, std::move(node)};
}

Token Parser::readWord(size_t begin) const {
    auto end = begin;
    while (!isEnd(end) && query[end] != '(' && query[end] != '"') {
        end++;
    }
    const auto word = std::string_view{query}.substr(begin, end - begin);
    if (word == "AND") {
        return {TokenType::AND, begin, end, {}};
    }
    if (word == "OR") {
        return {TokenType::OR, begin, end, {}};
    }
    if (word == "NOT") {
        return {TokenType::NOT, begin, end, {}};
    }
    validateWord(word, begin);
    if (!isEnd(end)) {
        throwAt(end, std::format("a space is missing before '{}'.", query[end]));
    }
    QueryNode node;
    if (word.ends_with('*')) {
        node.type = QueryNode::Type::PREFIX;
        node.text = word.substr(0, word.size() - 1);
    } else if (word.ends_with("~1") || word.ends_with("~2")) {
        node.type = QueryNode::Type::FUZZY;
        node.text = word.substr(0, word.size() - 2);
        node.maxDistance = word.back() - '0';
    } else {
        node.type = QueryNode::Type::WORD;
        node.text = word;
    }
    node.position = getPosition(begin);
    return {TokenType::OPERAND, begin, end, std::move(node)};
}

// Text editors and language models write operators and quotes in other forms, too.
void Parser::validateFirstCharacter(std::string_view word, size_t begin) const {
    struct Lookalike {
        std::string_view character;
        char operatorCharacter;
    };
    static constexpr Lookalike LOOKALIKES[] = {{"\u2010", '-'}, {"\u2011", '-'}, {"\u2012", '-'},
        {"\u2013", '-'}, {"\u2014", '-'}, {"\u2212", '-'}, {"\uFF0D", '-'}, {"\uFF0B", '+'},
        {"\u201C", '"'}, {"\u201D", '"'}, {"\u201E", '"'}, {"\u00AB", '"'}, {"\u00BB", '"'},
        {"\uFF02", '"'}, {"\uFF08", '('}, {"\uFF09", ')'}};
    for (auto& [character, operatorCharacter] : LOOKALIKES) {
        if (word.starts_with(character)) {
            throwAt(begin,
                std::format("'{}' is not an operator. Use '{}'.", character, operatorCharacter));
        }
    }
}

// Rejects what other search syntaxes give a meaning, because ignoring it returns documents that
// the query asked to leave out.
void Parser::validateWord(std::string_view word, size_t begin) const {
    const auto quoted = std::format("To search for the text, quote it: \"{}\".", word);
    for (auto symbol : {"&&", "|"}) {
        if (word == "&" || word.find(symbol) != std::string_view::npos) {
            throwAt(begin,
                std::format("'{}' is not an operator. Use AND or OR.", word == "&" ? "&" : symbol));
        }
    }
    validateFirstCharacter(word, begin);
    if (word.size() == 3 && StringUtils::getLower(std::string{word}) == "not") {
        throwAt(begin, "'not' excludes a word only in upper case. Write AND NOT, or leave it out.");
    }
    if (word.starts_with('!') && word.size() > 1) {
        throwAt(begin, "'!' is not an operator. To exclude a word, use '-' or AND NOT.");
    }
    if (word.starts_with('[') || word.starts_with('{')) {
        throwAt(begin,
            "ranges and maps are not supported. Write the query as one string and filter "
            "ranges with WHERE.");
    }
    if (word.size() > 2 && word.starts_with('/') && word.ends_with('/')) {
        throwAt(begin, "regular expressions are not supported. " + quoted);
    }
    for (auto i = 0u; i < word.size(); i++) {
        const auto hasWordBefore = i > 0 && isWordByte(word[i - 1]);
        const auto isLast = i + 1 == word.size();
        const auto hasWordAfter = !isLast && isWordByte(word[i + 1]);
        switch (word[i]) {
        case '*':
            if (!isLast) {
                throwAt(begin + i, "'*' works only at the end of a word.");
            }
            break;
        case '?':
            if (hasWordBefore && (hasWordAfter || (!isLast && word[i + 1] == '*'))) {
                throwAt(begin + i, "'?' is not a wildcard in this syntax. Use '*' at the end of a "
                                   "word. " +
                                       quoted);
            }
            break;
        case ':':
            if (i > 0) {
                throwAt(begin, "searching a single field ('field:word') is not supported. " +
                                   (isLast ? "Leave out the ':'." : quoted));
            }
            break;
        case '^':
            if (hasWordBefore && (hasWordAfter || isLast)) {
                throwAt(begin + i, "boosts ('word^2') are not supported. " + quoted);
            }
            break;
        case ',':
        case ';':
            if (hasWordBefore && hasWordAfter && !std::isdigit(word[i - 1])) {
                throwAt(begin + i, "separate words with spaces. " + quoted);
            }
            break;
        case '~':
            if (hasWordBefore && i + 2 == word.size() &&
                (word[i + 1] == '1' || word[i + 1] == '2')) {
                break;
            }
            if (hasWordBefore || (i + 2 == word.size() && std::isdigit(word[i + 1]))) {
                throwAt(begin + i,
                    "'~' must be directly after a word and followed by 1 or 2, as in "
                    "'word~1'.");
            }
            break;
        default:
            break;
        }
    }
}

Parser::Item Parser::parseItem(uint32_t depth, Joiner joiner) {
    Item item{joiner, Occur::DEFAULT, token.begin, 0, {}};
    if (token.type == TokenType::PLUS || token.type == TokenType::MINUS ||
        token.type == TokenType::NOT) {
        item.occur = token.type == TokenType::PLUS ? Occur::REQUIRED : Occur::EXCLUDED;
        if (item.occur == Occur::EXCLUDED && joiner == Joiner::OR) {
            throwAt(token.begin, EXCLUDED_NEXT_TO_OR);
        }
        advance();
    }
    if (token.type == TokenType::OPEN) {
        const auto open = token.begin;
        advance();
        if (token.type == TokenType::CLOSE) {
            throwAt(open, "the parentheses are empty.");
        }
        item.node = parseGroup(depth + 1);
        if (token.type != TokenType::CLOSE) {
            throwAt(open, "'(' has no matching ')'.");
        }
    } else if (token.type == TokenType::OPERAND) {
        item.node = std::move(token.node);
    } else {
        throwAt(token.begin, token.type == TokenType::END ?
                                 "a word is missing at the end of the query." :
                                 std::format("expected a word instead of '{}'.",
                                     query.substr(token.begin, token.end - token.begin)));
    }
    item.end = token.end;
    advance();
    return item;
}

QueryNode Parser::parseGroup(uint32_t depth) {
    if (depth > MAX_DEPTH) {
        throwAt(token.begin, std::format("more than {} nested parentheses.", MAX_DEPTH));
    }
    const auto begin = token.begin;
    std::vector<Item> items;
    while (token.type != TokenType::END && token.type != TokenType::CLOSE) {
        auto joiner = Joiner::NONE;
        if (!items.empty() && (token.type == TokenType::AND || token.type == TokenType::OR)) {
            joiner = token.type == TokenType::AND ? Joiner::AND : Joiner::OR;
            advance();
        }
        items.push_back(parseItem(depth, joiner));
    }
    if (items.empty()) {
        throwAt(begin, "the query is empty.");
    }
    return combine(std::move(items), begin);
}

// Adds the parentheses that make AND bind tighter than OR.
std::string Parser::groupByAnd(const std::vector<Item>& items) const {
    std::string result;
    for (auto i = 0u; i < items.size();) {
        auto last = i;
        while (last + 1 < items.size() && items[last + 1].joiner != Joiner::OR) {
            last++;
        }
        const auto part = query.substr(items[i].begin, items[last].end - items[i].begin);
        result += result.empty() ? "" : " OR ";
        result += last == i ? part : "(" + part + ")";
        i = last + 1;
    }
    return result;
}

void Parser::throwMixedJoiners(const std::vector<Item>& items, size_t idx, Joiner joiner) const {
    static constexpr size_t MAX_EXAMPLE_LENGTH = 200;
    if (joiner == Joiner::NONE || items[idx].joiner == Joiner::NONE) {
        std::string message = "AND or OR must be between all words of a group or none. Quote words "
                              "that belong together or put them in parentheses.";
        if (items[idx].occur == Occur::EXCLUDED) {
            message += " To exclude a word from the whole group, use '-' instead of AND NOT.";
        }
        throwAt(items[idx].begin, message);
    }
    std::string message = "AND and OR need parentheses to be combined.";
    if (const auto example = groupByAnd(items); example.size() <= MAX_EXAMPLE_LENGTH) {
        message += " For example: " + example;
    }
    throwAt(items[idx].begin, message);
}

QueryNode Parser::combine(std::vector<Item> items, size_t begin) const {
    std::optional<Joiner> joiner;
    const Item* first = nullptr;
    for (auto i = 0u; i < items.size(); i++) {
        auto& item = items[i];
        const auto isExcluded = item.occur == Occur::EXCLUDED;
        // "a OR b -c" excludes c from the whole group.
        const auto isJoined = item.joiner != Joiner::NONE || (!isExcluded && first != nullptr);
        if (isJoined) {
            if (joiner && *joiner != item.joiner) {
                throwMixedJoiners(items, i, *joiner);
            }
            joiner = item.joiner;
        }
        if (item.joiner == Joiner::OR && items[i - 1].occur == Occur::EXCLUDED) {
            throwAt(items[i - 1].begin, EXCLUDED_NEXT_TO_OR);
        }
        if (!isExcluded && first == nullptr) {
            first = &item;
        }
    }
    if (first == nullptr) {
        throwAt(begin, "it only excludes words. Add a word to search for.");
    }
    QueryNode group;
    group.position = getPosition(begin);
    for (auto& item : items) {
        if (item.occur == Occur::EXCLUDED) {
            group.excluded.push_back(std::move(item.node));
        } else if (joiner == Joiner::OR) {
            if (item.occur == Occur::REQUIRED) {
                throwAt(item.begin, "'+' cannot be combined with OR.");
            }
            group.optional.push_back(std::move(item.node));
        } else if (joiner == Joiner::AND || item.occur == Occur::REQUIRED || conjunctive) {
            item.node.isRequiredByOperator = joiner == Joiner::AND || item.occur == Occur::REQUIRED;
            group.required.push_back(std::move(item.node));
        } else {
            group.optional.push_back(std::move(item.node));
        }
    }
    if (items.size() == 1) {
        return group.required.empty() ? std::move(group.optional[0]) : std::move(group.required[0]);
    }
    return group;
}

QueryNode BooleanQueryParser::parse(const std::string& query, bool conjunctive) {
    return Parser{query, conjunctive}.parse();
}

} // namespace fts_extension
} // namespace lbug
