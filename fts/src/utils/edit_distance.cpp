#include "utils/edit_distance.h"

#include <algorithm>
#include <array>
#include <vector>

#include "utf8proc.h"

namespace lbug {
namespace fts_extension {

using namespace lbug::utf8proc;

std::u32string EditDistance::decode(std::string_view text) {
    std::u32string result;
    for (size_t pos = 0; pos < text.size();) {
        utf8proc_int32_t codepoint = 0;
        const auto length = utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t*>(&text[pos]),
            static_cast<utf8proc_ssize_t>(text.size() - pos), &codepoint);
        result += static_cast<char32_t>(codepoint);
        pos += length <= 0 ? 1 : length;
    }
    return result;
}

uint32_t EditDistance::get(std::u32string_view left, std::u32string_view right, uint32_t limit) {
    const auto lengthDiff =
        left.size() > right.size() ? left.size() - right.size() : right.size() - left.size();
    if (lengthDiff > limit) {
        return limit + 1;
    }
    // Rows for the last three characters of `left`; a swap looks two rows back.
    std::array<std::vector<uint32_t>, 3> rows;
    rows.fill(std::vector<uint32_t>(right.size() + 1));
    for (auto j = 0u; j <= right.size(); j++) {
        rows[0][j] = j;
    }
    for (auto i = 1u; i <= left.size(); i++) {
        auto& row = rows[i % 3];
        const auto& previous = rows[(i - 1) % 3];
        const auto& beforePrevious = rows[(i + 1) % 3];
        row[0] = i;
        auto rowMin = row[0];
        for (auto j = 1u; j <= right.size(); j++) {
            row[j] = std::min(
                {previous[j] + 1, row[j - 1] + 1, previous[j - 1] + (left[i - 1] != right[j - 1])});
            if (i > 1 && j > 1 && left[i - 1] == right[j - 2] && left[i - 2] == right[j - 1]) {
                row[j] = std::min(row[j], beforePrevious[j - 2] + 1);
            }
            rowMin = std::min(rowMin, row[j]);
        }
        if (rowMin > limit) {
            return limit + 1;
        }
    }
    return std::min(rows[left.size() % 3][right.size()], limit + 1);
}

} // namespace fts_extension
} // namespace lbug
