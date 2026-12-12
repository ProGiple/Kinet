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

enum class ProjectKind : uint8_t {
    App = 0,
    Library = 1,
    Plugin = 2,
};

struct ProjectProps {
    std::string name{};
    std::string version = "0.1.0";
    std::string kinetVersion{};
    ProjectKind kind = ProjectKind::App;
    int32_t maxStructuresPerFile = -1;
    bool checkInfiniteLoops = true;
    bool strictWarnings = false;
    bool strictUnknownMarks = true;
    bool noGcLint = true;
    int32_t optLevel = 2;
    int32_t gcThreshold = 64;
    TargetMode targetMode = TargetMode::VM;
    std::string entry{};
    std::string output{};
    std::vector<std::string> depends{};
    std::vector<std::string> plugins{};
    std::vector<std::string> repositories{};
    std::vector<std::string> resources{};
    std::vector<std::string> nativeLibs{};
};

}
