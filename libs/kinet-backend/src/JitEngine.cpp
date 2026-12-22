#include "kinet/backend/JitEngine.hpp"

#include "kinet/core/Platform.hpp"
#include "kinet/core/Target.hpp"
#include "kinet/rt/KinetRt.h"
#include "kinet/vm/Vm.hpp"

#include <cstdint>
#include <cstring>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kinet::backend {

namespace {

constexpr bool isJitSupportedOp(ir::OpCode op) noexcept {
    using ir::OpCode;
    switch (op) {
        case OpCode::Nop:
        case OpCode::LoadI16:
        case OpCode::LoadKI64:
        case OpCode::LoadBool:
        case OpCode::Mov:
        case OpCode::MovN:
        case OpCode::AddI64:
        case OpCode::SubI64:
        case OpCode::MulI64:
        case OpCode::DivI64:
        case OpCode::ModI64:
        case OpCode::PowI64:
        case OpCode::NegI64:
        case OpCode::BandI64:
        case OpCode::BorI64:
        case OpCode::ShlI64:
        case OpCode::ShrI64:
        case OpCode::CmpEqI64:
        case OpCode::CmpNeI64:
        case OpCode::CmpLtI64:
        case OpCode::CmpLeI64:
        case OpCode::CmpGtI64:
        case OpCode::CmpGeI64:
        case OpCode::NotBool:
        case OpCode::Jmp:
        case OpCode::JmpIfFalse:
        case OpCode::JmpIfTrue:
        case OpCode::Call:
        case OpCode::Ret:
        case OpCode::PrintI64:
        case OpCode::PrintBool:
        case OpCode::AddI64Imm:
        case OpCode::SubI64Imm:
        case OpCode::CmpLtI64Imm:
        case OpCode::CmpLeI64Imm:
            return true;
        default:
            return false;
    }
}

bool collectReachableFunctions(const ir::BytecodeModule& mod,
                               std::string_view entryName,
                               std::vector<uint16_t>& outOrder) {
    const auto it = mod.funcIndex.find(std::string(entryName));
    if (it == mod.funcIndex.end()) return false;

    std::unordered_set<uint16_t> visited;
    std::queue<uint16_t> q;
    const uint16_t entryIdx = static_cast<uint16_t>(it->second);
    visited.insert(entryIdx);
    q.push(entryIdx);

    while (!q.empty()) {
        const uint16_t idx = q.front();
        q.pop();
        outOrder.push_back(idx);
        const auto& fn = mod.functions[idx];
        const size_t codeLen = fn.code.size();
        for (size_t ip = 0; ip < codeLen; ++ip) {
            const uint32_t inst = fn.code[ip];
            const ir::OpCode op = ir::decodeOp(inst);
            if (!isJitSupportedOp(op)) return false;
            const uint8_t a = ir::decodeA(inst);
            const uint8_t b = ir::decodeB(inst);
            const uint8_t c = ir::decodeC(inst);
            if (op == ir::OpCode::LoadKI64) {
                if (ir::decodeBx(inst) >= mod.constants.ints.size()) return false;
            } else if (op == ir::OpCode::MovN) {
                if (c > 0 && (static_cast<uint16_t>(a) + c > fn.maxRegs || static_cast<uint16_t>(b) + c > fn.maxRegs)) return false;
            } else if (op == ir::OpCode::Jmp || op == ir::OpCode::JmpIfFalse || op == ir::OpCode::JmpIfTrue) {
                const ptrdiff_t target = static_cast<ptrdiff_t>(ip + 1) + ir::decodeSBx(inst);
                if (target < 0 || static_cast<size_t>(target) > codeLen) return false;
            } else if (op == ir::OpCode::Call) {
                const uint16_t calleeIdx = ir::decodeBx(inst);
                if (calleeIdx >= mod.functions.size()) return false;
                if (visited.insert(calleeIdx).second) {
                    q.push(calleeIdx);
                }
            }
        }
    }
    return true;
}

void jitOutputSink(const char* line, void* userData) {
    auto* out = static_cast<std::vector<std::string>*>(userData);
    if (out) out->emplace_back(line ? line : "");
}

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_WIN32)

enum X64Reg : uint8_t {
    RAX = 0,
    RCX = 1,
    RDX = 2,
    RBX = 3,
    RSI = 6,
    RDI = 7,
};

struct X64Emitter {
    std::vector<uint8_t> buf;

    void emit8(uint8_t v) { buf.push_back(v); }
    void emit32(uint32_t v) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
    void emit64(uint64_t v) {
        for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }

    void patch32(size_t offset, int32_t v) {
        const uint32_t uv = static_cast<uint32_t>(v);
        for (int i = 0; i < 4; ++i) buf[offset + i] = static_cast<uint8_t>((uv >> (i * 8)) & 0xFFu);
    }
    void patch64(size_t offset, uint64_t v) {
        for (int i = 0; i < 8; ++i) buf[offset + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }

    void loadSlot(X64Reg dst, uint32_t slot) {
        const uint32_t disp = slot * 8u;
        emit8(0x48);
        emit8(0x8B);
        emit8(static_cast<uint8_t>(0x83u | (static_cast<uint8_t>(dst) << 3)));
        emit32(disp);
    }

    void storeSlot(uint32_t slot, X64Reg src) {
        const uint32_t disp = slot * 8u;
        emit8(0x48);
        emit8(0x89);
        emit8(static_cast<uint8_t>(0x83u | (static_cast<uint8_t>(src) << 3)));
        emit32(disp);
    }

    void leaRdiSlot(uint32_t slot) {
        const uint32_t disp = slot * 8u;
        emit8(0x48);
        emit8(0x8D);
        emit8(0xBB);
        emit32(disp);
    }

    size_t movImm64(X64Reg dst, uint64_t imm) {
        emit8(0x48);
        emit8(static_cast<uint8_t>(0xB8u + static_cast<uint8_t>(dst)));
        const size_t patchOff = buf.size();
        emit64(imm);
        return patchOff;
    }

    void emitPrologue() {
        emit8(0x53);
        emit8(0x48); emit8(0x89); emit8(0xFB);
    }

    void emitEpilogue() {
        emit8(0x5B);
        emit8(0xC3);
    }

    void emitSetCcFromCmp(uint8_t ccOpcode) {
        emit8(0x48); emit8(0x39); emit8(0xC8);
        emit8(0x0F); emit8(ccOpcode); emit8(0xC0);
        emit8(0x48); emit8(0x0F); emit8(0xB6); emit8(0xC0);
    }
};

#endif

}

bool JitEngine::canJitModule(const ir::BytecodeModule& mod, std::string_view entryName) const {
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_WIN32)
    if (!mod.runtimeBootstrap.empty()) return false;
    std::vector<uint16_t> order;
    return collectReachableFunctions(mod, entryName, order);
#else
    (void)mod;
    (void)entryName;
    return false;
#endif
}

JitResult JitEngine::execute(const ir::BytecodeModule& mod,
                                std::string_view entryName,
                                const std::vector<std::string>& programArgs) {
    JitResult out;
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_WIN32)
    const ir::FunctionChunk* entryFn = mod.findFunction(entryName);
    std::vector<uint16_t> funcs;
    if ((!entryFn || entryFn->entryArgSlot < 0) &&
        mod.runtimeBootstrap.empty() && collectReachableFunctions(mod, entryName, funcs)) {
        X64Emitter em;
        std::unordered_map<uint16_t, size_t> funcOffsets;
        struct RelCallPatch {
            size_t dispOffset;
            uint16_t calleeIdx;
        };
        std::vector<RelCallPatch> relCallPatches;

        em.emit8(0x53);
        em.emit8(0x41); em.emit8(0x56);
        em.emit8(0x41); em.emit8(0x57);
        em.emit8(0x48); em.emit8(0x89); em.emit8(0xFB);
        em.emit8(0x49); em.emit8(0x89); em.emit8(0xF7);
        em.emit8(0x45); em.emit8(0x31); em.emit8(0xF6);
        em.emit8(0xE8);
        relCallPatches.push_back({em.buf.size(), funcs.front()});
        em.emit32(0);
        em.emit8(0x4C); em.emit8(0x89); em.emit8(0xF0);
        em.emit8(0x41); em.emit8(0x5F);
        em.emit8(0x41); em.emit8(0x5E);
        em.emit8(0x5B);
        em.emit8(0xC3);

        for (const uint16_t fIdx : funcs) {
            funcOffsets[fIdx] = em.buf.size();
            const auto& fn = mod.functions[fIdx];
            const size_t codeLen = fn.code.size();
            std::vector<size_t> instOffsets(codeLen + 1, 0);
            struct JumpPatch {
                size_t dispOffset;
                size_t targetIp;
            };
            std::vector<JumpPatch> jumpPatches;

            em.emitPrologue();

            for (size_t ip = 0; ip < codeLen; ++ip) {
                instOffsets[ip] = em.buf.size();
                const uint32_t inst = fn.code[ip];
                const ir::OpCode op = ir::decodeOp(inst);
                const uint8_t a = ir::decodeA(inst);
                const uint8_t b = ir::decodeB(inst);
                const uint8_t c = ir::decodeC(inst);
                const uint16_t bx = ir::decodeBx(inst);
                const int16_t sbx = ir::decodeSBx(inst);

                switch (op) {
                    case ir::OpCode::Nop:
                        break;
                    case ir::OpCode::LoadI16:
                        em.movImm64(RAX, static_cast<uint64_t>(static_cast<int64_t>(sbx)));
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::LoadKI64:
                        em.movImm64(RAX, static_cast<uint64_t>(mod.constants.ints[bx]));
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::LoadBool:
                        em.movImm64(RAX, b != 0 ? 1ULL : 0ULL);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::Mov:
                        em.loadSlot(RAX, b);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::MovN:
                        for (uint8_t k = 0; k < c; ++k) {
                            em.loadSlot(RAX, static_cast<uint32_t>(b) + k);
                            em.storeSlot(static_cast<uint32_t>(a) + k, RAX);
                        }
                        break;
                    case ir::OpCode::AddI64Imm:
                        em.loadSlot(RAX, b);
                        em.emit8(0x48); em.emit8(0x83); em.emit8(0xC0); em.emit8(c);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::SubI64Imm:
                        em.loadSlot(RAX, b);
                        em.emit8(0x48); em.emit8(0x83); em.emit8(0xE8); em.emit8(c);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpLtI64Imm:
                        em.loadSlot(RAX, b);
                        em.emit8(0x48); em.emit8(0x83); em.emit8(0xF8); em.emit8(c);
                        em.emit8(0x0F); em.emit8(0x9C); em.emit8(0xC0);
                        em.emit8(0x48); em.emit8(0x0F); em.emit8(0xB6); em.emit8(0xC0);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpLeI64Imm:
                        em.loadSlot(RAX, b);
                        em.emit8(0x48); em.emit8(0x83); em.emit8(0xF8); em.emit8(c);
                        em.emit8(0x0F); em.emit8(0x9E); em.emit8(0xC0);
                        em.emit8(0x48); em.emit8(0x0F); em.emit8(0xB6); em.emit8(0xC0);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::AddI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0x01); em.emit8(0xC8);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::SubI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0x29); em.emit8(0xC8);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::MulI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0x0F); em.emit8(0xAF); em.emit8(0xC1);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::DivI64:
                    case ir::OpCode::ModI64: {
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0x85); em.emit8(0xC9);
                        em.emit8(0x75); em.emit8(0x0B);
                        em.emit8(0x41); em.emit8(0xBE); em.emit32(1);
                        em.emit8(0xE9); jumpPatches.push_back({em.buf.size(), codeLen}); em.emit32(0);
                        em.emit8(0x48); em.emit8(0x83); em.emit8(0xF9); em.emit8(0xFF);
                        em.emit8(0x75); em.emit8(0x1A);
                        em.movImm64(RDX, 0x8000000000000000ULL);
                        em.emit8(0x48); em.emit8(0x39); em.emit8(0xD0);
                        em.emit8(0x75); em.emit8(0x0B);
                        em.emit8(0x41); em.emit8(0xBE); em.emit32(1);
                        em.emit8(0xE9); jumpPatches.push_back({em.buf.size(), codeLen}); em.emit32(0);
                        em.emit8(0x48); em.emit8(0x99);
                        em.emit8(0x48); em.emit8(0xF7); em.emit8(0xF9);
                        em.storeSlot(a, (op == ir::OpCode::DivI64) ? RAX : RDX);
                        break;
                    }
                    case ir::OpCode::PowI64:
                        em.loadSlot(RDI, b);
                        em.loadSlot(RSI, c);
                        em.movImm64(RAX, reinterpret_cast<uint64_t>(&kn_rt_pow_i64));
                        em.emit8(0xFF); em.emit8(0xD0);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::NegI64:
                        em.loadSlot(RAX, b);
                        em.emit8(0x48); em.emit8(0xF7); em.emit8(0xD8);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::BandI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0x21); em.emit8(0xC8);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::BorI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0x09); em.emit8(0xC8);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::ShlI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0xD3); em.emit8(0xE0);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::ShrI64:
                        em.loadSlot(RAX, b);
                        em.loadSlot(RCX, c);
                        em.emit8(0x48); em.emit8(0xD3); em.emit8(0xF8);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpEqI64:
                        em.loadSlot(RAX, b); em.loadSlot(RCX, c); em.emitSetCcFromCmp(0x94); em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpNeI64:
                        em.loadSlot(RAX, b); em.loadSlot(RCX, c); em.emitSetCcFromCmp(0x95); em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpLtI64:
                        em.loadSlot(RAX, b); em.loadSlot(RCX, c); em.emitSetCcFromCmp(0x9C); em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpLeI64:
                        em.loadSlot(RAX, b); em.loadSlot(RCX, c); em.emitSetCcFromCmp(0x9E); em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpGtI64:
                        em.loadSlot(RAX, b); em.loadSlot(RCX, c); em.emitSetCcFromCmp(0x9F); em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::CmpGeI64:
                        em.loadSlot(RAX, b); em.loadSlot(RCX, c); em.emitSetCcFromCmp(0x9D); em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::NotBool:
                        em.loadSlot(RAX, b);
                        em.emit8(0x48); em.emit8(0x85); em.emit8(0xC0);
                        em.emit8(0x0F); em.emit8(0x94); em.emit8(0xC0);
                        em.emit8(0x48); em.emit8(0x0F); em.emit8(0xB6); em.emit8(0xC0);
                        em.storeSlot(a, RAX);
                        break;
                    case ir::OpCode::Jmp: {
                        const size_t target = static_cast<size_t>(static_cast<ptrdiff_t>(ip + 1) + sbx);
                        em.emit8(0xE9);
                        jumpPatches.push_back({em.buf.size(), target});
                        em.emit32(0);
                        break;
                    }
                    case ir::OpCode::JmpIfFalse: {
                        const size_t target = static_cast<size_t>(static_cast<ptrdiff_t>(ip + 1) + sbx);
                        em.loadSlot(RAX, a);
                        em.emit8(0x48); em.emit8(0x85); em.emit8(0xC0);
                        em.emit8(0x0F); em.emit8(0x84);
                        jumpPatches.push_back({em.buf.size(), target});
                        em.emit32(0);
                        break;
                    }
                    case ir::OpCode::JmpIfTrue: {
                        const size_t target = static_cast<size_t>(static_cast<ptrdiff_t>(ip + 1) + sbx);
                        em.loadSlot(RAX, a);
                        em.emit8(0x48); em.emit8(0x85); em.emit8(0xC0);
                        em.emit8(0x0F); em.emit8(0x85);
                        jumpPatches.push_back({em.buf.size(), target});
                        em.emit32(0);
                        break;
                    }
                    case ir::OpCode::Call: {
                        em.leaRdiSlot(a);
                        const uint32_t calleeMaxRegs = (bx < mod.functions.size()) ? std::max<uint32_t>(1, mod.functions[bx].maxRegs) : 256u;
                        em.emit8(0x48); em.emit8(0x8D); em.emit8(0x87); em.emit32(calleeMaxRegs * 8u);
                        em.emit8(0x4C); em.emit8(0x39); em.emit8(0xF8);
                        em.emit8(0x76); em.emit8(0x0B);
                        em.emit8(0x41); em.emit8(0xBE); em.emit32(2);
                        em.emit8(0xE9); jumpPatches.push_back({em.buf.size(), codeLen}); em.emit32(0);
                        em.emit8(0xE8);
                        relCallPatches.push_back({em.buf.size(), bx});
                        em.emit32(0);
                        em.emit8(0x45); em.emit8(0x85); em.emit8(0xF6);
                        em.emit8(0x0F); em.emit8(0x85); jumpPatches.push_back({em.buf.size(), codeLen}); em.emit32(0);
                        break;
                    }
                    case ir::OpCode::Ret:
                        if (b > 0 && a != 0) {
                            for (uint8_t k = 0; k < b; ++k) {
                                em.loadSlot(RAX, static_cast<uint32_t>(a) + k);
                                em.storeSlot(k, RAX);
                            }
                        }
                        em.emitEpilogue();
                        break;
                    case ir::OpCode::PrintI64:
                        em.loadSlot(RDI, a);
                        em.movImm64(RAX, reinterpret_cast<uint64_t>(&kn_rt_print_i64));
                        em.emit8(0xFF); em.emit8(0xD0);
                        break;
                    case ir::OpCode::PrintBool:
                        em.loadSlot(RDI, a);
                        em.movImm64(RAX, reinterpret_cast<uint64_t>(&kn_rt_print_bool));
                        em.emit8(0xFF); em.emit8(0xD0);
                        break;
                    default:
                        break;
                }
            }
            instOffsets[codeLen] = em.buf.size();
            em.emitEpilogue();

            for (const auto& jp : jumpPatches) {
                const int32_t rel = static_cast<int32_t>(
                    static_cast<ptrdiff_t>(instOffsets[jp.targetIp]) -
                    static_cast<ptrdiff_t>(jp.dispOffset + 4));
                em.patch32(jp.dispOffset, rel);
            }
        }

        const size_t codeSize = em.buf.size();
        if (core::TargetSpec::host().supportsJit()) {
            if (void* mem = core::platform::allocExecMem(codeSize)) {
                for (const auto& cp : relCallPatches) {
                    const int32_t rel = static_cast<int32_t>(
                        static_cast<ptrdiff_t>(funcOffsets[cp.calleeIdx]) -
                        static_cast<ptrdiff_t>(cp.dispOffset + 4));
                    em.patch32(cp.dispOffset, rel);
                }
                core::platform::beginWriteExecMem();
                std::memcpy(mem, em.buf.data(), codeSize);
                if (!core::platform::endWriteExecMem(mem, codeSize)) {
                    core::platform::freeExecMem(mem, codeSize);
                    mem = nullptr;
                }
                if (mem) {

                using JitFn = int64_t (*)(int64_t*, int64_t*);
                const JitFn entryFn = reinterpret_cast<JitFn>(mem);
                std::vector<int64_t> regFile(65536, 0);
                kn_rt_set_output_sink(&jitOutputSink, &out.output);
                const int64_t trapCode = entryFn(regFile.data(), regFile.data() + regFile.size());
                kn_rt_set_output_sink(nullptr, nullptr);
                core::platform::freeExecMem(mem, codeSize);

                if (trapCode == 1) {
                    out.ok = false;
                    out.error = "ArithmeticException: division by zero or signed overflow";
                } else if (trapCode == 2) {
                    out.ok = false;
                    out.error = "StackOverflowError: JIT register stack exhausted";
                } else {
                    out.ok = true;
                }
                out.usedNativeJit = true;
                out.compiledFunctions = funcs.size();
                out.codeBytes = codeSize;
                out.liveOwnedAfterRun = 0;
                return out;
                }
            }
        }
    }
#endif

    vm::VirtualMachine vm;
    vm::VmConfig vmCfg;
    vmCfg.programArgs = programArgs;
    const vm::VmResult vmRes = vm.execute(mod, entryName, vmCfg);
    out.ok = vmRes.ok;
    out.usedNativeJit = false;
    out.output = vmRes.output;
    out.error = vmRes.error;
    out.liveOwnedAfterRun = vmRes.liveOwnedAfterRun;
    return out;
}

}
