#pragma once

#include <cstdint>

namespace kinet::core {

    struct Span {
        uint32_t offset = 0;
        uint32_t length = 0;
        uint32_t line = 1;
        uint32_t column = 1;
    };

} // namespace kinet::core