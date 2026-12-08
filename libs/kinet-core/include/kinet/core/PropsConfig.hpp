#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kinet::core {

enum class TargetMode : uint8_t {
    VM = 0,
    JIT = 1,
    AOT = 2,
};

struct ProjectProps {
    int32_t maxStructuresPerFile = -1;
    bool disableGC = false;
    bool checkInfiniteLoops = true;
    bool strictWarnings = false;
    bool strictUnknownMarks = true;
    TargetMode targetMode = TargetMode::VM;
    std::string entry{};
    std::string output{};
    std::vector<std::string> depends{};
    std::vector<std::string> plugins{};
    std::vector<std::string> repositories{};
};

}
