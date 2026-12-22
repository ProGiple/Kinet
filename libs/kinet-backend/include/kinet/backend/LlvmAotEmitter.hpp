#pragma once

#include "kinet/core/Target.hpp"
#include "kinet/ir/Bytecode.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace kinet::backend {

struct AotBuildOptions {
    bool emitLlvmOnly = false;
    std::filesystem::path llvmIrOutPath{};
    std::filesystem::path rtLibPath{};
    std::string compilerPath = "clang++";
    core::TargetSpec target = core::TargetSpec::host();
    std::filesystem::path sysroot{};
};

struct AotBuildResult {
    bool ok = false;
    bool usedLlvmNative = false;
    std::string llvmIr{};
    std::string error{};
    std::filesystem::path outputPath{};
};

class LlvmAotEmitter {
public:
    static bool canEmitNativeLlvm(const ir::BytecodeModule& mod, std::string_view entryName);
    static std::string emitLlvmIr(const ir::BytecodeModule& mod,
                                  std::string_view entryName,
                                  const core::TargetSpec& target = core::TargetSpec::host());
    static AotBuildResult buildExecutable(const ir::BytecodeModule& mod,
                                          std::string_view entryName,
                                          const std::filesystem::path& outputExe,
                                          const AotBuildOptions& opts = {});
};

}
