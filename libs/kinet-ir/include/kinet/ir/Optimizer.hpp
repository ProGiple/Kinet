#pragma once

#include "kinet/ir/Bytecode.hpp"

#include <cstdint>
#include <limits>
#include <vector>

namespace kinet::ir {

struct OptimizationStats {
    size_t removedSelfMoves = 0;
    size_t removedZeroJumps = 0;
    size_t foldedNops = 0;
    size_t threadedJumps = 0;
    size_t removedDeadCode = 0;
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

    static bool isUnconditionalTerminator(OpCode op) noexcept {
        return op == OpCode::Jmp || op == OpCode::Ret ||
               op == OpCode::Throw || op == OpCode::Rethrow;
    }

    static void optimizeChunk(FunctionChunk& fn, OptimizationStats& stats) {
        for (int pass = 0; pass < 4; ++pass) {
            const size_t n = fn.code.size();
            if (n == 0) return;
            bool changed = false;

            // 1. Jump-to-jump threading
            for (size_t i = 0; i < n; ++i) {
                const uint32_t inst = fn.code[i];
                const OpCode op = decodeOp(inst);
                if (!isJumpOp(op)) continue;

                const int32_t immTarget = static_cast<int32_t>(i) + 1 + static_cast<int32_t>(decodeSBx(inst));
                int32_t cur = immTarget;
                for (int hops = 0; hops < 16; ++hops) {
                    if (cur < 0 || static_cast<size_t>(cur) >= n) break;
                    const uint32_t targetInst = fn.code[static_cast<size_t>(cur)];
                    if (decodeOp(targetInst) != OpCode::Jmp) break;
                    const int32_t nextTarget = cur + 1 + static_cast<int32_t>(decodeSBx(targetInst));
                    if (nextTarget == cur || nextTarget < 0 || static_cast<size_t>(nextTarget) >= n) break;
                    cur = nextTarget;
                }
                if (cur != immTarget) {
                    const int32_t rel = cur - (static_cast<int32_t>(i) + 1);
                    if (rel >= std::numeric_limits<int16_t>::min() &&
                        rel <= std::numeric_limits<int16_t>::max()) {
                        fn.code[i] = encodeAsBx(op, decodeA(inst), static_cast<int16_t>(rel));
                        ++stats.threadedJumps;
                        changed = true;
                    }
                }
            }

            // 2. Collect all branch / exception handler targets
            std::vector<uint8_t> isTarget(n, 0u);
            isTarget[0] = 1u;
            for (size_t i = 0; i < n; ++i) {
                const uint32_t inst = fn.code[i];
                if (isJumpOp(decodeOp(inst))) {
                    const int32_t target = static_cast<int32_t>(i) + 1 + static_cast<int32_t>(decodeSBx(inst));
                    if (target >= 0 && static_cast<size_t>(target) < n) {
                        isTarget[static_cast<size_t>(target)] = 1u;
                    }
                }
            }
            for (const auto& eh : fn.exceptionHandlers) {
                if (eh.handlerIp < n) isTarget[eh.handlerIp] = 1u;
                if (eh.tryStart < n)  isTarget[eh.tryStart] = 1u;
                if (eh.tryEnd < n)    isTarget[eh.tryEnd] = 1u;
            }

            // 3. Dead code + local peepholes
            std::vector<uint8_t> keep(n, 1u);
            bool dead = false;
            for (size_t i = 0; i < n; ++i) {
                if (isTarget[i]) dead = false;
                if (dead) {
                    keep[i] = 0u;
                    ++stats.removedDeadCode;
                    continue;
                }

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

                if (keep[i] && isUnconditionalTerminator(op)) {
                    dead = true;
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

            if (newCount == n) {
                if (!changed) break;
                continue;
            }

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
    }
};

} // namespace kinet::ir
