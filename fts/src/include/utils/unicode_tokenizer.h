#pragma once

#include <string>
#include <vector>

namespace lbug {
namespace fts_extension {

// Splits text into words: runs of Unicode letters, marks and numbers. A character listed in
// tokenChars joins the word characters on both sides of it ("gpt-4"); '+' and '#' can also end a
// word ("c++"). Format characters such as soft hyphens are left out, except the zero-width space,
// which separates words. Words are in Unicode normalization form C, with an ordinary sigma at the
// end. An apostrophe in tokenChars also stands for the typographic one.
//
// Deletes and updates split the stored text again, so the rule must never change for an existing
// index. A changed rule needs a new VERSION and has to keep the old one.
struct UnicodeTokenizer {
    static constexpr const char* NAME = "unicode";
    // How TOKENIZE names the tokenizer with stripAccents.
    static constexpr const char* NAME_WITHOUT_ACCENTS = "unicode_without_accents";
    static constexpr const char* VERSION = "1";

    static void validateTokenChars(const std::string& tokenChars);

    // stripAccents turns Latin and Greek letters into their form without accents ("é" into "e", "ø"
    // into "o"). Other scripts keep their marks, which are not accents in many of them.
    // keepWildcards treats '*' and '?' as word characters, for query strings.
    static std::vector<std::string> tokenize(const std::string& text, const std::string& tokenChars,
        bool stripAccents, bool keepWildcards = false);
};

} // namespace fts_extension
} // namespace lbug
