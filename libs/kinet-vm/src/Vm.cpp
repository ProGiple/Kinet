#include "kinet/vm/Vm.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>

namespace kinet::vm {

namespace {

inline int64_t asI64(uint64_t v) noexcept { return std::bit_cast<int64_t>(v); }
inline uint64_t fromI64(int64_t v) noexcept { return std::bit_cast<uint64_t>(v); }
inline double asF64(uint64_t v) noexcept { return std::bit_cast<double>(v); }
inline uint64_t fromF64(double v) noexcept { return std::bit_cast<uint64_t>(v); }

inline ObjectHeader* asObjPtr(uint64_t v) noexcept {
    return reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(v));
}

inline uint64_t fromObjPtr(ObjectHeader* p) noexcept {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}

std::string_view formatDoubleBuf(double v, char* buf, size_t cap) noexcept {
    const auto [ptr, ec] = std::to_chars(buf, buf + cap, v);
    if (ec == std::errc{}) {
        return std::string_view(buf, static_cast<size_t>(ptr - buf));
    }
    return "0";
}

inline uint64_t readPackedBits(const uint64_t* slots, const ir::BitFieldDesc& bf) noexcept {
    const uint32_t wordIdx = bf.bitOffset / 64u;
    const uint32_t bitInWord = bf.bitOffset % 64u;
    const uint8_t width = bf.bitWidth;
    if (width == 0 || width > 64u) return 0;

    uint64_t raw = slots[wordIdx] >> bitInWord;
    if (bitInWord + width > 64u) {
        raw |= (slots[wordIdx + 1u] << (64u - bitInWord));
    }

    if (width < 64u) {
        const uint64_t mask = (uint64_t(1) << width) - 1u;
        raw &= mask;
        if (bf.isSigned && (raw & (uint64_t(1) << (width - 1u))) != 0) {
            raw |= ~mask;
        }
    }
    return raw;
}

inline void writePackedBits(uint64_t* slots, const ir::BitFieldDesc& bf, uint64_t val) noexcept {
    const uint32_t wordIdx = bf.bitOffset / 64u;
    const uint32_t bitInWord = bf.bitOffset % 64u;
    const uint8_t width = bf.bitWidth;
    if (width == 0 || width > 64u) return;
    const uint64_t mask = (width == 64u) ? ~uint64_t(0) : ((uint64_t(1) << width) - 1u);
    const uint64_t maskedVal = val & mask;

    const uint64_t loMask = mask << bitInWord;
    slots[wordIdx] = (slots[wordIdx] & ~loMask) | (maskedVal << bitInWord);
    if (bitInWord + width > 64u) {
        const uint32_t hiBits = (bitInWord + width) - 64u;
        const uint64_t hiMask = (uint64_t(1) << hiBits) - 1u;
        slots[wordIdx + 1u] = (slots[wordIdx + 1u] & ~hiMask) | (maskedVal >> (64u - bitInWord));
    }
}

int64_t ipow(int64_t base, int64_t exp) noexcept {
    uint64_t result = 1;
    uint64_t e = static_cast<uint64_t>(exp);
    uint64_t b = static_cast<uint64_t>(base);
    while (e > 0) {
        if ((e & 1u) != 0) result *= b;
        b *= b;
        e >>= 1u;
    }
    return static_cast<int64_t>(result);
}

bool validateBytecodeModule(const ir::BytecodeModule& mod, std::string& outErr) {
    using namespace ir;
    if (mod.initFuncIdx && *mod.initFuncIdx >= mod.functions.size()) {
        outErr = "Invalid initFuncIdx in bytecode module";
        return false;
    }
    for (const auto& cls : mod.classes) {
        for (const auto& bf : cls.bitFields) {
            if (bf.bitWidth == 0 || bf.bitWidth > 64u) {
                outErr = "Invalid bitfield width in class '" + cls.name + "'";
                return false;
            }
            const uint32_t endWord = (static_cast<uint32_t>(bf.bitOffset) + bf.bitWidth - 1u) / 64u;
            if (endWord >= cls.totalSlots) {
                outErr = "Bitfield out of bounds in class '" + cls.name + "'";
                return false;
            }
        }
        for (const uint16_t fnIdx : cls.vtable) {
            if (fnIdx != 0xFFFFu && fnIdx >= mod.functions.size()) {
                outErr = "Invalid vtable function index in class '" + cls.name + "'";
                return false;
            }
        }
    }
    for (const auto& fn : mod.functions) {
        const size_t codeLen = fn.code.size();
        for (size_t ip = 0; ip < codeLen; ++ip) {
            const uint32_t inst = fn.code[ip];
            const OpCode op = decodeOp(inst);
            if (static_cast<uint8_t>(op) >= static_cast<uint8_t>(OpCode::Count)) {
                outErr = "Invalid opcode in function '" + fn.name + "'";
                return false;
            }
            switch (op) {
                case OpCode::LoadKI64:
                    if (decodeBx(inst) >= mod.constants.ints.size()) {
                        outErr = "Int constant index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::LoadKF64:
                    if (decodeBx(inst) >= mod.constants.floats.size()) {
                        outErr = "Float constant index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::LoadKStr:
                    if (decodeBx(inst) >= mod.constants.strings.size()) {
                        outErr = "String constant index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::NewObjSafe:
                case OpCode::NewObjOwned:
                case OpCode::NewObjArena:
                    if (decodeBx(inst) >= mod.classes.size()) {
                        outErr = "Class index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::Call:
                    if (decodeBx(inst) >= mod.functions.size()) {
                        outErr = "Call function index out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::LoadGlobal:
                case OpCode::SetGlobal:
                    if (decodeBx(inst) >= mod.globalSlots) {
                        outErr = "Global slot out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                case OpCode::Jmp:
                case OpCode::JmpIfFalse:
                case OpCode::JmpIfTrue: {
                    const ptrdiff_t target = static_cast<ptrdiff_t>(ip + 1) + decodeSBx(inst);
                    if (target < 0 || static_cast<size_t>(target) >= codeLen) {
                        outErr = "Jump target out of bounds in '" + fn.name + "'";
                        return false;
                    }
                    break;
                }
                default:
                    break;
            }
        }
        for (const auto& eh : fn.exceptionHandlers) {
            if (eh.tryStart > codeLen || eh.tryEnd > codeLen || eh.handlerIp >= codeLen) {
                outErr = "Exception handler IP out of bounds in '" + fn.name + "'";
                return false;
            }
        }
    }
    return true;
}

} // namespace

VirtualMachine::VirtualMachine() : stack_(kStackSlots, 0) {}

bool VirtualMachine::validateModule(const ir::BytecodeModule& module, std::string& outError) {
    return validateBytecodeModule(module, outError);
}

void VirtualMachine::scanGcRoots(const ir::BytecodeModule& module,
                                 const std::function<void(ObjectHeader*)>& markRoot,
                                 ObjectHeader* activeException) noexcept {
    if (activeException) markRoot(activeException);
    for (const uint16_t gSlot : module.globalRefSlots) {
        if (gSlot < globals_.size()) {
            if (ObjectHeader* obj = asObjPtr(globals_[gSlot])) markRoot(obj);
        }
    }
    for (size_t fi = 0; fi < frameCount_; ++fi) {
        const auto& f = frames_[fi];
        if (!f.fn) continue;
        const uint64_t* baseRegs = stack_.data() + f.base;
        for (const uint8_t slot : f.fn->refRegSlots) {
            if (ObjectHeader* obj = asObjPtr(baseRegs[slot])) {
                markRoot(obj);
            }
        }
        for (const auto& us : f.fn->unionRegSlots) {
            const uint32_t tag = static_cast<uint32_t>(baseRegs[us.tagReg]);
            if (std::find(us.refTags.begin(), us.refTags.end(), tag) != us.refTags.end()) {
                if (ObjectHeader* obj = asObjPtr(baseRegs[us.tagReg + 1])) {
                    markRoot(obj);
                }
            }
        }
    }
}

VmResult VirtualMachine::execute(const ir::BytecodeModule& module,
                                 std::string_view entryFunc,
                                 const VmConfig& config) {
    if (config.debugTrace && config.traceOut) {
        return executeImpl<true>(module, entryFunc, config);
    }
    return executeImpl<false>(module, entryFunc, config);
}

template <bool DebugTrace>
VmResult VirtualMachine::executeImpl(const ir::BytecodeModule& module,
                                     std::string_view entryFunc,
                                     const VmConfig& config) {
    using namespace ir;

    VmResult result;
    if (!config.skipValidation) {
        std::string validErr;
        if (!validateBytecodeModule(module, validErr)) {
            result.ok = false;
            result.error = std::move(validErr);
            return result;
        }
    }
    const FunctionChunk* entry = module.findFunction(entryFunc);
    if (!entry) {
        result.ok = false;
        result.error = "Entry function not found: " + std::string(entryFunc);
        return result;
    }

    heap_.reset();
    frameCount_ = 0;
    dynReflectTypes_.clear();
    globals_.assign(module.globalSlots, 0u);

    bool runningInit = module.initFuncIdx.has_value();
    const FunctionChunk* startFn = runningInit ? &module.functions[*module.initFuncIdx] : entry;
    std::fill_n(stack_.begin(), startFn->maxRegs + 4, 0u);
    if (!runningInit && config.initRegs) config.initRegs(heap_, module, stack_.data());
    frames_[frameCount_++] = CallFrame{.fn = startFn, .base = 0, .ip = 0};

    CallFrame* frame = &frames_[frameCount_ - 1];
    const uint32_t* code = frame->fn->code.data();
    const uint32_t* ip = code;
    uint64_t* regs = stack_.data() + frame->base;
    uint32_t inst = 0;
    uint64_t opCount = 0;
    ObjectHeader* activeException = nullptr;

    auto syncIp = [&]() noexcept {
        if (frameCount_ > 0 && code) {
            frame->ip = static_cast<size_t>(ip - code);
        }
    };

    auto rootScanner = [&](const std::function<void(ObjectHeader*)>& markRoot) {
        scanGcRoots(module, markRoot, activeException);
    };

    auto finish = [&](bool ok, std::string errMsg = {}) -> VmResult {
        result.ok = ok;
        result.error = std::move(errMsg);
        result.instructionsExecuted = opCount;
        result.liveOwnedAfterRun = heap_.liveOwnedCount();
        result.liveGcAfterRun = heap_.liveGcCount();
        result.totalOwnedAllocs = heap_.totalOwnedAllocs();
        result.totalGcAllocs = heap_.totalGcAllocs();
        result.totalArenaAllocs = heap_.totalArenaAllocs();
        result.arenaChunksAllocated = heap_.arenaChunksAllocated();
        result.arenaChunkReuses = heap_.arenaChunkReuses();
        result.slabAllocs = heap_.slabAllocs();
        result.gcCycles = heap_.gcCycles();
        result.gcObjectsCollected = heap_.gcObjectsCollected();
        heap_.releaseAll(&module);
        return result;
    };

    auto fail = [&](std::string msg) -> VmResult {
        syncIp();
        result.stackTrace.clear();
        for (size_t fi = frameCount_; fi > 0; --fi) {
            const CallFrame& f = frames_[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            result.stackTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        std::string fnName = "<unknown>";
        uint32_t line = 0;
        if (frameCount_ > 0) {
            const CallFrame& top = frames_[frameCount_ - 1];
            fnName = top.fn->name;
            const size_t lineIdx = (top.ip > 0) ? (top.ip - 1) : 0;
            line = (lineIdx < top.fn->lines.size()) ? top.fn->lines[lineIdx] : 0;
        }
        return finish(false, "Runtime error in " + fnName +
                             " (line " + std::to_string(line) + "): " + std::move(msg));
    };

    auto failUnhandled = [&](std::string msg,
                             std::vector<std::string> savedTrace,
                             std::string throwFnName,
                             uint32_t throwLine) -> VmResult {
        result.stackTrace = std::move(savedTrace);
        return finish(false, "Runtime error in " + throwFnName +
                             " (line " + std::to_string(throwLine) + "): " + std::move(msg));
    };

    auto dispatchException = [&](ObjectHeader* exObj) -> bool {
        activeException = exObj;
        while (frameCount_ > 0) {
            CallFrame& cur = frames_[frameCount_ - 1];
            const uint32_t throwIp = (cur.ip > 0) ? static_cast<uint32_t>(cur.ip - 1) : 0u;
            for (const auto& h : cur.fn->exceptionHandlers) {
                if (throwIp >= h.tryStart && throwIp < h.tryEnd) {
                    heap_.exitArenasDownTo(cur.arenaBaseDepth + h.arenaDepth, module);
                    frame = &frames_[frameCount_ - 1];
                    code = frame->fn->code.data();
                    regs = stack_.data() + frame->base;
                    if (!h.isUnwind) {
                        regs[h.errReg] = fromObjPtr(activeException);
                        activeException = nullptr;
                    }
                    frame->ip = h.handlerIp;
                    ip = code + h.handlerIp;
                    return true;
                }
            }
            heap_.exitArenasDownTo(cur.arenaBaseDepth, module);
            --frameCount_;
        }
        return false;
    };

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"

    static const void* const kDispatch[static_cast<size_t>(OpCode::Count)] = {
        &&OP_NOP,
        &&OP_LOAD_I16, &&OP_LOAD_K_I64, &&OP_LOAD_K_F64, &&OP_LOAD_K_STR,
        &&OP_LOAD_BOOL, &&OP_LOAD_NULL, &&OP_MOV, &&OP_MOV_N,
        &&OP_STR_CLONE, &&OP_STR_FREE, &&OP_STR_CONCAT, &&OP_STR_LEN, &&OP_STR_EQ,
        &&OP_TO_STR_I64, &&OP_TO_STR_F64, &&OP_TO_STR_BOOL,
        &&OP_NEW_OBJ_SAFE, &&OP_NEW_OBJ_OWNED, &&OP_FREE_OBJ,
        &&OP_GET_FIELD, &&OP_SET_FIELD, &&OP_GET_FIELD_STR, &&OP_SET_FIELD_STR,
        &&OP_NEW_ARR, &&OP_ARR_LEN, &&OP_ARR_GET, &&OP_ARR_SET,
        &&OP_ADD_I64, &&OP_SUB_I64, &&OP_MUL_I64, &&OP_DIV_I64, &&OP_MOD_I64, &&OP_POW_I64, &&OP_NEG_I64,
        &&OP_ADD_F64, &&OP_SUB_F64, &&OP_MUL_F64, &&OP_DIV_F64, &&OP_MOD_F64, &&OP_POW_F64, &&OP_NEG_F64,
        &&OP_BAND_I64, &&OP_BOR_I64, &&OP_SHL_I64, &&OP_SHR_I64,
        &&OP_I64_TO_F64, &&OP_F64_TO_I64,
        &&OP_CMP_EQ_I64, &&OP_CMP_NE_I64, &&OP_CMP_LT_I64, &&OP_CMP_LE_I64, &&OP_CMP_GT_I64, &&OP_CMP_GE_I64,
        &&OP_CMP_EQ_F64, &&OP_CMP_NE_F64, &&OP_CMP_LT_F64, &&OP_CMP_LE_F64, &&OP_CMP_GT_F64, &&OP_CMP_GE_F64,
        &&OP_NOT_BOOL,
        &&OP_JMP, &&OP_JMP_IF_FALSE, &&OP_JMP_IF_TRUE,
        &&OP_CALL, &&OP_RET,
        &&OP_PRINT_I64, &&OP_PRINT_F64, &&OP_PRINT_BOOL, &&OP_PRINT_STR,
        &&OP_TRAP_REQUIRE, &&OP_TRAP_ENSURE,
        &&OP_LOAD_GLOBAL, &&OP_SET_GLOBAL, &&OP_HOST_CALL, &&OP_IS_INSTANCE, &&OP_CALL_VIRTUAL, &&OP_CLONE_OBJ,
        &&OP_ARENA_ENTER, &&OP_ARENA_EXIT, &&OP_NEW_OBJ_ARENA, &&OP_PROMOTE_ARENA_OBJ, &&OP_GC_COLLECT,
        &&OP_THROW, &&OP_RETHROW, &&OP_TRAP_EXCEPTIONAL,
        &&OP_GET_BITS, &&OP_SET_BITS,
        &&OP_PHASE_GET, &&OP_PHASE_SET, &&OP_PHASE_CAS
    };

#define DISPATCH() do { \
        inst = *ip++; \
        ++opCount; \
        if constexpr (DebugTrace) { \
            const size_t curIp = static_cast<size_t>((ip - 1) - code); \
            (*config.traceOut) << "  [VM] " << frame->fn->name << "@" << std::setw(4) << std::setfill('0') << curIp \
                               << std::setfill(' ') << "  " << std::left << std::setw(14) << opName(decodeOp(inst)) \
                               << std::right << " A=" << static_cast<int>(decodeA(inst)) \
                               << " B=" << static_cast<int>(decodeB(inst)) \
                               << " C=" << static_cast<int>(decodeC(inst)) << "\n"; \
        } \
        goto *kDispatch[static_cast<size_t>(decodeOp(inst))]; \
    } while (0)
#define CASE_OP(name) OP_##name:

    DISPATCH();
#else
#define DISPATCH() continue
#define CASE_OP(name) case OpCode::name:
    while (true) {
        inst = *ip++;
        ++opCount;
        switch (decodeOp(inst)) {
#endif

    CASE_OP(NOP)
        DISPATCH();

    CASE_OP(LOAD_I16)
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(decodeSBx(inst)));
        DISPATCH();

    CASE_OP(LOAD_K_I64)
        regs[decodeA(inst)] = fromI64(module.constants.ints[decodeBx(inst)]);
        DISPATCH();

    CASE_OP(LOAD_K_F64)
        regs[decodeA(inst)] = fromF64(module.constants.floats[decodeBx(inst)]);
        DISPATCH();

    CASE_OP(LOAD_K_STR) {
        const std::string& s = module.constants.strings[decodeBx(inst)];
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeStatic(s.data(), s.size()));
        DISPATCH();
    }

    CASE_OP(LOAD_BOOL)
        regs[decodeA(inst)] = decodeB(inst);
        DISPATCH();

    CASE_OP(LOAD_NULL)
        regs[decodeA(inst)] = 0;
        DISPATCH();

    CASE_OP(MOV)
        regs[decodeA(inst)] = regs[decodeB(inst)];
        DISPATCH();

    CASE_OP(MOV_N)
        std::memmove(regs + decodeA(inst), regs + decodeB(inst),
                     static_cast<size_t>(decodeC(inst)) * sizeof(uint64_t));
        DISPATCH();

    CASE_OP(STR_CLONE) {
        const StringFrame src = StringFrame::loadFromSlots(regs + decodeB(inst));
        StringFrame::storeToSlots(regs + decodeA(inst), src.clone());
        DISPATCH();
    }

    CASE_OP(STR_FREE) {
        StringFrame s = StringFrame::loadFromSlots(regs + decodeA(inst));
        s.destroy();
        StringFrame::storeToSlots(regs + decodeA(inst), s);
        DISPATCH();
    }

    CASE_OP(STR_CONCAT) {
        const StringFrame lhs = StringFrame::loadFromSlots(regs + decodeB(inst));
        const StringFrame rhs = StringFrame::loadFromSlots(regs + decodeC(inst));
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::concat(lhs, rhs));
        DISPATCH();
    }

    CASE_OP(STR_LEN) {
        const StringFrame s = StringFrame::loadFromSlots(regs + decodeB(inst));
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(s.view().size()));
        DISPATCH();
    }

    CASE_OP(STR_EQ) {
        const StringFrame lhs = StringFrame::loadFromSlots(regs + decodeB(inst));
        const StringFrame rhs = StringFrame::loadFromSlots(regs + decodeC(inst));
        regs[decodeA(inst)] = (lhs.view() == rhs.view()) ? 1u : 0u;
        DISPATCH();
    }

    CASE_OP(TO_STR_I64) {
        char buf[32];
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), asI64(regs[decodeB(inst)]));
        const std::string_view sv = (ec == std::errc{}) ? std::string_view(buf, static_cast<size_t>(ptr - buf)) : "0";
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeFromView(sv));
    }DISPATCH();

    CASE_OP(TO_STR_F64) {
        char buf[48];
        const std::string_view sv = formatDoubleBuf(asF64(regs[decodeB(inst)]), buf, sizeof(buf));
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeFromView(sv));
    }DISPATCH();

    CASE_OP(TO_STR_BOOL) {
        const std::string_view s = (regs[decodeB(inst)] != 0) ? "true" : "false";
        StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeStatic(s.data(), s.size()));
        DISPATCH();
    }

    CASE_OP(NEW_OBJ_SAFE) {
        const uint16_t clsIdx = decodeBx(inst);
        if (clsIdx >= module.classes.size()) return fail("InvalidClassIndexError");
        heap_.gcStep(module, rootScanner);
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Safe, &module);
        if (!obj) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(obj);
        DISPATCH();
    }

    CASE_OP(NEW_OBJ_OWNED) {
        const uint16_t clsIdx = decodeBx(inst);
        if (clsIdx >= module.classes.size()) return fail("InvalidClassIndexError");
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Owned, &module);
        if (!obj) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(obj);
        DISPATCH();
    }

    CASE_OP(NEW_OBJ_ARENA) {
        const uint16_t clsIdx = decodeBx(inst);
        if (clsIdx >= module.classes.size()) return fail("InvalidClassIndexError");
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Arena, &module);
        if (!obj) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(obj);
        DISPATCH();
    }

    CASE_OP(FREE_OBJ) {
        const uint8_t r = decodeA(inst);
        ObjectHeader* obj = asObjPtr(regs[r]);
        if (obj) {
            (void)heap_.freeOwned(obj, module);
            regs[r] = 0;
        }
        DISPATCH();
    }

    CASE_OP(GET_FIELD) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on field read");
        regs[decodeA(inst)] = heap_.objectSlots(obj)[decodeC(inst)];
        DISPATCH();
    }

    CASE_OP(SET_FIELD) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on field write");
        uint64_t* slot = &heap_.objectSlots(obj)[decodeC(inst)];
        const uint64_t newVal = regs[decodeB(inst)];
        if (heap_.isMarking()) [[unlikely]] {
            if (obj->color == static_cast<uint8_t>(HeapColor::Safe) && obj->classIdx < module.classes.size()) {
                const uint8_t fOff = decodeC(inst);
                const auto& meta = module.classes[obj->classIdx];
                const bool isRef = (fOff < 64u)
                    ? ((meta.refFieldMask & (uint64_t(1) << fOff)) != 0)
                    : (std::find(meta.refFieldOffsets.begin(), meta.refFieldOffsets.end(), fOff) != meta.refFieldOffsets.end());
                if (isRef) heap_.writeBarrier(obj, asObjPtr(newVal), asObjPtr(*slot));
            }
        }
        *slot = newVal;
        DISPATCH();
    }

    CASE_OP(GET_FIELD_STR) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on string field read");
        const StringFrame src = StringFrame::loadFromSlots(heap_.objectSlots(obj) + decodeC(inst));
        StringFrame::storeToSlots(regs + decodeA(inst), src.clone());
        DISPATCH();
    }

    CASE_OP(SET_FIELD_STR) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on string field write");
        uint64_t* dstSlots = heap_.objectSlots(obj) + decodeC(inst);
        const StringFrame newVal = StringFrame::loadFromSlots(regs + decodeB(inst));
        const StringFrame cloned = newVal.clone();
        StringFrame oldVal = StringFrame::loadFromSlots(dstSlots);
        oldVal.destroy();
        StringFrame::storeToSlots(dstSlots, cloned);
        DISPATCH();
    }

    CASE_OP(NEW_ARR) {
        const int64_t len = asI64(regs[decodeB(inst)]);
        if (len < 0) return fail("NegativeArraySizeException");
        const uint8_t c = decodeC(inst);
        const uint64_t elemSlots = static_cast<uint64_t>(c & kArrSlotsMask);
        const bool isStr = (c & kArrFlagString) != 0;
        const bool isRef = (c & kArrFlagRef) != 0;
        const HeapColor color = ((c & kArrFlagArena) != 0) ? HeapColor::Arena
                              : (((c & kArrFlagOwned) != 0) ? HeapColor::Owned : HeapColor::Safe);
        if (color == HeapColor::Safe) heap_.gcStep(module, rootScanner);

        ArrayHeader* arr = heap_.allocArray(static_cast<uint64_t>(len), elemSlots, isStr, color, isRef);
        if (!arr) return fail("OutOfMemoryError");
        regs[decodeA(inst)] = fromObjPtr(&arr->header);
        DISPATCH();
    }

    CASE_OP(ARR_LEN) {
        auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(regs[decodeB(inst)]));
        if (!arr) return fail("NullPointerException on array .len");
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(arr->length));
        DISPATCH();
    }

    CASE_OP(ARR_GET) {
        auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(regs[decodeB(inst)]));
        if (!arr) return fail("NullPointerException on array read");
        const int64_t idx = asI64(regs[decodeC(inst)]);
        if (idx < 0 || static_cast<uint64_t>(idx) >= arr->length) {
            return fail("IndexOutOfBoundsException: index " + std::to_string(idx) +
                        " out of bounds for length " + std::to_string(arr->length));
        }
        uint64_t* elemPtr = heap_.arrayData(arr) + static_cast<uint64_t>(idx) * arr->elemSlots;
        if ((arr->header.flags & kHdrFlagStringElem) != 0) {
            const StringFrame src = StringFrame::loadFromSlots(elemPtr);
            StringFrame::storeToSlots(regs + decodeA(inst), src.clone());
        } else if (arr->elemSlots == 1) {
            regs[decodeA(inst)] = *elemPtr;
        } else {
            std::memcpy(regs + decodeA(inst), elemPtr, static_cast<size_t>(arr->elemSlots) * sizeof(uint64_t));
        }
        DISPATCH();
    }

    CASE_OP(ARR_SET) {
        auto* arr = reinterpret_cast<ArrayHeader*>(asObjPtr(regs[decodeA(inst)]));
        if (!arr) return fail("NullPointerException on array write");
        const int64_t idx = asI64(regs[decodeB(inst)]);
        if (idx < 0 || static_cast<uint64_t>(idx) >= arr->length) {
            return fail("IndexOutOfBoundsException: index " + std::to_string(idx) +
                        " out of bounds for length " + std::to_string(arr->length));
        }
        uint64_t* elemPtr = heap_.arrayData(arr) + static_cast<uint64_t>(idx) * arr->elemSlots;
        if ((arr->header.flags & kHdrFlagStringElem) != 0) {
            const StringFrame newVal = StringFrame::loadFromSlots(regs + decodeC(inst));
            const StringFrame cloned = newVal.clone();
            StringFrame oldVal = StringFrame::loadFromSlots(elemPtr);
            oldVal.destroy();
            StringFrame::storeToSlots(elemPtr, cloned);
        } else if (arr->elemSlots == 1) {
            if ((arr->header.flags & kHdrFlagRefElem) != 0 &&
                arr->header.color == static_cast<uint8_t>(HeapColor::Safe)) {
                heap_.writeBarrier(&arr->header, asObjPtr(regs[decodeC(inst)]), asObjPtr(*elemPtr));
            }
            *elemPtr = regs[decodeC(inst)];
        } else {
            std::memcpy(elemPtr, regs + decodeC(inst), static_cast<size_t>(arr->elemSlots) * sizeof(uint64_t));
        }
        DISPATCH();
    }

    CASE_OP(ADD_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] + regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(SUB_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] - regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(MUL_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] * regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(DIV_I64) {
        const int64_t lhs = asI64(regs[decodeB(inst)]);
        const int64_t rhs = asI64(regs[decodeC(inst)]);
        if (rhs == 0) return fail("Integer division by zero");
        if (lhs == std::numeric_limits<int64_t>::min() && rhs == -1) {
            return fail("Integer overflow in division");
        }
        regs[decodeA(inst)] = fromI64(lhs / rhs);
        DISPATCH();
    }

    CASE_OP(MOD_I64) {
        const int64_t lhs = asI64(regs[decodeB(inst)]);
        const int64_t rhs = asI64(regs[decodeC(inst)]);
        if (rhs == 0) return fail("Integer modulo by zero");
        if (lhs == std::numeric_limits<int64_t>::min() && rhs == -1) {
            return fail("Integer overflow in modulo");
        }
        regs[decodeA(inst)] = fromI64(lhs % rhs);
        DISPATCH();
    }

    CASE_OP(POW_I64) {
        const int64_t exp = asI64(regs[decodeC(inst)]);
        if (exp < 0) return fail("Negative exponent in integer power");
        regs[decodeA(inst)] = fromI64(ipow(asI64(regs[decodeB(inst)]), exp));
        DISPATCH();
    }

    CASE_OP(NEG_I64)
        regs[decodeA(inst)] = static_cast<uint64_t>(0) - regs[decodeB(inst)];
        DISPATCH();

    CASE_OP(ADD_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) + asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(SUB_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) - asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(MUL_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) * asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(DIV_F64)
        regs[decodeA(inst)] = fromF64(asF64(regs[decodeB(inst)]) / asF64(regs[decodeC(inst)]));
        DISPATCH();

    CASE_OP(MOD_F64)
        regs[decodeA(inst)] = fromF64(std::fmod(asF64(regs[decodeB(inst)]), asF64(regs[decodeC(inst)])));
        DISPATCH();

    CASE_OP(POW_F64)
        regs[decodeA(inst)] = fromF64(std::pow(asF64(regs[decodeB(inst)]), asF64(regs[decodeC(inst)])));
        DISPATCH();

    CASE_OP(NEG_F64)
        regs[decodeA(inst)] = fromF64(-asF64(regs[decodeB(inst)]));
        DISPATCH();

    CASE_OP(BAND_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] & regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(BOR_I64)
        regs[decodeA(inst)] = regs[decodeB(inst)] | regs[decodeC(inst)];
        DISPATCH();

    CASE_OP(SHL_I64) {
        const uint64_t sh = regs[decodeC(inst)] & 63u;
        regs[decodeA(inst)] = regs[decodeB(inst)] << sh;
        DISPATCH();
    }

    CASE_OP(SHR_I64) {
        const uint64_t sh = regs[decodeC(inst)] & 63u;
        regs[decodeA(inst)] = fromI64(asI64(regs[decodeB(inst)]) >> sh);
        DISPATCH();
    }

    CASE_OP(I64_TO_F64)
        regs[decodeA(inst)] = fromF64(static_cast<double>(asI64(regs[decodeB(inst)])));
        DISPATCH();

    CASE_OP(F64_TO_I64)
        regs[decodeA(inst)] = fromI64(static_cast<int64_t>(asF64(regs[decodeB(inst)])));
        DISPATCH();

    CASE_OP(CMP_EQ_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) == asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_NE_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) != asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LT_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) < asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LE_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) <= asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GT_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) > asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GE_I64)
        regs[decodeA(inst)] = (asI64(regs[decodeB(inst)]) >= asI64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_EQ_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) == asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_NE_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) != asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LT_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) < asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_LE_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) <= asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GT_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) > asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(CMP_GE_F64)
        regs[decodeA(inst)] = (asF64(regs[decodeB(inst)]) >= asF64(regs[decodeC(inst)])) ? 1u : 0u;
        DISPATCH();

    CASE_OP(NOT_BOOL)
        regs[decodeA(inst)] = (regs[decodeB(inst)] == 0) ? 1u : 0u;
        DISPATCH();

    CASE_OP(JMP)
        ip += decodeSBx(inst);
        DISPATCH();

    CASE_OP(JMP_IF_FALSE)
        if (regs[decodeA(inst)] == 0) {
            ip += decodeSBx(inst);
        }
        DISPATCH();

    CASE_OP(JMP_IF_TRUE)
        if (regs[decodeA(inst)] != 0) {
            ip += decodeSBx(inst);
        }
        DISPATCH();

    CASE_OP(CALL) {
        if (frameCount_ >= kMaxCallDepth) return fail("StackOverflowError");
        const FunctionChunk* callee = &module.functions[decodeBx(inst)];
        const uint32_t newBase = frame->base + decodeA(inst);
        if (newBase + callee->maxRegs >= stack_.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(stack_.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        frames_[frameCount_++] = CallFrame{.fn = callee, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth()};
        frame = &frames_[frameCount_ - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = stack_.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(RET) {
        const uint8_t retBase = decodeA(inst);
        const uint8_t retSlots = decodeB(inst);

        if (frameCount_ == 1) {
            if (runningInit) {
                runningInit = false;
                std::fill_n(stack_.begin(), entry->maxRegs + 4, 0u);
                if (config.initRegs) config.initRegs(heap_, module, stack_.data());
                frames_[0] = CallFrame{.fn = entry, .base = 0, .ip = 0};
                frame = &frames_[0];
                code = frame->fn->code.data();
                ip = code;
                regs = stack_.data();
                DISPATCH();
            }
            result.returnSlots.assign(regs + retBase, regs + retBase + retSlots);
            return finish(true);
        }

        if (retSlots > 0 && retBase != 0) {
            std::memmove(regs, regs + retBase, static_cast<size_t>(retSlots) * sizeof(uint64_t));
        }
        --frameCount_;
        frame = &frames_[frameCount_ - 1];
        code = frame->fn->code.data();
        ip = code + frame->ip;
        regs = stack_.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(PRINT_I64) {
        char buf[32];
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), asI64(regs[decodeA(inst)]));
        result.output.emplace_back(ec == std::errc{} ? std::string_view(buf, static_cast<size_t>(ptr - buf)) : "0");
        DISPATCH();
    }

    CASE_OP(PRINT_F64) {
        char buf[48];
        result.output.emplace_back(formatDoubleBuf(asF64(regs[decodeA(inst)]), buf, sizeof(buf)));
        DISPATCH();
    }

    CASE_OP(PRINT_BOOL)
        result.output.push_back((regs[decodeA(inst)] != 0) ? "true" : "false");
        DISPATCH();

    CASE_OP(PRINT_STR) {
        const StringFrame s = StringFrame::loadFromSlots(regs + decodeA(inst));
        result.output.emplace_back(s.view());
        DISPATCH();
    }

    CASE_OP(TRAP_REQUIRE)
        if (regs[decodeA(inst)] == 0) return fail("RequireMaskThrownException");
        DISPATCH();

    CASE_OP(TRAP_ENSURE)
        if (regs[decodeA(inst)] == 0) return fail("EnsureMaskThrownException");
        DISPATCH();

    CASE_OP(LOAD_GLOBAL)
        regs[decodeA(inst)] = globals_[decodeBx(inst)];
        DISPATCH();

    CASE_OP(SET_GLOBAL)
        globals_[decodeBx(inst)] = regs[decodeA(inst)];
        DISPATCH();

    CASE_OP(HOST_CALL) {
        const uint16_t hostId = decodeBx(inst);
        if (hostId == static_cast<uint16_t>(ir::HostFuncId::StringCapitalize)) {
            StringFrame oldSf = StringFrame::loadFromSlots(regs + decodeA(inst));
            std::string cap(oldSf.view());
            if (!cap.empty()) {
                cap[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(cap[0])));
            }
            oldSf.destroy();
            StringFrame::storeToSlots(regs + decodeA(inst), StringFrame::makeFromView(cap));
        } else if (hostHandler_) {
            std::string hostErr;
            if (!hostHandler_(hostId, regs + decodeA(inst), heap_, hostErr)) {
                return fail(hostErr.empty() ? "Host call failed" : std::move(hostErr));
            }
        } else {
            std::string hostErr;
            if (!handleRuntimeHostCall(module, hostId, regs + decodeA(inst), hostErr)) {
                return fail(hostErr.empty() ? "Runtime host call failed" : std::move(hostErr));
            }
        }
    }
    DISPATCH();

    CASE_OP(IS_INSTANCE) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        const uint16_t targetCls = decodeC(inst);
        bool match = false;
        if (obj && obj->kind == static_cast<uint8_t>(HeapKind::Object) && obj->classIdx < module.classes.size()) {
            if (obj->classIdx == targetCls) {
                match = true;
            } else {
                const auto& bases = module.classes[obj->classIdx].baseClassIndices;
                match = std::find(bases.begin(), bases.end(), targetCls) != bases.end();
            }
        }
        regs[decodeA(inst)] = match ? 1u : 0u;
    }
    DISPATCH();

    CASE_OP(CALL_VIRTUAL) {
        if (frameCount_ >= kMaxCallDepth) return fail("StackOverflowError");
        const uint8_t callBaseOff = decodeA(inst);
        const uint16_t vslot = decodeBx(inst);
        ObjectHeader* obj = asObjPtr(regs[callBaseOff]);
        if (!obj) return fail("NullPointerException on virtual call");
        if (obj->classIdx >= module.classes.size()) return fail("InvalidClassIndexError on virtual call");
        const auto& vt = module.classes[obj->classIdx].vtable;
        if (vslot >= vt.size() || vt[vslot] == 0xFFFFu || vt[vslot] >= module.functions.size()) {
            return fail("AbstractMethodError: vtable slot " + std::to_string(vslot) + " not implemented in " + module.classes[obj->classIdx].name);
        }
        const FunctionChunk* callee = &module.functions[vt[vslot]];
        const uint32_t newBase = frame->base + callBaseOff;
        if (newBase + callee->maxRegs >= stack_.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(stack_.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        frames_[frameCount_++] = CallFrame{.fn = callee, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth()};
        frame = &frames_[frameCount_ - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = stack_.data() + frame->base;
    }
    DISPATCH();

    CASE_OP(CLONE_OBJ) {
        ObjectHeader* src = asObjPtr(regs[decodeB(inst)]);
        if (!src) {
            regs[decodeA(inst)] = 0;
        } else if (src->kind == static_cast<uint8_t>(HeapKind::Object) && src->classIdx < module.classes.size()) {
            const auto& meta = module.classes[src->classIdx];
            const HeapColor col = (decodeC(inst) != 0) ? HeapColor::Owned : HeapColor::Safe;
            if (col == HeapColor::Safe) heap_.gcStep(module, rootScanner);
            ObjectHeader* dstObj = heap_.allocObject(static_cast<uint16_t>(src->classIdx), meta.totalSlots, col, &module);
            if (!dstObj) return fail("OutOfMemoryError");
            dstObj->phaseState = src->phaseState;
            uint64_t* srcSlots = heap_.objectSlots(src);
            uint64_t* dstSlots = heap_.objectSlots(dstObj);
            std::memcpy(dstSlots, srcSlots, static_cast<size_t>(meta.totalSlots) * sizeof(uint64_t));
            for (const uint16_t off : meta.stringFieldOffsets) {
                const StringFrame sf = StringFrame::loadFromSlots(srcSlots + off);
                StringFrame::storeToSlots(dstSlots + off, sf.clone());
            }
            for (const auto& uf : meta.unionFieldSlots) {
                if (uf.hasString && static_cast<uint32_t>(srcSlots[uf.tagOffset]) == kStringTypeId) {
                    const StringFrame sf = StringFrame::loadFromSlots(srcSlots + uf.tagOffset + 1);
                    StringFrame::storeToSlots(dstSlots + uf.tagOffset + 1, sf.clone());
                }
            }
            if (col == HeapColor::Safe) heap_.shadeChildrenOnCopy(dstObj, module);
            regs[decodeA(inst)] = fromObjPtr(dstObj);
        } else if (src->kind == static_cast<uint8_t>(HeapKind::Array)) {
            auto* srcArr = reinterpret_cast<ArrayHeader*>(src);
            const HeapColor col = (decodeC(inst) != 0) ? HeapColor::Owned : HeapColor::Safe;
            if (col == HeapColor::Safe) heap_.gcStep(module, rootScanner);
            const bool isStr = (src->flags & kHdrFlagStringElem) != 0;
            const bool isRef = (src->flags & kHdrFlagRefElem) != 0;
            ArrayHeader* dstArr = heap_.allocArray(srcArr->length, srcArr->elemSlots, isStr, col, isRef);
            if (!dstArr) return fail("OutOfMemoryError");
            uint64_t* srcData = heap_.arrayData(srcArr);
            uint64_t* dstData = heap_.arrayData(dstArr);
            if (isStr) {
                for (uint64_t i = 0; i < srcArr->length; ++i) {
                    const StringFrame sf = StringFrame::loadFromSlots(srcData + i * srcArr->elemSlots);
                    StringFrame::storeToSlots(dstData + i * srcArr->elemSlots, sf.clone());
                }
            } else {
                std::memcpy(dstData, srcData, static_cast<size_t>(srcArr->length * srcArr->elemSlots) * sizeof(uint64_t));
            }
            if (col == HeapColor::Safe) heap_.shadeChildrenOnCopy(&dstArr->header, module);
            regs[decodeA(inst)] = fromObjPtr(&dstArr->header);
        } else {
            regs[decodeA(inst)] = regs[decodeB(inst)];
        }
    }
    DISPATCH();

    CASE_OP(ARENA_ENTER) {
        const int64_t bytes = asI64(regs[decodeA(inst)]);
        heap_.enterArena(bytes > 0 ? static_cast<size_t>(bytes) : 64u);
        DISPATCH();
    }

    CASE_OP(ARENA_EXIT) {
        heap_.exitArena(module);
        DISPATCH();
    }

    CASE_OP(PROMOTE_ARENA_OBJ) {
        ObjectHeader* src = asObjPtr(regs[decodeB(inst)]);
        if (!src) {
            regs[decodeA(inst)] = 0;
        } else if (src->color == static_cast<uint8_t>(HeapColor::Arena)) {
            const HeapColor col = (decodeC(inst) != 0) ? HeapColor::Owned : HeapColor::Safe;
            ObjectHeader* promoted = heap_.promoteArenaObject(src, col, module);
            if (!promoted) return fail("OutOfMemoryError");
            regs[decodeA(inst)] = fromObjPtr(promoted);
        } else {
            regs[decodeA(inst)] = regs[decodeB(inst)];
        }
        DISPATCH();
    }

    CASE_OP(GC_COLLECT) {
        heap_.collectFull(module, rootScanner);
        DISPATCH();
    }

    CASE_OP(THROW) {
        syncIp();
        const uint8_t exReg = decodeA(inst);
        ObjectHeader* exObj = asObjPtr(regs[exReg]);
        regs[exReg] = 0; // transfer ownership to exception dispatch so thrower's unwind won't free it
        std::vector<std::string> savedTrace;
        savedTrace.reserve(frameCount_);
        for (size_t fi = frameCount_; fi > 0; --fi) {
            const CallFrame& f = frames_[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        const std::string throwFnName = frame->fn->name;
        const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
        const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
        if (!dispatchException(exObj)) {
            std::string exName = "UnhandledException";
            if (exObj && exObj->classIdx < module.classes.size()) {
                exName = module.classes[exObj->classIdx].name;
            }
            return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine);
        }
    }
    DISPATCH();

    CASE_OP(RETHROW) {
        syncIp();
        std::vector<std::string> savedTrace;
        savedTrace.reserve(frameCount_);
        for (size_t fi = frameCount_; fi > 0; --fi) {
            const CallFrame& f = frames_[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        const std::string throwFnName = frame->fn->name;
        const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
        const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
        if (!dispatchException(activeException)) {
            std::string exName = "UnhandledException";
            if (activeException && activeException->classIdx < module.classes.size()) {
                exName = module.classes[activeException->classIdx].name;
            }
            return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine);
        }
    }
    DISPATCH();

    CASE_OP(TRAP_EXCEPTIONAL) {
        ObjectHeader* exObj = asObjPtr(regs[decodeA(inst)]);
        if (exObj) {
            syncIp();
            std::vector<std::string> savedTrace;
            savedTrace.reserve(frameCount_);
            for (size_t fi = frameCount_; fi > 0; --fi) {
                const CallFrame& f = frames_[fi - 1];
                const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
                const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
                savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
            }
            const std::string throwFnName = frame->fn->name;
            const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
            const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
            if (!dispatchException(exObj)) {
                std::string exName = "ObjectIsExceptionOccuredException";
                if (exObj->classIdx < module.classes.size()) {
                    exName = module.classes[exObj->classIdx].name;
                }
                return failUnhandled("Unhandled exception from Exceptional<T>: " + exName, std::move(savedTrace), throwFnName, throwLine);
            }
        }
    }
    DISPATCH();

    CASE_OP(GET_BITS) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on packed bitfield read");
        const uint8_t bfIdx = decodeC(inst);
        if (obj->classIdx >= module.classes.size() || bfIdx >= module.classes[obj->classIdx].bitFields.size()) {
            return fail("InvalidBitFieldDescriptor");
        }
        regs[decodeA(inst)] = readPackedBits(heap_.objectSlots(obj), module.classes[obj->classIdx].bitFields[bfIdx]);
        DISPATCH();
    }

    CASE_OP(SET_BITS) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on packed bitfield write");
        const uint8_t bfIdx = decodeC(inst);
        if (obj->classIdx >= module.classes.size() || bfIdx >= module.classes[obj->classIdx].bitFields.size()) {
            return fail("InvalidBitFieldDescriptor");
        }
        writePackedBits(heap_.objectSlots(obj), module.classes[obj->classIdx].bitFields[bfIdx], regs[decodeB(inst)]);
        DISPATCH();
    }

    CASE_OP(PHASE_GET) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on phase read");
        std::atomic_ref<uint16_t> ph(obj->phaseState);
        regs[decodeA(inst)] = static_cast<uint64_t>(ph.load(std::memory_order_acquire));
        DISPATCH();
    }

    CASE_OP(PHASE_SET) {
        ObjectHeader* obj = asObjPtr(regs[decodeA(inst)]);
        if (!obj) return fail("NullPointerException on phase write");
        std::atomic_ref<uint16_t> ph(obj->phaseState);
        ph.store(static_cast<uint16_t>(decodeB(inst)), std::memory_order_release);
        DISPATCH();
    }

    CASE_OP(PHASE_CAS) {
        ObjectHeader* obj = asObjPtr(regs[decodeB(inst)]);
        if (!obj) return fail("NullPointerException on shared phase CAS");
        const uint8_t specIdx = decodeC(inst);
        if (specIdx >= module.phaseSpecs.size()) return fail("InvalidPhaseCasSpec");
        const auto& spec = module.phaseSpecs[specIdx];
        std::atomic_ref<uint16_t> ph(obj->phaseState);
        uint16_t cur = ph.load(std::memory_order_acquire);
        bool ok = false;
        while (cur < 32u && ((spec.expectedMask & (1u << cur)) != 0)) {
            if (ph.compare_exchange_weak(cur, spec.targetPhase, std::memory_order_acq_rel)) {
                ok = true;
                break;
            }
        }
        regs[decodeA(inst)] = ok ? 1u : 0u;
        DISPATCH();
    }

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#else
        default:
            return fail("Invalid opcode");
        }
    }
#endif

#undef DISPATCH
#undef CASE_OP
}

bool VirtualMachine::handleRuntimeHostCall(const ir::BytecodeModule& module,
                                           uint16_t hostId,
                                           uint64_t* baseRegs,
                                           std::string& outError) {
    using ir::HostFuncId;

    constexpr uint64_t kTagMask = 0xFFFF000000000000ULL;
    constexpr uint64_t kIdxMask = 0x0000FFFFFFFFFFFFULL;
    constexpr uint64_t kTagField  = 1ULL << 48;
    constexpr uint64_t kTagMethod = 2ULL << 48;
    constexpr uint64_t kTagParam  = 3ULL << 48;

    const uint64_t selfH = baseRegs[0];
    const uint64_t* argRegs = baseRegs + 1;

    auto getType = [&](uint64_t h) -> const ir::ReflectTypeEntry* {
        if (h == 0 || (h & kTagMask) != 0) return nullptr;
        const size_t idx = static_cast<size_t>((h & kIdxMask) - 1);
        if (idx < module.reflectTypes.size()) return &module.reflectTypes[idx];
        const size_t dIdx = idx - module.reflectTypes.size();
        if (dIdx < dynReflectTypes_.size()) return &dynReflectTypes_[dIdx];
        return nullptr;
    };
    auto getField = [&](uint64_t h) -> const ir::ReflectFieldEntry* {
        if ((h & kTagMask) != kTagField) return nullptr;
        const size_t idx = static_cast<size_t>((h & kIdxMask) - 1);
        return (idx < module.reflectFields.size()) ? &module.reflectFields[idx] : nullptr;
    };
    auto getMethod = [&](uint64_t h) -> const ir::ReflectMethodEntry* {
        if ((h & kTagMask) != kTagMethod) return nullptr;
        const size_t idx = static_cast<size_t>((h & kIdxMask) - 1);
        return (idx < module.reflectMethods.size()) ? &module.reflectMethods[idx] : nullptr;
    };
    auto getParam = [&](uint64_t h) -> const ir::ReflectParamEntry* {
        if ((h & kTagMask) != kTagParam) return nullptr;
        const size_t idx = static_cast<size_t>((h & kIdxMask) - 1);
        return (idx < module.reflectParams.size()) ? &module.reflectParams[idx] : nullptr;
    };

    auto storeStr = [&](std::string_view sv) {
        StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(sv));
    };
    auto storeBool = [&](bool b) { baseRegs[0] = b ? 1u : 0u; };
    auto storeInt = [&](int64_t v) { baseRegs[0] = static_cast<uint64_t>(v); };
    auto storeU64Arr = [&](const std::vector<uint64_t>& vals, bool isRef = false) -> bool {
        ArrayHeader* arr = heap_.allocArray(vals.size(), 1, false, HeapColor::Safe, isRef);
        if (!arr) {
            outError = "OutOfMemoryError in reflection array";
            return false;
        }
        uint64_t* data = heap_.arrayData(arr);
        for (size_t i = 0; i < vals.size(); ++i) data[i] = vals[i];
        baseRegs[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&arr->header));
        return true;
    };
    auto enumVal = [&](uint16_t base, uint8_t ord) -> uint64_t {
        if (base == 0xFFFFu) return 0u;
        const size_t idx = static_cast<size_t>(base) + ord;
        return (idx < globals_.size()) ? globals_[idx] : 0u;
    };

    auto toKebab = [](std::string_view pascal) -> std::string {
        std::string out;
        for (size_t i = 0; i < pascal.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(pascal[i]);
            if (std::isupper(c)) {
                if (i > 0) out.push_back('-');
                out.push_back(static_cast<char>(std::tolower(c)));
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        return out;
    };

    auto getMarksVec = [&]() -> const std::vector<ir::ReflectMarkEntry>* {
        if (const auto* rt = getType(selfH)) return &rt->marks;
        if (const auto* rf = getField(selfH)) return &rf->marks;
        if (const auto* rm = getMethod(selfH)) return &rm->marks;
        if (const auto* rp = getParam(selfH)) return &rp->marks;
        return nullptr;
    };

    auto materializeMark = [&](const ir::ReflectMarkEntry& rme) -> uint64_t {
        if (rme.markClassIdx == 0xFFFFu || rme.markClassIdx >= module.classes.size()) return 0u;
        ObjectHeader* obj = heap_.allocObject(rme.markClassIdx, module.classes[rme.markClassIdx].totalSlots, HeapColor::Safe);
        if (!obj) return 0u;
        uint64_t* slots = heap_.objectSlots(obj);
        for (const auto& fv : rme.fields) {
            if (fv.kind == 2) {
                StringFrame::storeToSlots(slots + fv.slotOffset, StringFrame::makeFromView(fv.strVal));
            } else {
                slots[fv.slotOffset] = fv.rawVal;
            }
        }
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj));
    };

    auto internDynType = [&](ir::ReflectTypeEntry entry) -> uint64_t {
        auto matches = [&](const ir::ReflectTypeEntry& a, const ir::ReflectTypeEntry& b) -> bool {
            return a.kind == b.kind &&
                   a.innerTypeIdx == b.innerTypeIdx &&
                   a.elementTypeIndices == b.elementTypeIndices &&
                   a.bitWidth == b.bitWidth &&
                   a.isSigned == b.isSigned &&
                   a.phaseNames == b.phaseNames;
        };
        for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
            if (matches(module.reflectTypes[i], entry)) return static_cast<uint64_t>(i + 1);
        }
        for (size_t i = 0; i < dynReflectTypes_.size(); ++i) {
            if (matches(dynReflectTypes_[i], entry)) {
                return static_cast<uint64_t>(module.reflectTypes.size() + i + 1);
            }
        }
        dynReflectTypes_.push_back(std::move(entry));
        return static_cast<uint64_t>(module.reflectTypes.size() + dynReflectTypes_.size());
    };

    const auto* rt = getType(selfH);
    const auto* rf = getField(selfH);
    const auto* rm = getMethod(selfH);
    const auto* rp = getParam(selfH);

    switch (static_cast<HostFuncId>(hostId)) {
        // ReflectTarget common
        case HostFuncId::TargetGetName:
            if (rt) storeStr(rt->name);
            else if (rf) storeStr(rf->name);
            else if (rm) storeStr(rm->name);
            else if (rp) storeStr(rp->name);
            else storeStr("");
            return true;
        case HostFuncId::TargetMarkCount: {
            const auto* ms = getMarksVec();
            storeInt(ms ? static_cast<int64_t>(ms->size()) : 0);
            return true;
        }
        case HostFuncId::TargetHasMark: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            const std::string key = toKebab(sf.view());
            const auto* ms = getMarksVec();
            bool found = false;
            if (ms) {
                for (const auto& m : *ms) {
                    if (m.kebabName == key) { found = true; break; }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::TargetHasMarkClass: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            const auto* ms = getMarksVec();
            bool found = false;
            if (ms) {
                for (const auto& m : *ms) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        found = true;
                        break;
                    }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::TargetGetMarkStr: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            const std::string key = toKebab(sf.view());
            const auto* ms = getMarksVec();
            uint64_t objH = 0u;
            if (ms) {
                for (const auto& m : *ms) {
                    if (m.kebabName == key) { objH = materializeMark(m); break; }
                }
            }
            baseRegs[0] = objH;
            return true;
        }
        case HostFuncId::TargetGetMarkClass: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            const auto* ms = getMarksVec();
            uint64_t objH = 0u;
            if (ms) {
                for (const auto& m : *ms) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        objH = materializeMark(m);
                        break;
                    }
                }
            }
            baseRegs[0] = objH;
            return true;
        }
        case HostFuncId::TargetGetMarks: {
            const auto* ms = getMarksVec();
            std::vector<uint64_t> objs;
            if (ms) {
                for (const auto& m : *ms) {
                    if (const uint64_t oh = materializeMark(m); oh != 0u) objs.push_back(oh);
                }
            }
            return storeU64Arr(objs, true);
        }
        case HostFuncId::TargetGetMarksClass: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            const auto* ms = getMarksVec();
            std::vector<uint64_t> objs;
            if (ms) {
                for (const auto& m : *ms) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        if (const uint64_t oh = materializeMark(m); oh != 0u) objs.push_back(oh);
                    }
                }
            }
            return storeU64Arr(objs, true);
        }

        // TypeMeta / Class
        case HostFuncId::ClassFqn:
            storeStr(rt ? std::string_view(rt->fqn) : std::string_view{});
            return true;
        case HostFuncId::ClassNamespace:
            storeStr(rt ? std::string_view(rt->namespaceName) : std::string_view{});
            return true;
        case HostFuncId::TypeAccess:
            baseRegs[0] = enumVal(module.accessEnumGlobalBase, rt ? rt->access : 0u);
            return true;
        case HostFuncId::ClassGetFields: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) ids.push_back(kTagField | (static_cast<uint64_t>(fi) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassGetMethods: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) ids.push_back(kTagMethod | (static_cast<uint64_t>(mi) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeConstructors: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t ci : rt->constructorIndices) ids.push_back(kTagMethod | (static_cast<uint64_t>(ci) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeParents: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t pi : rt->parentTypeIndices) ids.push_back(pi);
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::TypeContracts: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t ci : rt->contractTypeIndices) ids.push_back(ci);
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassFieldCount:
            storeInt(rt ? static_cast<int64_t>(rt->fieldIndices.size()) : 0);
            return true;
        case HostFuncId::ClassMethodCount:
            storeInt(rt ? static_cast<int64_t>(rt->methodIndices.size()) : 0);
            return true;
        case HostFuncId::ClassHasField: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            bool found = false;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) {
                    if (fi < module.reflectFields.size() && module.reflectFields[fi].name == sf.view()) {
                        found = true; break;
                    }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::ClassHasMethod: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            bool found = false;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == sf.view()) {
                        found = true; break;
                    }
                }
            }
            storeBool(found);
            return true;
        }
        case HostFuncId::TypeGetField: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            uint64_t res = 0u;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) {
                    if (fi < module.reflectFields.size() && module.reflectFields[fi].name == sf.view()) {
                        res = kTagField | (static_cast<uint64_t>(fi) + 1);
                        break;
                    }
                }
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::TypeGetMethod: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            uint64_t res = 0u;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == sf.view()) {
                        res = kTagMethod | (static_cast<uint64_t>(mi) + 1);
                        break;
                    }
                }
            }
            baseRegs[0] = res;
            return true;
        }
        case HostFuncId::TypeGetMethods: {
            const StringFrame sf = StringFrame::loadFromSlots(argRegs);
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi < module.reflectMethods.size() && module.reflectMethods[mi].name == sf.view()) {
                        ids.push_back(kTagMethod | (static_cast<uint64_t>(mi) + 1));
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassIsFrame:     storeBool(rt && rt->isFrame); return true;
        case HostFuncId::ClassIsContract:  storeBool(rt && rt->isContract); return true;
        case HostFuncId::ClassIsEnum:      storeBool(rt && rt->isEnum); return true;
        case HostFuncId::ClassIsSealed:    storeBool(rt && rt->isSealed); return true;
        case HostFuncId::ClassIsAbstract:  storeBool(rt && rt->isAbstract); return true;
        case HostFuncId::ClassIsPacked:    storeBool(rt && rt->isPacked); return true;
        case HostFuncId::ClassIsLock:      storeBool(rt && rt->isLock); return true;
        case HostFuncId::ClassIsNoGc:      storeBool(rt && rt->isNoGc); return true;
        case HostFuncId::TypeIsPrimitive:  storeBool(rt && rt->isPrimitive); return true;
        case HostFuncId::TypeSizeOf:       storeInt(rt ? rt->sizeOfBytes : 0); return true;
        case HostFuncId::ClassAsClass:     baseRegs[0] = selfH; return true;

        // Class combinators & introspection
        case HostFuncId::ClassNullable: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            if (rt->kind == 1) { baseRegs[0] = selfH; return true; }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "?";
            e.fqn = e.name;
            e.kind = 1;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = rt->sizeOfBytes;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassArray: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "[]";
            e.fqn = e.name;
            e.kind = 2;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = 8;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassExceptional: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            if (rt->kind == 3) { baseRegs[0] = selfH; return true; }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "~";
            e.fqn = e.name;
            e.kind = 3;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = rt->sizeOfBytes + 8;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassExact: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            if (rt->kind == 4) { baseRegs[0] = selfH; return true; }
            ir::ReflectTypeEntry e;
            e.name = "lock " + rt->name;
            e.fqn = e.name;
            e.kind = 4;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.sizeOfBytes = rt->sizeOfBytes;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassOr: {
            const uint64_t otherH = argRegs[0];
            const auto* otherRt = getType(otherH);
            if (!rt || !otherRt) { baseRegs[0] = selfH; return true; }
            std::vector<uint32_t> elems;
            auto addElem = [&](uint32_t h) {
                if (std::find(elems.begin(), elems.end(), h) == elems.end()) elems.push_back(h);
            };
            if (rt->kind == 5) { for (uint32_t x : rt->elementTypeIndices) addElem(x); }
            else addElem(static_cast<uint32_t>(selfH));
            if (otherRt->kind == 5) { for (uint32_t x : otherRt->elementTypeIndices) addElem(x); }
            else addElem(static_cast<uint32_t>(otherH));
            std::sort(elems.begin(), elems.end());
            ir::ReflectTypeEntry e;
            for (size_t i = 0; i < elems.size(); ++i) {
                if (i > 0) e.name += " || ";
                if (const auto* er = getType(elems[i])) e.name += er->name;
            }
            e.fqn = e.name;
            e.kind = 5;
            e.elementTypeIndices = std::move(elems);
            e.sizeOfBytes = 16;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassAtPhase: {
            if (!rt) { baseRegs[0] = 0u; return true; }
            ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
            std::vector<std::string> phNames;
            if (arr) {
                const uint64_t* data = heap_.arrayData(arr);
                for (size_t i = 0; i < arr->length; ++i) {
                    const StringFrame sf = StringFrame::loadFromSlots(data + i * ir::kStringSlots);
                    phNames.emplace_back(sf.view());
                }
            }
            ir::ReflectTypeEntry e;
            e.name = rt->name + "@";
            for (size_t i = 0; i < phNames.size(); ++i) {
                if (i > 0) e.name += "||";
                e.name += phNames[i];
            }
            e.fqn = e.name;
            e.kind = 8;
            e.innerTypeIdx = static_cast<uint32_t>(selfH);
            e.phaseNames = std::move(phNames);
            e.sizeOfBytes = rt->sizeOfBytes;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::ClassIsNullable:    storeBool(rt && rt->kind == 1); return true;
        case HostFuncId::ClassIsArray:       storeBool(rt && rt->kind == 2); return true;
        case HostFuncId::ClassIsExceptional: storeBool(rt && rt->kind == 3); return true;
        case HostFuncId::ClassIsExact:       storeBool(rt && rt->kind == 4); return true;
        case HostFuncId::ClassIsUnion:       storeBool(rt && rt->kind == 5); return true;
        case HostFuncId::ClassIsTuple:       storeBool(rt && rt->kind == 6); return true;
        case HostFuncId::ClassIsPhased:      storeBool(rt && rt->kind == 8); return true;
        case HostFuncId::ClassInnerType:
            baseRegs[0] = (rt && rt->innerTypeIdx != 0) ? static_cast<uint64_t>(rt->innerTypeIdx) : 0u;
            return true;
        case HostFuncId::ClassElementTypes: {
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t ei : rt->elementTypeIndices) ids.push_back(ei);
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassEquals:
            storeBool(selfH == argRegs[0]);
            return true;
        case HostFuncId::TypesTuple: {
            ArrayHeader* arr = reinterpret_cast<ArrayHeader*>(static_cast<uintptr_t>(argRegs[0]));
            std::vector<uint32_t> elems;
            std::string nm = "(";
            if (arr) {
                const uint64_t* data = heap_.arrayData(arr);
                for (size_t i = 0; i < arr->length; ++i) {
                    const uint32_t eh = static_cast<uint32_t>(data[i]);
                    elems.push_back(eh);
                    if (i > 0) nm += ", ";
                    if (const auto* er = getType(eh)) nm += er->name;
                }
            }
            nm += ")";
            ir::ReflectTypeEntry e;
            e.name = std::move(nm);
            e.fqn = e.name;
            e.kind = 6;
            e.elementTypeIndices = std::move(elems);
            e.sizeOfBytes = static_cast<int32_t>(e.elementTypeIndices.size()) * 8;
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }
        case HostFuncId::TypesBit:
        case HostFuncId::TypesSbit: {
            const bool isSgn = (static_cast<HostFuncId>(hostId) == HostFuncId::TypesSbit);
            const uint8_t w = static_cast<uint8_t>(argRegs[0]);
            ir::ReflectTypeEntry e;
            e.name = (isSgn ? "sbit[" : "bit[") + std::to_string(w) + "]";
            e.fqn = e.name;
            e.kind = 7;
            e.bitWidth = w;
            e.isSigned = isSgn;
            e.sizeOfBytes = static_cast<int32_t>((w + 7u) / 8u);
            baseRegs[0] = internDynType(std::move(e));
            return true;
        }

        // FieldMeta / RuntimeField
        case HostFuncId::FieldOwnerClassObj:
            baseRegs[0] = rf ? static_cast<uint64_t>(rf->ownerTypeIdx) : 0u;
            return true;
        case HostFuncId::FieldTypeObj:
            baseRegs[0] = rf ? static_cast<uint64_t>(rf->typeIdx) : 0u;
            return true;
        case HostFuncId::FieldTypeName:
            storeStr(rf ? std::string_view(rf->typeName) : std::string_view{});
            return true;
        case HostFuncId::FieldAccess:
            baseRegs[0] = enumVal(module.accessEnumGlobalBase, rf ? rf->access : 0u);
            return true;
        case HostFuncId::FieldMemoryColor:
            baseRegs[0] = enumVal(module.memoryColorEnumGlobalBase, rf ? rf->memoryColor : 1u);
            return true;
        case HostFuncId::FieldIsLock:         storeBool(rf && rf->isLock); return true;
        case HostFuncId::FieldIsEmbody:       storeBool(rf && rf->isEmbody); return true;
        case HostFuncId::FieldIsClassManage:  storeBool(rf && rf->isClassManage); return true;
        case HostFuncId::FieldIsChain:        storeBool(rf && rf->isChain); return true;
        case HostFuncId::FieldHasInitializer: storeBool(rf && rf->hasInitializer); return true;

        // MethodMeta / RuntimeMethod
        case HostFuncId::MethodOwnerClassObj:
            baseRegs[0] = rm ? static_cast<uint64_t>(rm->ownerTypeIdx) : 0u;
            return true;
        case HostFuncId::MethodReturnTypeObj:
            baseRegs[0] = rm ? static_cast<uint64_t>(rm->returnTypeIdx) : 0u;
            return true;
        case HostFuncId::MethodReturnTypeName:
            storeStr(rm ? std::string_view(rm->returnTypeName) : std::string_view{});
            return true;
        case HostFuncId::MethodAccess:
            baseRegs[0] = enumVal(module.accessEnumGlobalBase, rm ? rm->access : 0u);
            return true;
        case HostFuncId::MethodUnifier:
            storeStr(rm ? std::string_view(rm->unifier) : std::string_view{"0"});
            return true;
        case HostFuncId::MethodParamCount:
            storeInt(rm ? static_cast<int64_t>(rm->paramIndices.size()) : 0);
            return true;
        case HostFuncId::MethodGetParams: {
            std::vector<uint64_t> ids;
            if (rm) {
                for (const uint32_t pi : rm->paramIndices) ids.push_back(kTagParam | (static_cast<uint64_t>(pi) + 1));
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::MethodIsLock:        storeBool(rm && rm->isLock); return true;
        case HostFuncId::MethodIsEmbody:      storeBool(rm && rm->isEmbody); return true;
        case HostFuncId::MethodIsClassManage: storeBool(rm && rm->isClassManage); return true;
        case HostFuncId::MethodIsNoGc:        storeBool(rm && rm->isNoGc); return true;
        case HostFuncId::MethodIsAsync:       storeBool(rm && rm->isAsync); return true;
        case HostFuncId::MethodIsLazy:        storeBool(rm && rm->isLazy); return true;
        case HostFuncId::MethodIsConstructor: storeBool(rm && rm->isConstructor); return true;
        case HostFuncId::MethodIsDestructor:  storeBool(rm && rm->isDestructor); return true;

        // ParamMeta / RuntimeParam
        case HostFuncId::ParamTypeObj:
            baseRegs[0] = rp ? static_cast<uint64_t>(rp->typeIdx) : 0u;
            return true;
        case HostFuncId::ParamTypeName:
            storeStr(rp ? std::string_view(rp->typeName) : std::string_view{});
            return true;
        case HostFuncId::ParamMemoryColor:
            baseRegs[0] = enumVal(module.memoryColorEnumGlobalBase, rp ? rp->memoryColor : 1u);
            return true;
        case HostFuncId::ParamIsLock:     storeBool(rp && rp->isLock); return true;
        case HostFuncId::ParamIsLink:     storeBool(rp && rp->isLink); return true;
        case HostFuncId::ParamIsProvided: storeBool(rp && rp->isProvided); return true;
        case HostFuncId::ParamHasDefault: storeBool(rp && rp->hasDefault); return true;

        default:
            outError = "Unsupported runtime host function ID: " + std::to_string(hostId);
            return false;
    }
}

} // namespace kinet::vm
