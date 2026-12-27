#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace lbug {
namespace fts_extension {

// The number of characters to insert, delete, replace, or swap with their neighbor.
struct EditDistance {
    static std::u32string decode(std::string_view text);

    // Returns limit + 1 if the distance is larger than the limit.
    static uint32_t get(std::u32string_view left, std::u32string_view right, uint32_t limit);
};

} // namespace fts_extension
} // namespace lbug
