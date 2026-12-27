#include "utils/unicode_tokenizer.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "common/exception/binder.h"
#include "utf8proc.h"
#include <format>

namespace lbug {
namespace fts_extension {

using namespace lbug::utf8proc;

// Version 1 splits by the character categories of this utf8proc release.
static_assert(UTF8PROC_VERSION_MAJOR == 2 && UTF8PROC_VERSION_MINOR == 4,
    "Another utf8proc release can classify characters differently, which breaks deletes on "
    "existing full text search indexes. Add a new UnicodeTokenizer version.");

enum class CharClass : uint8_t { SEPARATOR, WORD, MARK, IGNORED };

struct Character {
    CharClass charClass;
    uint32_t length;
};

static constexpr utf8proc_int32_t ZERO_WIDTH_SPACE = 0x200B;

static Character readCharacter(const std::string& text, size_t pos) {
    utf8proc_int32_t codepoint = 0;
    const auto length = utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t*>(&text[pos]),
        static_cast<utf8proc_ssize_t>(text.size() - pos), &codepoint);
    if (length <= 0) {
        return {CharClass::SEPARATOR, 1}; // Invalid UTF-8.
    }
    auto charClass = CharClass::SEPARATOR;
    switch (utf8proc_category(codepoint)) {
    case UTF8PROC_CATEGORY_LU:
    case UTF8PROC_CATEGORY_LL:
    case UTF8PROC_CATEGORY_LT:
    case UTF8PROC_CATEGORY_LM:
    case UTF8PROC_CATEGORY_LO:
    case UTF8PROC_CATEGORY_ND:
    case UTF8PROC_CATEGORY_NL:
    case UTF8PROC_CATEGORY_NO:
        charClass = CharClass::WORD;
        break;
    case UTF8PROC_CATEGORY_MN:
    case UTF8PROC_CATEGORY_MC:
    case UTF8PROC_CATEGORY_ME:
        charClass = CharClass::MARK;
        break;
    case UTF8PROC_CATEGORY_CF:
        charClass = codepoint == ZERO_WIDTH_SPACE ? CharClass::SEPARATOR : CharClass::IGNORED;
        break;
    default:
        break;
    }
    return {charClass, static_cast<uint32_t>(length)};
}

// Returns the text unchanged if it is not valid UTF-8.
static std::string normalize(const std::string& text, int options) {
    utf8proc_uint8_t* normalized = nullptr;
    const auto length = utf8proc_map(reinterpret_cast<const utf8proc_uint8_t*>(text.data()),
        static_cast<utf8proc_ssize_t>(text.size()), &normalized,
        // utf8proc combines the values of this enum. NOLINTNEXTLINE(*EnumCastOutOfRange)
        static_cast<utf8proc_option_t>(options));
    if (length < 0) {
        return text;
    }
    std::string result{reinterpret_cast<const char*>(normalized), static_cast<size_t>(length)};
    free(normalized); // NOLINT(*-no-malloc): utf8proc allocates it with malloc.
    return result;
}

// Composes letters and their marks, so that both encodings of "é" are the same word.
static std::string compose(const std::string& word) {
    return normalize(word, UTF8PROC_STABLE | UTF8PROC_COMPOSE);
}

// Letters that Unicode doesn't decompose into a letter and an accent.
static utf8proc_int32_t getBaseLetter(utf8proc_int32_t codepoint) {
    switch (codepoint) {
    case 0x142: // l with stroke
        return 'l';
    case 0xF8: // o with stroke
        return 'o';
    case 0x111: // d with stroke
        return 'd';
    case 0x127: // h with stroke
        return 'h';
    case 0x167: // t with stroke
        return 't';
    case 0x131: // i without a dot
        return 'i';
    default:
        return codepoint;
    }
}

// Expects a decomposed letter.
static bool isLatinOrGreek(utf8proc_int32_t codepoint) {
    static constexpr utf8proc_int32_t LAST_LATIN_LETTER = 0x24F;
    static constexpr utf8proc_int32_t FIRST_GREEK_LETTER = 0x370;
    static constexpr utf8proc_int32_t LAST_GREEK_LETTER = 0x3FF;
    return codepoint <= LAST_LATIN_LETTER ||
           (codepoint >= FIRST_GREEK_LETTER && codepoint <= LAST_GREEK_LETTER);
}

// Lower case writes the last sigma of a Greek word differently, but only if it was not written in
// upper case before.
static void replaceFinalSigma(std::string& word) {
    static constexpr std::string_view FINAL_SIGMA = "\u03C2";
    static constexpr std::string_view SIGMA = "\u03C3";
    if (word.ends_with(FINAL_SIGMA)) {
        word.replace(word.size() - FINAL_SIGMA.size(), FINAL_SIGMA.size(), SIGMA);
    }
}

// Expects lower case.
static std::string withoutAccents(const std::string& word) {
    const auto decomposed = normalize(word, UTF8PROC_STABLE | UTF8PROC_DECOMPOSE);
    std::string result;
    auto isAfterBaseLetter = false;
    for (size_t pos = 0; pos < decomposed.size();) {
        utf8proc_int32_t codepoint = 0;
        const auto length =
            utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t*>(&decomposed[pos]),
                static_cast<utf8proc_ssize_t>(decomposed.size() - pos), &codepoint);
        if (length <= 0) {
            return word;
        }
        pos += length;
        const auto isMark = utf8proc_category(codepoint) == UTF8PROC_CATEGORY_MN;
        if (isMark && isAfterBaseLetter) {
            continue;
        }
        isAfterBaseLetter = isLatinOrGreek(codepoint);
        utf8proc_uint8_t encoded[4];
        const auto encodedLength = utf8proc_encode_char(getBaseLetter(codepoint), encoded);
        result.append(reinterpret_cast<const char*>(encoded), encodedLength);
    }
    return result;
}

static bool isAscii(const std::string& text) {
    return std::all_of(text.begin(), text.end(),
        [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

static bool isAsciiOneOf(const std::string& text, size_t pos, std::string_view chars) {
    return pos < text.size() && chars.find(text[pos]) != std::string_view::npos;
}

void UnicodeTokenizer::validateTokenChars(const std::string& tokenChars) {
    // These have a meaning in queries.
    static constexpr std::string_view RESERVED = "*?\"():~^";
    for (size_t pos = 0; pos < tokenChars.size();) {
        utf8proc_int32_t codepoint = 0;
        auto length = utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t*>(&tokenChars[pos]),
            static_cast<utf8proc_ssize_t>(tokenChars.size() - pos), &codepoint);
        const auto category = length <= 0 ? UTF8PROC_CATEGORY_CN : utf8proc_category(codepoint);
        const auto isPunctuationOrSymbol =
            category >= UTF8PROC_CATEGORY_PC && category <= UTF8PROC_CATEGORY_SO;
        if (!isPunctuationOrSymbol || isAsciiOneOf(tokenChars, pos, RESERVED)) {
            throw common::BinderException{std::format(
                "token_chars accepts punctuation and symbols other than {}, but got '{}'.",
                RESERVED, tokenChars.substr(pos, length <= 0 ? 1 : length))};
        }
        pos += length;
    }
}

std::vector<std::string> UnicodeTokenizer::tokenize(const std::string& text,
    const std::string& tokenChars, bool stripAccents, bool keepWildcards) {
    static constexpr std::string_view WILDCARDS = "*?";
    static constexpr std::string_view WORD_ENDINGS = "+#";
    auto isWordCharacter = [&](size_t pos) {
        return pos < text.size() && ((keepWildcards && isAsciiOneOf(text, pos, WILDCARDS)) ||
                                        readCharacter(text, pos).charClass == CharClass::WORD);
    };
    // The token character at a position, or nothing. An apostrophe can also be typographic.
    auto getTokenChar = [&](size_t pos, size_t length) {
        static constexpr std::string_view TYPOGRAPHIC_APOSTROPHE = "\u2019";
        auto character = std::string_view{text}.substr(pos, length);
        if (character == TYPOGRAPHIC_APOSTROPHE &&
            tokenChars.find(character) == std::string::npos) {
            character = "'";
        }
        return tokenChars.find(character) == std::string::npos ? std::string_view{} : character;
    };
    auto skipIgnored = [&](size_t pos) {
        while (pos < text.size() && readCharacter(text, pos).charClass == CharClass::IGNORED) {
            pos += readCharacter(text, pos).length;
        }
        return pos;
    };
    std::vector<std::string> words;
    std::string word;
    auto finishWord = [&]() {
        if (!word.empty()) {
            if (!isAscii(word)) {
                word = compose(stripAccents ? withoutAccents(word) : word);
                replaceFinalSigma(word);
            }
            words.push_back(std::move(word));
            word.clear();
        }
    };
    for (size_t pos = 0; pos < text.size();) {
        const auto [charClass, length] = readCharacter(text, pos);
        if (charClass == CharClass::IGNORED) {
            pos += length;
            continue;
        }
        if (isWordCharacter(pos) || (charClass == CharClass::MARK && !word.empty())) {
            word.append(text, pos, length);
            pos += length;
            continue;
        }
        const auto tokenChar = getTokenChar(pos, length);
        if (!word.empty() && !tokenChar.empty()) {
            if (isWordCharacter(skipIgnored(pos + length))) {
                word.append(tokenChar);
                pos += length;
                continue;
            }
            while (isAsciiOneOf(text, pos, WORD_ENDINGS) && !getTokenChar(pos, 1).empty()) {
                word += text[pos++];
            }
            if (!keepWildcards || !isAsciiOneOf(text, pos, WILDCARDS)) {
                finishWord();
            }
            continue;
        }
        finishWord();
        pos += length;
    }
    finishWord();
    return words;
}

} // namespace fts_extension
} // namespace lbug
