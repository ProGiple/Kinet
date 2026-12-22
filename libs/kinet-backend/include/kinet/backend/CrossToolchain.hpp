#pragma once

#include "kinet/core/Target.hpp"

#include <filesystem>
#include <ostream>
#include <string>

namespace kinet::backend {

/// Resolved system C++ compiler & archiver for a Kinet target triple.
struct ResolvedToolchain {
    std::string cxx{};
    std::string ar{};
    std::string extraCompileFlags{};
    std::string extraLinkFlags{};
    bool available = false;
    bool isClang = false;
    std::string installHint{};
};

/// Discovers system cross-compilers and builds/caches per-target `libkinet-rt.a` & `libkinet-vm.a`.
class CrossToolchain {
public:
    static std::filesystem::path targetLibDir(const core::TargetSpec& target);
    static bool isTargetRuntimeInstalled(const core::TargetSpec& target);

    static ResolvedToolchain resolveToolchain(const core::TargetSpec& target,
                                              const std::filesystem::path& sysroot = {});

    static bool buildTargetRuntime(const core::TargetSpec& target,
                                   const std::filesystem::path& sysroot,
                                   bool force,
                                   std::string& outError,
                                   std::ostream* logOut = nullptr);

    static bool removeTargetRuntime(const core::TargetSpec& target,
                                    std::string& outError);
};

} // namespace kinet::backend
