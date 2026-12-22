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

enum class DependencyScope : uint8_t {
    Compile = 0,
    Shade = 1,
    CompileOnly = 2,
    RuntimeOnly = 3,
    Test = 4,
    Plugin = 5,
};

struct DependencyEntry {
    std::string path{};
    DependencyScope scope = DependencyScope::Compile;
    bool transitive = true;
    bool optional = false;
    std::string version{};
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
    std::string target{};
    std::vector<std::string> targets{};
    std::string sysroot{};
    std::string entry{};
    std::string output{};
    std::vector<DependencyEntry> dependencyEntries{};
    std::vector<std::string> depends{};
    std::vector<std::string> shade{};
    std::vector<std::string> compileOnly{};
    std::vector<std::string> runtimeOnly{};
    std::vector<std::string> testDepends{};
    std::vector<std::string> plugins{};
    std::vector<std::string> repositories{};
    std::vector<std::string> resources{};
    std::vector<std::string> nativeLibs{};
};

}
