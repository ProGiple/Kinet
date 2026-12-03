#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace kinet::core {

struct ProjectProps {
    int32_t maxStructuresPerFile = -1; // -1 = unlimited
    bool disableGC = false;
    bool checkInfiniteLoops = true;
    std::vector<std::string> depends{};
    std::vector<std::string> plugins{};
    std::unordered_set<std::string> bannedAccessModifiers{};
};

} // namespace kinet::core
