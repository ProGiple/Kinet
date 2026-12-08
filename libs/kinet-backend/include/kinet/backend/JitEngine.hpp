#pragma once

#include "kinet/ir/Bytecode.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::backend {

struct JitResult {
    bool ok = false;
    bool usedNativeJit = false;
    size_t compiledFunctions = 0;
    size_t codeBytes = 0;
    std::vector<std::string> output{};
    std::string error{};
    size_t liveOwnedAfterRun = 0;
};

class JitEngine {
public:
    bool canJitModule(const ir::BytecodeModule& mod, std::string_view entryName) const;
    JitResult execute(const ir::BytecodeModule& mod,
                      std::string_view entryName,
                      const std::vector<std::string>& programArgs = {});
};

}
