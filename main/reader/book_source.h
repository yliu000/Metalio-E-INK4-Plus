#pragma once

#include <cstdint>

namespace reader {

/** Identifies which provider owns a book independently of its cached file path. */
enum class BookSource : uint8_t {
    kLocal = 0,
    kWeRead = 1,
};

}  // namespace reader
