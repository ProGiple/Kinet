#include "kinet/backend/LlvmAotEmitter.hpp"
#include "kinet/backend/CrossToolchain.hpp"

#include "kinet/core/Platform.hpp"
#include "kinet/ir/Serializer.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <queue>
#include <sstream>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace kinet::backend {

namespace {

constexpr bool isLlvmSupportedOp(ir::OpCode op) noexcept {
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
        case OpCode::LoadKF64:
        case OpCode::AddF64:
        case OpCode::SubF64:
        case OpCode::MulF64:
        case OpCode::DivF64:
        case OpCode::NegF64:
        case OpCode::CmpEqF64:
        case OpCode::CmpLtF64:
        case OpCode::CmpLeF64:
        case OpCode::I64ToF64:
        case OpCode::F64ToI64:
        case OpCode::PrintF64:
        case OpCode::AddI64Imm:
        case OpCode::SubI64Imm:
        case OpCode::CmpLtI64Imm:
        case OpCode::CmpLeI64Imm:
            return true;
        default:
            return false;
    }
}

bool collectLlvmReachable(const ir::BytecodeModule& mod,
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
        if (fn.returnSlots > 1) return false;
        for (const uint32_t inst : fn.code) {
            const ir::OpCode op = ir::decodeOp(inst);
            if (!isLlvmSupportedOp(op)) return false;
            if (op == ir::OpCode::Call) {
                const uint16_t calleeIdx = ir::decodeBx(inst);
                if (calleeIdx >= mod.functions.size()) return false;
                if (visited.insert(calleeIdx).second) q.push(calleeIdx);
            }
        }
    }
    return true;
}

std::string targetLinkerFlags(const core::TargetSpec& target) {
    switch (target.os) {
        case core::TargetOS::Linux: {
            std::string flags = "-lstdc++ -lpthread -ldl";
#ifdef KINET_HAVE_OPENSSL
            flags += " -lcrypto";
#endif
#ifdef KINET_HAVE_LIBSODIUM
            flags += " -lsodium";
#endif
#ifdef KINET_HAVE_LIBCRYPT
            flags += " -lcrypt";
#endif
            return flags;
        }
        case core::TargetOS::MacOS:
        case core::TargetOS::IOS:
            return "-lc++ -lpthread";
        case core::TargetOS::Android:
            return "-lc++_static -lc++abi -llog -ldl";
        case core::TargetOS::Windows:
            return "-lws2_32";
    }
    return "-lstdc++ -lpthread -ldl";
}

std::string shellQuote(const std::string& s) {
    return core::platform::quoteShellArg(s);
}

std::filesystem::path resolveRtLibPath(const AotBuildOptions& opts) {
    if (opts.target != core::TargetSpec::host()) {
        const std::string tName = opts.target.shortName();
        if (const char* home = std::getenv("HOME"); home && *home) {
            const std::filesystem::path p = std::filesystem::path(home) / ".kinet" / "lib" / tName / "libkinet-rt.a";
            if (std::filesystem::exists(p)) return p;
        }
        if (!opts.rtLibPath.empty()) {
            const std::filesystem::path p = opts.rtLibPath.parent_path() / tName / "libkinet-rt.a";
            if (std::filesystem::exists(p)) return p;
        }
    }
    if (!opts.rtLibPath.empty() && std::filesystem::exists(opts.rtLibPath)) {
        return opts.rtLibPath;
    }
#ifdef KINET_RT_LIB_PATH
    if (std::filesystem::exists(KINET_RT_LIB_PATH)) {
        return std::filesystem::path(KINET_RT_LIB_PATH);
    }
#endif
    const std::filesystem::path candidates[] = {
        "build/libkinet-rt.a",
        "build/release/libkinet-rt.a",
        "build/debug/libkinet-rt.a",
        "../build/libkinet-rt.a",
    };
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c)) return c;
    }
    return {};
}

}

bool LlvmAotEmitter::canEmitNativeLlvm(const ir::BytecodeModule& mod, std::string_view entryName) {
    if (!mod.runtimeBootstrap.empty()) return false;
    std::vector<uint16_t> order;
    return collectLlvmReachable(mod, entryName, order);
}

std::string LlvmAotEmitter::emitLlvmIr(const ir::BytecodeModule& mod,
                                       std::string_view entryName,
                                       const core::TargetSpec& target) {
    std::vector<uint16_t> funcs;
    if (!mod.runtimeBootstrap.empty() || !collectLlvmReachable(mod, entryName, funcs)) {
        return {};
    }

    std::ostringstream os;
    os << "; Kinet LLVM IR AOT Output (SSA)\n";
    os << "target datalayout = \"" << target.llvmDataLayout() << "\"\n";
    os << "target triple = \"" << target.llvmTriple() << "\"\n\n";
    os << "declare void @kn_rt_print_i64(i64)\n";
    os << "declare void @kn_rt_print_f64(double)\n";
    os << "declare void @kn_rt_print_bool(i32)\n";
    os << "declare i64 @kn_rt_pow_i64(i64, i64)\n";
    os << "declare void @kn_rt_trap_div0()\n";
    os << "declare void @kn_rt_trap_stack_overflow()\n\n";

    for (const uint16_t fIdx : funcs) {
        const auto& fn = mod.functions[fIdx];
        const size_t codeLen = fn.code.size();
        const uint16_t numRegs = std::max<uint16_t>(1, std::max<uint16_t>(fn.maxRegs, fn.paramSlots));

        os << "define i64 @kn_fn_" << fIdx << "(";
        for (uint8_t p = 0; p < fn.paramSlots; ++p) {
            os << "i64 %arg" << static_cast<unsigned>(p) << ", ";
        }
        os << "i64 %depth) {\n";
        os << "entry:\n";
        os << "  %depth_next = add i64 %depth, 1\n";
        os << "  %ovf = icmp uge i64 %depth_next, 4096\n";
        os << "  br i1 %ovf, label %trap_stack, label %alloc_regs\n";
        os << "trap_stack:\n";
        os << "  call void @kn_rt_trap_stack_overflow()\n";
        os << "  unreachable\n";
        os << "alloc_regs:\n";
        for (uint16_t r = 0; r < numRegs; ++r) {
            os << "  %r" << r << " = alloca i64\n";
        }
        for (uint8_t p = 0; p < fn.paramSlots; ++p) {
            os << "  store i64 %arg" << static_cast<unsigned>(p) << ", ptr %r" << static_cast<unsigned>(p) << "\n";
        }
        os << "  br label %bb_0\n";

        size_t tmpId = 0;
        auto nextTmp = [&]() { return "%t" + std::to_string(tmpId++); };
        auto emitLoad = [&](uint32_t slot) -> std::string {
            const std::string v = nextTmp();
            os << "  " << v << " = load i64, ptr %r" << slot << "\n";
            return v;
        };
        auto emitStore = [&](uint32_t slot, const std::string& val) {
            os << "  store i64 " << val << ", ptr %r" << slot << "\n";
        };
        auto emitLoadF64 = [&](uint32_t slot) -> std::string {
            const std::string iv = emitLoad(slot);
            const std::string fv = nextTmp();
            os << "  " << fv << " = bitcast i64 " << iv << " to double\n";
            return fv;
        };
        auto emitStoreF64 = [&](uint32_t slot, const std::string& fval) {
            const std::string iv = nextTmp();
            os << "  " << iv << " = bitcast double " << fval << " to i64\n";
            emitStore(slot, iv);
        };

        bool terminated = false;
        for (size_t ip = 0; ip < codeLen; ++ip) {
            if (ip > 0) {
                if (!terminated) os << "  br label %bb_" << ip << "\n";
                os << "bb_" << ip << ":\n";
            } else {
                os << "bb_0:\n";
            }
            terminated = false;

            const uint32_t inst = fn.code[ip];
            const ir::OpCode op = ir::decodeOp(inst);
            const uint8_t a = ir::decodeA(inst);
            const uint8_t b = ir::decodeB(inst);
            const uint8_t c = ir::decodeC(inst);
            const uint16_t bx = ir::decodeBx(inst);
            const int16_t sbx = ir::decodeSBx(inst);

            auto emitBin = [&](const char* llvmOp) {
                const std::string lhs = emitLoad(b);
                const std::string rhs = emitLoad(c);
                const std::string res = nextTmp();
                os << "  " << res << " = " << llvmOp << " i64 " << lhs << ", " << rhs << "\n";
                emitStore(a, res);
            };
            auto emitBinF64 = [&](const char* llvmOp) {
                const std::string lhs = emitLoadF64(b);
                const std::string rhs = emitLoadF64(c);
                const std::string res = nextTmp();
                os << "  " << res << " = " << llvmOp << " double " << lhs << ", " << rhs << "\n";
                emitStoreF64(a, res);
            };
            auto emitCmp = [&](const char* pred) {
                const std::string lhs = emitLoad(b);
                const std::string rhs = emitLoad(c);
                const std::string cmp = nextTmp();
                const std::string ext = nextTmp();
                os << "  " << cmp << " = icmp " << pred << " i64 " << lhs << ", " << rhs << "\n";
                os << "  " << ext << " = zext i1 " << cmp << " to i64\n";
                emitStore(a, ext);
            };
            auto emitCmpF64 = [&](const char* pred) {
                const std::string lhs = emitLoadF64(b);
                const std::string rhs = emitLoadF64(c);
                const std::string cmp = nextTmp();
                const std::string ext = nextTmp();
                os << "  " << cmp << " = fcmp " << pred << " double " << lhs << ", " << rhs << "\n";
                os << "  " << ext << " = zext i1 " << cmp << " to i64\n";
                emitStore(a, ext);
            };

            switch (op) {
                case ir::OpCode::Nop:
                    break;
                case ir::OpCode::LoadI16:
                    emitStore(a, std::to_string(static_cast<int64_t>(sbx)));
                    break;
                case ir::OpCode::LoadKI64:
                    if (bx >= mod.constants.ints.size()) return {};
                    emitStore(a, std::to_string(mod.constants.ints[bx]));
                    break;
                case ir::OpCode::LoadKF64: {
                    if (bx >= mod.constants.floats.size()) return {};
                    uint64_t bits = 0;
                    std::memcpy(&bits, &mod.constants.floats[bx], sizeof(double));
                    emitStore(a, std::to_string(static_cast<int64_t>(bits)));
                    break;
                }
                case ir::OpCode::LoadBool:
                    emitStore(a, b != 0 ? "1" : "0");
                    break;
                case ir::OpCode::Mov: {
                    const std::string v = emitLoad(b);
                    emitStore(a, v);
                    break;
                }
                case ir::OpCode::MovN:
                    for (uint8_t k = 0; k < c; ++k) {
                        const std::string v = emitLoad(static_cast<uint32_t>(b) + k);
                        emitStore(static_cast<uint32_t>(a) + k, v);
                    }
                    break;
                case ir::OpCode::AddI64: emitBin("add"); break;
                case ir::OpCode::SubI64: emitBin("sub"); break;
                case ir::OpCode::MulI64: emitBin("mul"); break;
                case ir::OpCode::AddI64Imm: {
                    const std::string lhs = emitLoad(b);
                    const std::string res = nextTmp();
                    os << "  " << res << " = add i64 " << lhs << ", " << static_cast<int64_t>(static_cast<int8_t>(c)) << "\n";
                    emitStore(a, res);
                    break;
                }
                case ir::OpCode::SubI64Imm: {
                    const std::string lhs = emitLoad(b);
                    const std::string res = nextTmp();
                    os << "  " << res << " = sub i64 " << lhs << ", " << static_cast<int64_t>(static_cast<int8_t>(c)) << "\n";
                    emitStore(a, res);
                    break;
                }
                case ir::OpCode::DivI64:
                case ir::OpCode::ModI64: {
                    const std::string lhs = emitLoad(b);
                    const std::string rhs = emitLoad(c);
                    const std::string is0 = nextTmp();
                    const std::string ismin = nextTmp();
                    const std::string ism1 = nextTmp();
                    const std::string ovfdiv = nextTmp();
                    const std::string bad = nextTmp();
                    os << "  " << is0 << " = icmp eq i64 " << rhs << ", 0\n";
                    os << "  " << ismin << " = icmp eq i64 " << lhs << ", -9223372036854775808\n";
                    os << "  " << ism1 << " = icmp eq i64 " << rhs << ", -1\n";
                    os << "  " << ovfdiv << " = and i1 " << ismin << ", " << ism1 << "\n";
                    os << "  " << bad << " = or i1 " << is0 << ", " << ovfdiv << "\n";
                    os << "  br i1 " << bad << ", label %div_trap_" << ip << ", label %div_ok_" << ip << "\n";
                    os << "div_trap_" << ip << ":\n";
                    os << "  call void @kn_rt_trap_div0()\n";
                    os << "  unreachable\n";
                    os << "div_ok_" << ip << ":\n";
                    const std::string res = nextTmp();
                    os << "  " << res << " = " << (op == ir::OpCode::DivI64 ? "sdiv" : "srem")
                       << " i64 " << lhs << ", " << rhs << "\n";
                    emitStore(a, res);
                    break;
                }
                case ir::OpCode::BandI64: emitBin("and"); break;
                case ir::OpCode::BorI64: emitBin("or"); break;
                case ir::OpCode::ShlI64: emitBin("shl"); break;
                case ir::OpCode::ShrI64: emitBin("ashr"); break;
                case ir::OpCode::PowI64: {
                    const std::string lhs = emitLoad(b);
                    const std::string rhs = emitLoad(c);
                    const std::string res = nextTmp();
                    os << "  " << res << " = call i64 @kn_rt_pow_i64(i64 " << lhs << ", i64 " << rhs << ")\n";
                    emitStore(a, res);
                    break;
                }
                case ir::OpCode::NegI64: {
                    const std::string v = emitLoad(b);
                    const std::string res = nextTmp();
                    os << "  " << res << " = sub i64 0, " << v << "\n";
                    emitStore(a, res);
                    break;
                }
                case ir::OpCode::AddF64: emitBinF64("fadd"); break;
                case ir::OpCode::SubF64: emitBinF64("fsub"); break;
                case ir::OpCode::MulF64: emitBinF64("fmul"); break;
                case ir::OpCode::DivF64: emitBinF64("fdiv"); break;
                case ir::OpCode::NegF64: {
                    const std::string v = emitLoadF64(b);
                    const std::string res = nextTmp();
                    os << "  " << res << " = fneg double " << v << "\n";
                    emitStoreF64(a, res);
                    break;
                }
                case ir::OpCode::I64ToF64: {
                    const std::string v = emitLoad(b);
                    const std::string fv = nextTmp();
                    os << "  " << fv << " = sitofp i64 " << v << " to double\n";
                    emitStoreF64(a, fv);
                    break;
                }
                case ir::OpCode::F64ToI64: {
                    const std::string fv = emitLoadF64(b);
                    const std::string iv = nextTmp();
                    os << "  " << iv << " = fptosi double " << fv << " to i64\n";
                    emitStore(a, iv);
                    break;
                }
                case ir::OpCode::CmpEqI64: emitCmp("eq"); break;
                case ir::OpCode::CmpNeI64: emitCmp("ne"); break;
                case ir::OpCode::CmpLtI64: emitCmp("slt"); break;
                case ir::OpCode::CmpLeI64: emitCmp("sle"); break;
                case ir::OpCode::CmpGtI64: emitCmp("sgt"); break;
                case ir::OpCode::CmpGeI64: emitCmp("sge"); break;
                case ir::OpCode::CmpLtI64Imm: {
                    const std::string lhs = emitLoad(b);
                    const std::string cmp = nextTmp();
                    const std::string ext = nextTmp();
                    os << "  " << cmp << " = icmp slt i64 " << lhs << ", " << static_cast<int64_t>(static_cast<int8_t>(c)) << "\n";
                    os << "  " << ext << " = zext i1 " << cmp << " to i64\n";
                    emitStore(a, ext);
                    break;
                }
                case ir::OpCode::CmpLeI64Imm: {
                    const std::string lhs = emitLoad(b);
                    const std::string cmp = nextTmp();
                    const std::string ext = nextTmp();
                    os << "  " << cmp << " = icmp sle i64 " << lhs << ", " << static_cast<int64_t>(static_cast<int8_t>(c)) << "\n";
                    os << "  " << ext << " = zext i1 " << cmp << " to i64\n";
                    emitStore(a, ext);
                    break;
                }
                case ir::OpCode::CmpEqF64: emitCmpF64("oeq"); break;
                case ir::OpCode::CmpLtF64: emitCmpF64("olt"); break;
                case ir::OpCode::CmpLeF64: emitCmpF64("ole"); break;
                case ir::OpCode::NotBool: {
                    const std::string v = emitLoad(b);
                    const std::string cmp = nextTmp();
                    const std::string ext = nextTmp();
                    os << "  " << cmp << " = icmp eq i64 " << v << ", 0\n";
                    os << "  " << ext << " = zext i1 " << cmp << " to i64\n";
                    emitStore(a, ext);
                    break;
                }
                case ir::OpCode::Jmp: {
                    const ptrdiff_t target = static_cast<ptrdiff_t>(ip + 1) + sbx;
                    if (target < 0 || static_cast<size_t>(target) > codeLen) return {};
                    os << "  br label %bb_" << target << "\n";
                    terminated = true;
                    break;
                }
                case ir::OpCode::JmpIfFalse: {
                    const ptrdiff_t target = static_cast<ptrdiff_t>(ip + 1) + sbx;
                    if (target < 0 || static_cast<size_t>(target) > codeLen) return {};
                    const std::string v = emitLoad(a);
                    const std::string cond = nextTmp();
                    os << "  " << cond << " = icmp eq i64 " << v << ", 0\n";
                    os << "  br i1 " << cond << ", label %bb_" << target << ", label %bb_" << (ip + 1) << "\n";
                    terminated = true;
                    break;
                }
                case ir::OpCode::JmpIfTrue: {
                    const ptrdiff_t target = static_cast<ptrdiff_t>(ip + 1) + sbx;
                    if (target < 0 || static_cast<size_t>(target) > codeLen) return {};
                    const std::string v = emitLoad(a);
                    const std::string cond = nextTmp();
                    os << "  " << cond << " = icmp ne i64 " << v << ", 0\n";
                    os << "  br i1 " << cond << ", label %bb_" << target << ", label %bb_" << (ip + 1) << "\n";
                    terminated = true;
                    break;
                }
                case ir::OpCode::Call: {
                    const auto& callee = mod.functions[bx];
                    std::vector<std::string> argVals;
                    argVals.reserve(callee.paramSlots);
                    for (uint8_t p = 0; p < callee.paramSlots; ++p) {
                        argVals.push_back(emitLoad(static_cast<uint32_t>(a) + p));
                    }
                    const std::string res = nextTmp();
                    os << "  " << res << " = call i64 @kn_fn_" << bx << "(";
                    for (uint8_t p = 0; p < callee.paramSlots; ++p) {
                        os << "i64 " << argVals[p] << ", ";
                    }
                    os << "i64 %depth_next)\n";
                    if (callee.returnSlots > 0) {
                        emitStore(a, res);
                    }
                    break;
                }
                case ir::OpCode::Ret:
                    if (b > 0) {
                        const std::string rv = emitLoad(a);
                        os << "  ret i64 " << rv << "\n";
                    } else {
                        os << "  ret i64 0\n";
                    }
                    terminated = true;
                    break;
                case ir::OpCode::PrintI64: {
                    const std::string v = emitLoad(a);
                    os << "  call void @kn_rt_print_i64(i64 " << v << ")\n";
                    break;
                }
                case ir::OpCode::PrintF64: {
                    const std::string v = emitLoadF64(a);
                    os << "  call void @kn_rt_print_f64(double " << v << ")\n";
                    break;
                }
                case ir::OpCode::PrintBool: {
                    const std::string v = emitLoad(a);
                    const std::string tr = nextTmp();
                    os << "  " << tr << " = trunc i64 " << v << " to i32\n";
                    os << "  call void @kn_rt_print_bool(i32 " << tr << ")\n";
                    break;
                }
                default:
                    break;
            }
        }
        if (!terminated) os << "  br label %bb_" << codeLen << "\n";
        os << "bb_" << codeLen << ":\n";
        os << "  ret i64 0\n";
        os << "}\n\n";
    }

    const auto& entryFn = mod.functions[funcs.front()];
    os << "define i32 @main() {\n";
    os << "  %res = call i64 @kn_fn_" << funcs.front() << "(";
    for (uint8_t p = 0; p < entryFn.paramSlots; ++p) {
        os << "i64 0, ";
    }
    os << "i64 0)\n";
    os << "  ret i32 0\n";
    os << "}\n";
    return os.str();
}

AotBuildResult LlvmAotEmitter::buildExecutable(const ir::BytecodeModule& mod,
                                               std::string_view entryName,
                                               const std::filesystem::path& outputExe,
                                               const AotBuildOptions& opts) {
    AotBuildResult res;
    res.outputPath = outputExe;

    if (canEmitNativeLlvm(mod, entryName)) {
        res.usedLlvmNative = true;
        res.llvmIr = emitLlvmIr(mod, entryName, opts.target);
        if (opts.emitLlvmOnly) {
            const std::filesystem::path llPath = opts.llvmIrOutPath.empty() ? outputExe : opts.llvmIrOutPath;
            std::ofstream out(llPath);
            if (!out) {
                res.error = "Failed to write LLVM IR to " + llPath.string();
                return res;
            }
            out << res.llvmIr;
            res.outputPath = llPath;
            res.ok = true;
            return res;
        }
    } else if (opts.emitLlvmOnly) {
        res.error = "Native LLVM IR (--emit-llvm) is not supported for GC/string/object opcodes in this program; use 'kn build' without --emit-llvm for standalone AOT executable.";
        return res;
    }

    const bool isCross = (opts.target != core::TargetSpec::host());
    if (isCross && !CrossToolchain::isTargetRuntimeInstalled(opts.target)) {
        std::string buildErr;
        if (!CrossToolchain::buildTargetRuntime(opts.target, opts.sysroot, false, buildErr, &std::cerr)) {
            res.error = buildErr;
            return res;
        }
    }

    const std::filesystem::path rtLib = resolveRtLibPath(opts);
    if (rtLib.empty()) {
        res.error = "libkinet-rt.a not found; build kinet-rt or run 'kn target add " + opts.target.shortName() + "'";
        return res;
    }

    const std::filesystem::path vmLib = rtLib.parent_path() / "libkinet-vm.a";
    const std::string extraLibs = std::filesystem::exists(vmLib)
        ? (" " + shellQuote(vmLib.string()))
        : std::string{};

    const ResolvedToolchain tc = CrossToolchain::resolveToolchain(opts.target, opts.sysroot);
    std::string linkFlags = tc.available ? tc.extraLinkFlags : targetLinkerFlags(opts.target);
    if (!isCross) {
        linkFlags = targetLinkerFlags(opts.target);
    }

    static std::atomic<uint64_t> tmpSeq{0};
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const std::string uniqueTag = std::to_string(pid) + "_" + std::to_string(tmpSeq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
    if (res.usedLlvmNative) {
        const std::filesystem::path llPath = opts.llvmIrOutPath.empty()
            ? (tmpDir / (outputExe.stem().string() + "_" + uniqueTag + "_aot.ll"))
            : opts.llvmIrOutPath;
        {
            std::ofstream out(llPath);
            if (!out) {
                res.error = "Failed to write temporary LLVM IR file";
                return res;
            }
            out << res.llvmIr;
        }
        std::string cmd;
        if (isCross && tc.available && !tc.isClang) {
            const std::filesystem::path objPath = tmpDir / (outputExe.stem().string() + "_" + uniqueTag + "_aot.o");
            const std::string llCompile = shellQuote(opts.compilerPath) + " -O2 -Wno-override-module --target=" + opts.target.llvmTriple() +
                                          " -c " + shellQuote(llPath.string()) + " -o " + shellQuote(objPath.string()) + " 2>&1";
            const int cRc = std::system(llCompile.c_str());
            if (cRc != 0) {
                if (opts.llvmIrOutPath.empty()) { std::error_code ec; std::filesystem::remove(llPath, ec); }
                res.error = "AOT LLVM IR compile failed (cmd: " + llCompile + ")";
                return res;
            }
            cmd = shellQuote(tc.cxx) + " " + tc.extraCompileFlags + " " + shellQuote(objPath.string()) + " " +
                  shellQuote(rtLib.string()) + extraLibs + " " + linkFlags + " -o " + shellQuote(outputExe.string()) + " 2>&1";
            const int rc = std::system(cmd.c_str());
            { std::error_code ec; std::filesystem::remove(objPath, ec); }
            if (opts.llvmIrOutPath.empty()) { std::error_code ec; std::filesystem::remove(llPath, ec); }
            if (rc != 0) {
                res.error = "AOT link failed (cmd: " + cmd + ")";
                return res;
            }
            res.ok = true;
            return res;
        }
        std::string clangTargetFlags;
        if (isCross) clangTargetFlags += " --target=" + opts.target.llvmTriple();
        if (!opts.sysroot.empty()) clangTargetFlags += " --sysroot=" + shellQuote(opts.sysroot.string());
        cmd = shellQuote(opts.compilerPath) + " -O2 -Wno-override-module" + clangTargetFlags + " " +
              shellQuote(llPath.string()) + " " +
              shellQuote(rtLib.string()) + extraLibs + " " + linkFlags + " -o " +
              shellQuote(outputExe.string()) + " 2>&1";
        const int rc = std::system(cmd.c_str());
        if (opts.llvmIrOutPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(llPath, ec);
        }
        if (rc != 0) {
            res.error = "AOT link failed (cmd: " + cmd + ")";
            return res;
        }
        res.ok = true;
        return res;
    }

    auto escapeCppStr = [](std::string_view sv) {
        std::string out;
        out.reserve(sv.size());
        for (char c : sv) {
            if (c == '\\' || c == '"') out.push_back('\\');
            if (c != '\r' && c != '\n') out.push_back(c);
        }
        return out;
    };

    const std::vector<uint8_t> kbcBytes = ir::KbcSerializer::serialize(mod);
    const std::filesystem::path cppPath = tmpDir / (outputExe.stem().string() + "_" + uniqueTag + "_aot_driver.cpp");
    {
        std::ofstream out(cppPath);
        if (!out) {
            res.error = "Failed to write temporary AOT driver";
            return res;
        }
        out << "#include <cstddef>\n#include <cstdint>\n";
        out << "extern \"C\" int32_t kn_rt_exec_kbc_args(const uint8_t* kbc_bytes, size_t kbc_len, const char* entry_name, int argc, char** argv);\n";
        out << "static const uint8_t kKinetKbc[] = {\n";
        for (size_t i = 0; i < kbcBytes.size(); ++i) {
            if (i % 16 == 0) out << "  ";
            out << static_cast<unsigned>(kbcBytes[i]);
            if (i + 1 < kbcBytes.size()) out << ",";
            if (i % 16 == 15 || i + 1 == kbcBytes.size()) out << "\n";
        }
        out << "};\n";
        out << "int main(int argc, char** argv) {\n";
        out << "  return kn_rt_exec_kbc_args(kKinetKbc, sizeof(kKinetKbc), \"" << escapeCppStr(entryName) << "\", argc, argv);\n";
        out << "}\n";
    }

    if (isCross && !tc.available) {
        std::error_code ec;
        std::filesystem::remove(cppPath, ec);
        res.error = "No cross-toolchain for '" + opts.target.shortName() + "'. " + tc.installHint;
        return res;
    }
    const std::string driverCompiler = tc.available ? shellQuote(tc.cxx) : (isCross ? shellQuote(opts.compilerPath) : std::string("g++"));
    const std::string compileFlags = tc.available ? (" " + tc.extraCompileFlags) : std::string{};
    const std::string cmd = driverCompiler + " -std=c++20 -O2" + compileFlags + " " +
                            shellQuote(cppPath.string()) + " " +
                            shellQuote(rtLib.string()) + extraLibs + " " + linkFlags + " -o " +
                            shellQuote(outputExe.string()) + " 2>&1";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    std::filesystem::remove(cppPath, ec);
    if (rc != 0) {
        res.error = "AOT standalone build failed (cmd: " + cmd + ")";
        return res;
    }
    res.ok = true;
    return res;
}

}
