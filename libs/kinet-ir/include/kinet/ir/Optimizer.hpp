#pragma once

#include "kinet/ir/Bytecode.hpp"

#include <cstdint>
#include <vector>

namespace kinet::ir {

struct OptimizationStats {
    size_t removedSelfMoves = 0;
    size_t removedZeroJumps = 0;
    size_t foldedNops = 0;
};

class BytecodeOptimizer {
public:
    static OptimizationStats optimize(BytecodeModule& mod) {
        OptimizationStats stats;
        for (auto& fn : mod.functions) {
            optimizeChunk(fn, stats);
        }
        return stats;
    }

private:
    static bool isJumpOp(OpCode op) noexcept {
        return op == OpCode::Jmp || op == OpCode::JmpIfFalse || op == OpCode::JmpIfTrue;
    }

    static void optimizeChunk(FunctionChunk& fn, OptimizationStats& stats) {
        const size_t n = fn.code.size();
        if (n == 0) return;

        std::vector<uint8_t> keep(n, 1u);
        for (size_t i = 0; i < n; ++i) {
            const uint32_t inst = fn.code[i];
            const OpCode op = decodeOp(inst);
            if (op == OpCode::Nop) {
                keep[i] = 0u;
                ++stats.foldedNops;
            } else if (op == OpCode::Mov && decodeA(inst) == decodeB(inst)) {
                keep[i] = 0u;
                ++stats.removedSelfMoves;
            } else if (op == OpCode::MovN && (decodeA(inst) == decodeB(inst) || decodeC(inst) == 0)) {
                keep[i] = 0u;
                ++stats.removedSelfMoves;
            } else if (op == OpCode::Jmp && decodeSBx(inst) == 0) {
                keep[i] = 0u;
                ++stats.removedZeroJumps;
            }
        }

        // Compute oldIp -> newIp mapping
        std::vector<uint32_t> remap(n + 1, 0u);
        uint32_t newCount = 0;
        for (size_t i = 0; i < n; ++i) {
            remap[i] = newCount;
            if (keep[i]) ++newCount;
        }
        remap[n] = newCount;

        if (newCount == n) return;

        std::vector<uint32_t> newCode;
        std::vector<uint32_t> newLines;
        newCode.reserve(newCount);
        newLines.reserve(newCount);

        for (size_t i = 0; i < n; ++i) {
            if (!keep[i]) continue;
            uint32_t inst = fn.code[i];
            const OpCode op = decodeOp(inst);
            if (isJumpOp(op)) {
                const int32_t oldTarget = static_cast<int32_t>(i) + 1 + static_cast<int32_t>(decodeSBx(inst));
                const uint32_t clamped = (oldTarget < 0) ? 0u
                    : (static_cast<size_t>(oldTarget) > n ? static_cast<uint32_t>(n) : static_cast<uint32_t>(oldTarget));
                const uint32_t newTarget = remap[clamped];
                const int32_t newRel = static_cast<int32_t>(newTarget) - static_cast<int32_t>(newCode.size() + 1);
                inst = encodeAsBx(op, decodeA(inst), static_cast<int16_t>(newRel));
            }
            newCode.push_back(inst);
            newLines.push_back(i < fn.lines.size() ? fn.lines[i] : 0u);
        }

        for (auto& eh : fn.exceptionHandlers) {
            if (eh.tryStart <= n)  eh.tryStart  = remap[eh.tryStart];
            if (eh.tryEnd <= n)    eh.tryEnd    = remap[eh.tryEnd];
            if (eh.handlerIp <= n) eh.handlerIp = remap[eh.handlerIp];
        }

        fn.code = std::move(newCode);
        fn.lines = std::move(newLines);
    }
};

} // namespace kinet::ir
