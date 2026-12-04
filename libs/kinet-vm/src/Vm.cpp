#include "kinet/vm/Vm.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <dlfcn.h>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace kinet::vm {

namespace {

inline constexpr uint64_t kReflectTagMask   = 0xFFFF000000000000ULL;
inline constexpr uint64_t kReflectIdxMask   = 0x0000FFFFFFFFFFFFULL;
inline constexpr uint64_t kTagField         = 1ULL << 48;
inline constexpr uint64_t kTagMethod        = 2ULL << 48;
inline constexpr uint64_t kTagParam         = 3ULL << 48;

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
    for (const auto& rb : mod.runtimeBootstrap) {
        if (rb.funcIdx >= mod.functions.size()) {
            outErr = "Invalid runtimeBootstrap funcIdx in bytecode module";
            return false;
        }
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
        if (cls.zeroArgCtorFuncIdx != 0xFFFFu && cls.zeroArgCtorFuncIdx >= mod.functions.size()) {
            outErr = "Invalid zeroArgCtorFuncIdx in class '" + cls.name + "'";
            return false;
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
                case OpCode::CallExtern:
                    if (decodeBx(inst) >= mod.externFuncs.size()) {
                        outErr = "CallExtern index out of bounds in '" + fn.name + "'";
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

struct VirtualMachine::ConcurrencyRuntime {
    struct OnceLockEntry {
        bool locked = false;
        std::condition_variable cv{};
    };

    struct ChannelBox {
        uint8_t elemKind = 0; // 0=plain, 1=string, 2=ownedObj
        uint8_t elemSlots = 1;
        std::mutex mtx{};
        std::condition_variable cv{};
        std::deque<std::vector<uint64_t>> queue{};
        bool closed = false;
        std::atomic<uint32_t> refCount{1};
    };

    struct SharedBox {
        uint8_t elemKind = 0;
        uint8_t elemSlots = 1;
        std::vector<uint64_t> data{};
        std::atomic<uint32_t> refCount{1};
    };

    struct ThreadBox {
        std::thread worker{};
        std::atomic<bool> started{false};
        std::atomic<bool> running{false};
        ObjectHeader* actionObj = nullptr;
        bool ownsAction = false;
        std::mutex joinMtx{};
        bool joined = false;
        std::string workerError{};
        ObjectHeader* workerEx = nullptr;
    };

    struct TaskScopeBox {
        std::mutex mtx{};
        std::vector<std::thread> workers{};
        std::vector<std::pair<ObjectHeader*, bool>> ownedActions{};
        std::string firstError{};
        ObjectHeader* firstEx = nullptr;
    };

    struct IncomingBox {
        uint8_t elemKind = 0;
        uint8_t elemSlots = 1;
        std::thread worker{};
        std::atomic<bool> ready{false};
        std::vector<uint64_t> resultSlots{};
        ObjectHeader* thrownEx = nullptr;
        std::string error{};
        std::atomic<uint32_t> refCount{1};
        std::mutex joinMtx{};
        bool joined = false;
    };

    std::mutex onceMutex{};
    std::unordered_map<uint16_t, std::unique_ptr<OnceLockEntry>> onceLocks{};

    std::mutex regMutex{};
    uint64_t nextHandle = 1;
    std::unordered_map<uint64_t, std::shared_ptr<ChannelBox>> channels{};
    std::unordered_map<uint64_t, std::shared_ptr<SharedBox>> shareds{};
    std::unordered_map<uint64_t, std::shared_ptr<IncomingBox>> incomings{};
    std::unordered_map<uint64_t, std::string> filePaths{};
    std::unordered_map<uint64_t, std::unique_ptr<std::ifstream>> fileReaders{};
    std::unordered_map<uint64_t, std::unique_ptr<std::ofstream>> fileWriters{};
    uint64_t nextIoId = 1;
    std::unordered_map<ObjectHeader*, std::shared_ptr<ThreadBox>> threads{};

    static void destroyBoxPayload(uint8_t elemKind,
                                  uint8_t elemSlots,
                                  std::vector<uint64_t>& slots,
                                  VmHeap& heap,
                                  const ir::BytecodeModule& mod) {
        if (slots.empty()) return;
        if (elemKind == 1 && slots.size() >= ir::kStringSlots) {
            StringFrame sf = StringFrame::loadFromSlots(slots.data());
            sf.destroy();
        } else if (elemKind == 2 && elemSlots == 1) {
            ObjectHeader* obj = asObjPtr(slots[0]);
            if (obj && obj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(obj, mod);
            }
        }
        slots.clear();
    }

    void reset() {
        onceLocks.clear();
        channels.clear();
        shareds.clear();
        incomings.clear();
        threads.clear();
        filePaths.clear();
        fileReaders.clear();
        fileWriters.clear();
        nextIoId = 1;
        nextHandle = 1;
    }

    void shutdownAll(VmHeap& heap, const ir::BytecodeModule& mod) {
        std::vector<std::shared_ptr<ThreadBox>> allThreads;
        std::vector<std::shared_ptr<IncomingBox>> allIncomings;
        {
            std::lock_guard<std::mutex> lk(regMutex);
            for (auto& [k, tb] : threads) allThreads.push_back(tb);
            for (auto& [k, ib] : incomings) allIncomings.push_back(ib);
        }
        for (auto& tb : allThreads) {
            std::lock_guard<std::mutex> jlk(tb->joinMtx);
            if (tb->worker.joinable()) tb->worker.join();
            tb->joined = true;
            if (tb->ownsAction && tb->actionObj &&
                tb->actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(tb->actionObj, mod);
                tb->actionObj = nullptr;
            }
            if (tb->workerEx && tb->workerEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(tb->workerEx, mod);
                tb->workerEx = nullptr;
            }
        }
        for (auto& ib : allIncomings) {
            std::lock_guard<std::mutex> jlk(ib->joinMtx);
            if (ib->worker.joinable()) ib->worker.join();
            ib->joined = true;
            destroyBoxPayload(ib->elemKind, ib->elemSlots, ib->resultSlots, heap, mod);
            if (ib->thrownEx && ib->thrownEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                (void)heap.freeOwned(ib->thrownEx, mod);
                ib->thrownEx = nullptr;
            }
        }
        std::vector<std::shared_ptr<ChannelBox>> allChannels;
        std::vector<std::shared_ptr<SharedBox>> allShareds;
        {
            std::lock_guard<std::mutex> lk(regMutex);
            for (auto& [k, cb] : channels) allChannels.push_back(cb);
            for (auto& [k, sb] : shareds) allShareds.push_back(sb);
            threads.clear();
            incomings.clear();
            channels.clear();
            shareds.clear();
            onceLocks.clear();
        }
        for (auto& cb : allChannels) {
            std::lock_guard<std::mutex> clk(cb->mtx);
            while (!cb->queue.empty()) {
                destroyBoxPayload(cb->elemKind, cb->elemSlots, cb->queue.front(), heap, mod);
                cb->queue.pop_front();
            }
        }
        for (auto& sb : allShareds) {
            destroyBoxPayload(sb->elemKind, sb->elemSlots, sb->data, heap, mod);
        }
    }
};

VirtualMachine::VirtualMachine()
    : rt_(std::make_unique<ConcurrencyRuntime>()) {
    mainCtx_.stack.assign(kStackSlots, 0u);
}

VirtualMachine::~VirtualMachine() {
    for (auto& [path, handle] : dlHandles_) {
        if (handle) dlclose(handle);
    }
}

bool VirtualMachine::validateModule(const ir::BytecodeModule& module, std::string& outError) {
    return validateBytecodeModule(module, outError);
}

void VirtualMachine::scanGcRoots(const ir::BytecodeModule& module,
                                 const ExecContext& ctx,
                                 const std::function<void(ObjectHeader*)>& markRoot) noexcept {
    if (ctx.activeException) markRoot(ctx.activeException);
    for (const uint16_t gSlot : module.globalRefSlots) {
        if (gSlot < globals_.size()) {
            if (ObjectHeader* obj = asObjPtr(globals_[gSlot])) markRoot(obj);
        }
    }
    for (size_t fi = 0; fi < ctx.frameCount; ++fi) {
        const auto& f = ctx.frames[fi];
        if (!f.fn) continue;
        const uint64_t* baseRegs = ctx.stack.data() + f.base;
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
    rt_->reset();
    dynReflectTypes_.clear();
    globals_.assign(module.globalSlots, 0u);
    activeOutput_ = &result.output;

    mainCtx_.frameCount = 0;
    mainCtx_.arena.releaseAll(nullptr);
    mainCtx_.activeException = nullptr;
    mainCtx_.isWorker = false;
    mainCtx_.ok = true;
    mainCtx_.error.clear();
    mainCtx_.returnSlots.clear();
    mainCtx_.stackTrace.clear();
    mainCtx_.opCount = 0;
    mainCtx_.thrownExceptionObj = nullptr;
    if (mainCtx_.stack.size() < kStackSlots) mainCtx_.stack.assign(kStackSlots, 0u);

    mainCtx_.bootstrapNext = 0;
    const bool hasInit = module.initFuncIdx.has_value();
    const bool hasBoot = !module.runtimeBootstrap.empty();
    mainCtx_.runningInit = hasInit || hasBoot;
    mainCtx_.entryFn = entry;
    if (hasInit) {
        const FunctionChunk* startFn = &module.functions[*module.initFuncIdx];
        std::fill_n(mainCtx_.stack.begin(), startFn->maxRegs + 4, 0u);
        mainCtx_.frames[mainCtx_.frameCount++] = CallFrame{.fn = startFn, .base = 0, .ip = 0, .arenaBaseDepth = 0};
    } else if (hasBoot) {
        mainCtx_.frameCount = 1;
        setupBootstrapFrame(module, mainCtx_, 0);
        mainCtx_.bootstrapNext = 1;
    } else {
        std::fill_n(mainCtx_.stack.begin(), entry->maxRegs + 4, 0u);
        if (config.initRegs) config.initRegs(heap_, module, mainCtx_.stack.data());
        mainCtx_.frames[mainCtx_.frameCount++] = CallFrame{.fn = entry, .base = 0, .ip = 0, .arenaBaseDepth = 0};
    }

    const bool ok = runLoop<DebugTrace>(module, mainCtx_, &config, &result.output);
    activeOutput_ = nullptr;
    rt_->shutdownAll(heap_, module);

    result.ok = ok;
    result.error = std::move(mainCtx_.error);
    result.returnSlots = std::move(mainCtx_.returnSlots);
    result.stackTrace = std::move(mainCtx_.stackTrace);
    result.instructionsExecuted = mainCtx_.opCount;
    result.liveOwnedAfterRun = heap_.liveOwnedCount();
    result.liveGcAfterRun = heap_.liveGcCount();
    result.totalOwnedAllocs = heap_.totalOwnedAllocs();
    result.totalGcAllocs = heap_.totalGcAllocs();
    result.totalArenaAllocs = heap_.totalArenaAllocs() + mainCtx_.arena.totalArenaAllocs;
    result.arenaChunksAllocated = heap_.arenaChunksAllocated() + mainCtx_.arena.arenaChunksAllocated;
    result.arenaChunkReuses = heap_.arenaChunkReuses() + mainCtx_.arena.arenaChunkReuses;
    result.slabAllocs = heap_.slabAllocs();
    result.gcCycles = heap_.gcCycles();
    result.gcObjectsCollected = heap_.gcObjectsCollected();
    mainCtx_.arena.releaseAll(&module);
    heap_.releaseAll(&module);
    return result;
}

template <bool DebugTrace>
bool VirtualMachine::runLoop(const ir::BytecodeModule& module,
                             ExecContext& ctx,
                             const VmConfig* config,
                             std::vector<std::string>* outOutput) {
    using namespace ir;

    CallFrame* frame = &ctx.frames[ctx.frameCount - 1];
    const uint32_t* code = frame->fn->code.data();
    const uint32_t* ip = code + frame->ip;
    uint64_t* regs = ctx.stack.data() + frame->base;
    uint32_t inst = 0;

    auto syncIp = [&]() noexcept {
        if (ctx.frameCount > 0 && code) {
            frame->ip = static_cast<size_t>(ip - code);
        }
    };

    auto rootScanner = [&](const std::function<void(ObjectHeader*)>& markRoot) {
        scanGcRoots(module, ctx, markRoot);
    };

    auto fail = [&](std::string msg) -> bool {
        syncIp();
        ctx.stackTrace.clear();
        for (size_t fi = ctx.frameCount; fi > 0; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            ctx.stackTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        std::string fnName = "<unknown>";
        uint32_t line = 0;
        if (ctx.frameCount > 0) {
            const CallFrame& top = ctx.frames[ctx.frameCount - 1];
            fnName = top.fn->name;
            const size_t lineIdx = (top.ip > 0) ? (top.ip - 1) : 0;
            line = (lineIdx < top.fn->lines.size()) ? top.fn->lines[lineIdx] : 0;
        }
        ctx.ok = false;
        ctx.error = "Runtime error in " + fnName + " (line " + std::to_string(line) + "): " + std::move(msg);
        ctx.arena.releaseAll(&module);
        return false;
    };

    auto failUnhandled = [&](std::string msg,
                             std::vector<std::string> savedTrace,
                             std::string throwFnName,
                             uint32_t throwLine,
                             ObjectHeader* unhandledEx) -> bool {
        ctx.stackTrace = std::move(savedTrace);
        ctx.ok = false;
        ctx.error = "Runtime error in " + throwFnName + " (line " + std::to_string(throwLine) + "): " + std::move(msg);
        ctx.thrownExceptionObj = unhandledEx;
        ctx.arena.releaseAll(&module);
        return false;
    };

    auto dispatchException = [&](ObjectHeader* exObj) -> bool {
        ctx.activeException = exObj;
        while (ctx.frameCount > 0) {
            CallFrame& cur = ctx.frames[ctx.frameCount - 1];
            const uint32_t throwIp = (cur.ip > 0) ? static_cast<uint32_t>(cur.ip - 1) : 0u;
            for (const auto& h : cur.fn->exceptionHandlers) {
                if (throwIp >= h.tryStart && throwIp < h.tryEnd) {
                    heap_.exitArenasDownTo(cur.arenaBaseDepth + h.arenaDepth, module, &ctx.arena);
                    frame = &ctx.frames[ctx.frameCount - 1];
                    code = frame->fn->code.data();
                    regs = ctx.stack.data() + frame->base;
                    if (!h.isUnwind) {
                        regs[h.errReg] = fromObjPtr(ctx.activeException);
                        ctx.activeException = nullptr;
                    }
                    frame->ip = h.handlerIp;
                    ip = code + h.handlerIp;
                    return true;
                }
            }
            heap_.exitArenasDownTo(cur.arenaBaseDepth, module, &ctx.arena);
            --ctx.frameCount;
        }
        return false;
    };

    auto appendOutput = [&](std::string_view sv) {
        if (!outOutput) return;
        if (heap_.isMultithreaded()) {
            std::lock_guard<std::mutex> lk(outputMutex_);
            outOutput->emplace_back(sv);
        } else {
            outOutput->emplace_back(sv);
        }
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
        &&OP_PHASE_GET, &&OP_PHASE_SET, &&OP_PHASE_CAS,
        &&OP_CALL_DYN, &&OP_CALL_EXTERN
    };

#define DISPATCH() do { \
        inst = *ip++; \
        ++ctx.opCount; \
        if constexpr (DebugTrace) { \
            if (config && config->traceOut) { \
                const size_t curIp = static_cast<size_t>((ip - 1) - code); \
                (*config->traceOut) << "  [VM] " << frame->fn->name << "@" << std::setw(4) << std::setfill('0') << curIp \
                                    << std::setfill(' ') << "  " << std::left << std::setw(14) << opName(decodeOp(inst)) \
                                    << std::right << " A=" << static_cast<int>(decodeA(inst)) \
                                    << " B=" << static_cast<int>(decodeB(inst)) \
                                    << " C=" << static_cast<int>(decodeC(inst)) << "\n"; \
            } \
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
        ++ctx.opCount;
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
        ObjectHeader* obj = heap_.allocObject(clsIdx, module.classes[clsIdx].totalSlots, HeapColor::Arena, &module, &ctx.arena);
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

        ArrayHeader* arr = heap_.allocArray(static_cast<uint64_t>(len), elemSlots, isStr, color, isRef, &ctx.arena);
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
        if (ctx.frameCount >= kMaxCallDepth) return fail("StackOverflowError");
        const FunctionChunk* callee = &module.functions[decodeBx(inst)];
        const uint32_t newBase = frame->base + decodeA(inst);
        if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(ctx.stack.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = ctx.stack.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(RET) {
        const uint8_t retBase = decodeA(inst);
        const uint8_t retSlots = decodeB(inst);

        if (ctx.frameCount == 1) {
            if (!ctx.isWorker && ctx.runningInit) {
                if (ctx.bootstrapNext < module.runtimeBootstrap.size()) {
                    setupBootstrapFrame(module, ctx, ctx.bootstrapNext++);
                    frame = &ctx.frames[0];
                    code = frame->fn->code.data();
                    ip = code;
                    regs = ctx.stack.data();
                    DISPATCH();
                }
                ctx.runningInit = false;
                std::fill_n(ctx.stack.begin(), ctx.entryFn->maxRegs + 4, 0u);
                if (config && config->initRegs) config->initRegs(heap_, module, ctx.stack.data());
                ctx.frames[0] = CallFrame{.fn = ctx.entryFn, .base = 0, .ip = 0, .arenaBaseDepth = 0};
                frame = &ctx.frames[0];
                code = frame->fn->code.data();
                ip = code;
                regs = ctx.stack.data();
                DISPATCH();
            }
            ctx.returnSlots.assign(regs + retBase, regs + retBase + retSlots);
            ctx.ok = true;
            return true;
        }

        if (retSlots > 0 && retBase != 0) {
            std::memmove(regs, regs + retBase, static_cast<size_t>(retSlots) * sizeof(uint64_t));
        }
        --ctx.frameCount;
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code + frame->ip;
        regs = ctx.stack.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(PRINT_I64) {
        char buf[32];
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), asI64(regs[decodeA(inst)]));
        appendOutput(ec == std::errc{} ? std::string_view(buf, static_cast<size_t>(ptr - buf)) : "0");
        DISPATCH();
    }

    CASE_OP(PRINT_F64) {
        char buf[48];
        appendOutput(formatDoubleBuf(asF64(regs[decodeA(inst)]), buf, sizeof(buf)));
        DISPATCH();
    }

    CASE_OP(PRINT_BOOL)
        appendOutput((regs[decodeA(inst)] != 0) ? "true" : "false");
        DISPATCH();

    CASE_OP(PRINT_STR) {
        const StringFrame s = StringFrame::loadFromSlots(regs + decodeA(inst));
        appendOutput(s.view());
        DISPATCH();
    }

    CASE_OP(TRAP_REQUIRE)
        if (regs[decodeA(inst)] == 0) return fail("RequireMaskThrownException");
        DISPATCH();

    CASE_OP(TRAP_ENSURE)
        if (regs[decodeA(inst)] == 0) return fail("EnsureMaskThrownException");
        DISPATCH();

    CASE_OP(LOAD_GLOBAL)
        if (heap_.isMultithreaded()) {
            regs[decodeA(inst)] = std::atomic_ref<uint64_t>(globals_[decodeBx(inst)]).load(std::memory_order_acquire);
        } else {
            regs[decodeA(inst)] = globals_[decodeBx(inst)];
        }
        DISPATCH();

    CASE_OP(SET_GLOBAL)
        if (heap_.isMultithreaded()) {
            std::atomic_ref<uint64_t>(globals_[decodeBx(inst)]).store(regs[decodeA(inst)], std::memory_order_release);
        } else {
            globals_[decodeBx(inst)] = regs[decodeA(inst)];
        }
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
            ObjectHeader* hostEx = nullptr;
            if (!handleRuntimeHostCall(module, ctx, hostId, regs + decodeA(inst), hostErr, &hostEx)) {
                if (hostEx) {
                    syncIp();
                    std::vector<std::string> savedTrace;
                    savedTrace.reserve(ctx.frameCount);
                    for (size_t fi = ctx.frameCount; fi > 0; --fi) {
                        const CallFrame& f = ctx.frames[fi - 1];
                        const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
                        const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
                        savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
                    }
                    const std::string throwFnName = frame->fn->name;
                    const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
                    const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
                    if (!dispatchException(hostEx)) {
                        std::string exName = "UnhandledException";
                        if (hostEx->classIdx < module.classes.size()) {
                            exName = module.classes[hostEx->classIdx].name;
                        }
                        return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine, hostEx);
                    }
                } else {
                    return fail(hostErr.empty() ? "Runtime host call failed" : std::move(hostErr));
                }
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
        if (ctx.frameCount >= kMaxCallDepth) return fail("StackOverflowError");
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
        if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(ctx.stack.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = ctx.stack.data() + frame->base;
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
        heap_.enterArena(bytes > 0 ? static_cast<size_t>(bytes) : 64u, &ctx.arena);
        DISPATCH();
    }

    CASE_OP(ARENA_EXIT) {
        heap_.exitArena(module, &ctx.arena);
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
        savedTrace.reserve(ctx.frameCount);
        for (size_t fi = ctx.frameCount; fi > 0; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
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
            return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine, exObj);
        }
    }
    DISPATCH();

    CASE_OP(RETHROW) {
        syncIp();
        std::vector<std::string> savedTrace;
        savedTrace.reserve(ctx.frameCount);
        for (size_t fi = ctx.frameCount; fi > 0; --fi) {
            const CallFrame& f = ctx.frames[fi - 1];
            const size_t lIdx = (f.ip > 0) ? (f.ip - 1) : 0;
            const uint32_t ln = (lIdx < f.fn->lines.size()) ? f.fn->lines[lIdx] : 0;
            savedTrace.push_back(f.fn->name + " (line " + std::to_string(ln) + ")");
        }
        const std::string throwFnName = frame->fn->name;
        const size_t throwLIdx = (frame->ip > 0) ? (frame->ip - 1) : 0;
        const uint32_t throwLine = (throwLIdx < frame->fn->lines.size()) ? frame->fn->lines[throwLIdx] : 0;
        if (!dispatchException(ctx.activeException)) {
            std::string exName = "UnhandledException";
            if (ctx.activeException && ctx.activeException->classIdx < module.classes.size()) {
                exName = module.classes[ctx.activeException->classIdx].name;
            }
            return failUnhandled("Unhandled exception: " + exName, std::move(savedTrace), throwFnName, throwLine, ctx.activeException);
        }
    }
    DISPATCH();

    CASE_OP(TRAP_EXCEPTIONAL) {
        ObjectHeader* exObj = asObjPtr(regs[decodeA(inst)]);
        if (exObj) {
            syncIp();
            std::vector<std::string> savedTrace;
            savedTrace.reserve(ctx.frameCount);
            for (size_t fi = ctx.frameCount; fi > 0; --fi) {
                const CallFrame& f = ctx.frames[fi - 1];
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
                return failUnhandled("Unhandled exception from Exceptional<T>: " + exName, std::move(savedTrace), throwFnName, throwLine, exObj);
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

    CASE_OP(CALL_DYN) {
        const uint16_t fnIdx = static_cast<uint16_t>(regs[decodeB(inst)]);
        if (fnIdx == 0xFFFFu) {
            DISPATCH();
        }
        if (fnIdx >= module.functions.size()) {
            return fail("Invalid dynamic call function index");
        }
        if (ctx.frameCount >= kMaxCallDepth) return fail("StackOverflowError");
        const FunctionChunk* callee = &module.functions[fnIdx];
        const uint32_t newBase = frame->base + decodeA(inst);
        if (newBase + callee->maxRegs >= ctx.stack.size()) return fail("RegisterStackOverflowError");
        if (callee->maxRegs > callee->paramSlots &&
            (!callee->refRegSlots.empty() || !callee->unionRegSlots.empty())) {
            std::memset(ctx.stack.data() + newBase + callee->paramSlots, 0,
                        static_cast<size_t>(callee->maxRegs - callee->paramSlots) * sizeof(uint64_t));
        }
        frame->ip = static_cast<size_t>(ip - code);
        ctx.frames[ctx.frameCount++] = CallFrame{.fn = callee, .base = newBase, .ip = 0, .arenaBaseDepth = heap_.arenaDepth(&ctx.arena)};
        frame = &ctx.frames[ctx.frameCount - 1];
        code = frame->fn->code.data();
        ip = code;
        regs = ctx.stack.data() + frame->base;
        DISPATCH();
    }

    CASE_OP(CALL_EXTERN) {
        const uint16_t extIdx = decodeBx(inst);
        if (extIdx >= module.externFuncs.size()) {
            return fail("Invalid extern function index");
        }
        const auto& ef = module.externFuncs[extIdx];
        void* dlh = RTLD_DEFAULT;
        if (!ef.libPath.empty()) {
            if (auto it = dlHandles_.find(ef.libPath); it != dlHandles_.end()) {
                dlh = it->second;
            } else {
                dlh = dlopen(ef.libPath.c_str(), RTLD_LAZY);
                if (!dlh) {
                    return fail("dlopen failed for '" + ef.libPath + "'");
                }
                dlHandles_.emplace(ef.libPath, dlh);
            }
        }
        void* sym = dlsym(dlh, ef.symbolName.c_str());
        if (!sym) {
            return fail("Unresolved extern symbol '" + ef.symbolName + "'");
        }

        uint64_t* base = regs + decodeA(inst);
        uint64_t iArgs[6]{};
        double fArgs[4]{};
        size_t nInt = 0;
        size_t nFp = 0;
        std::vector<std::string> tempStrs;
        tempStrs.reserve(ef.paramTypes.size());
        size_t slot = 0;
        for (const uint8_t ptRaw : ef.paramTypes) {
            const auto pt = static_cast<ir::FfiType>(ptRaw);
            if (pt == ir::FfiType::F32 || pt == ir::FfiType::F64) {
                if (nFp < 4) fArgs[nFp++] = asF64(base[slot]);
                ++slot;
            } else if (pt == ir::FfiType::CStr) {
                StringFrame sf = StringFrame::loadFromSlots(base + slot);
                tempStrs.emplace_back(sf.view());
                sf.destroy();
                if (nInt < 6) iArgs[nInt++] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tempStrs.back().c_str()));
                slot += ir::kStringSlots;
            } else {
                if (nInt < 6) iArgs[nInt++] = base[slot];
                ++slot;
            }
        }

        auto callIntRet = [&]() -> uint64_t {
            if (nFp == 0) {
                switch (nInt) {
                    case 0: return reinterpret_cast<uint64_t(*)()>(sym)();
                    case 1: return reinterpret_cast<uint64_t(*)(uint64_t)>(sym)(iArgs[0]);
                    case 2: return reinterpret_cast<uint64_t(*)(uint64_t, uint64_t)>(sym)(iArgs[0], iArgs[1]);
                    case 3: return reinterpret_cast<uint64_t(*)(uint64_t, uint64_t, uint64_t)>(sym)(iArgs[0], iArgs[1], iArgs[2]);
                    case 4: return reinterpret_cast<uint64_t(*)(uint64_t, uint64_t, uint64_t, uint64_t)>(sym)(iArgs[0], iArgs[1], iArgs[2], iArgs[3]);
                    case 5: return reinterpret_cast<uint64_t(*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>(sym)(iArgs[0], iArgs[1], iArgs[2], iArgs[3], iArgs[4]);
                    default: return reinterpret_cast<uint64_t(*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>(sym)(iArgs[0], iArgs[1], iArgs[2], iArgs[3], iArgs[4], iArgs[5]);
                }
            }
            if (nInt == 1 && nFp == 1) {
                return reinterpret_cast<uint64_t(*)(uint64_t, double)>(sym)(iArgs[0], fArgs[0]);
            }
            return reinterpret_cast<uint64_t(*)(double, double, double, double)>(sym)(fArgs[0], fArgs[1], fArgs[2], fArgs[3]);
        };

        auto callDoubleRet = [&]() -> double {
            if (nInt == 0) {
                switch (nFp) {
                    case 0: return reinterpret_cast<double(*)()>(sym)();
                    case 1: return reinterpret_cast<double(*)(double)>(sym)(fArgs[0]);
                    case 2: return reinterpret_cast<double(*)(double, double)>(sym)(fArgs[0], fArgs[1]);
                    case 3: return reinterpret_cast<double(*)(double, double, double)>(sym)(fArgs[0], fArgs[1], fArgs[2]);
                    default: return reinterpret_cast<double(*)(double, double, double, double)>(sym)(fArgs[0], fArgs[1], fArgs[2], fArgs[3]);
                }
            }
            return reinterpret_cast<double(*)(uint64_t, double)>(sym)(iArgs[0], fArgs[0]);
        };

        const auto rt = static_cast<ir::FfiType>(ef.retType);
        switch (rt) {
            case ir::FfiType::Void:
                (void)callIntRet();
                break;
            case ir::FfiType::I32: {
                const int32_t v = static_cast<int32_t>(static_cast<uint32_t>(callIntRet()));
                base[0] = fromI64(static_cast<int64_t>(v));
                break;
            }
            case ir::FfiType::I64:
            case ir::FfiType::Ptr:
                base[0] = callIntRet();
                break;
            case ir::FfiType::F32:
            case ir::FfiType::F64:
                base[0] = fromF64(callDoubleRet());
                break;
            case ir::FfiType::CStr: {
                const char* cstr = reinterpret_cast<const char*>(static_cast<uintptr_t>(callIntRet()));
                StringFrame::storeToSlots(base, StringFrame::makeFromView(cstr ? std::string_view(cstr) : std::string_view{}));
                break;
            }
        }
    }
    DISPATCH();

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

const ir::ReflectTypeEntry* VirtualMachine::resolveReflectType(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if (handle == 0 || (handle & kReflectTagMask) != 0) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    if (idx < module.reflectTypes.size()) return &module.reflectTypes[idx];
    const size_t dIdx = idx - module.reflectTypes.size();
    if (dIdx < dynReflectTypes_.size()) return &dynReflectTypes_[dIdx];
    return nullptr;
}

const ir::ReflectFieldEntry* VirtualMachine::resolveReflectField(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if ((handle & kReflectTagMask) != kTagField) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    return (idx < module.reflectFields.size()) ? &module.reflectFields[idx] : nullptr;
}

const ir::ReflectMethodEntry* VirtualMachine::resolveReflectMethod(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if ((handle & kReflectTagMask) != kTagMethod) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    return (idx < module.reflectMethods.size()) ? &module.reflectMethods[idx] : nullptr;
}

const ir::ReflectParamEntry* VirtualMachine::resolveReflectParam(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if ((handle & kReflectTagMask) != kTagParam) return nullptr;
    const size_t idx = static_cast<size_t>((handle & kReflectIdxMask) - 1);
    return (idx < module.reflectParams.size()) ? &module.reflectParams[idx] : nullptr;
}

const std::vector<ir::ReflectMarkEntry>* VirtualMachine::resolveTargetMarks(const ir::BytecodeModule& module, uint64_t handle) const noexcept {
    if (const auto* rt = resolveReflectType(module, handle)) return &rt->marks;
    if (const auto* rf = resolveReflectField(module, handle)) return &rf->marks;
    if (const auto* rm = resolveReflectMethod(module, handle)) return &rm->marks;
    if (const auto* rp = resolveReflectParam(module, handle)) return &rp->marks;
    return nullptr;
}

uint64_t VirtualMachine::materializeMarkObject(const ir::BytecodeModule& module, const ir::ReflectMarkEntry& rme) {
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
}

void VirtualMachine::setupBootstrapFrame(const ir::BytecodeModule& module, ExecContext& ctx, size_t bootIdx) {
    const auto& rb = module.runtimeBootstrap[bootIdx];
    const ir::FunctionChunk* fn = &module.functions[rb.funcIdx];
    const size_t clearSlots = std::max<size_t>(static_cast<size_t>(fn->maxRegs) + 4, 4);
    std::fill_n(ctx.stack.begin(), clearSlots, 0u);
    const auto* marks = resolveTargetMarks(module, rb.targetHandle);
    const uint64_t markObj = (marks && rb.markIndex < marks->size())
        ? materializeMarkObject(module, (*marks)[rb.markIndex])
        : 0u;
    ctx.stack[0] = 0u;
    ctx.stack[1] = markObj;
    ctx.stack[2] = rb.targetHandle;
    ctx.frames[0] = CallFrame{.fn = fn, .base = 0, .ip = 0, .arenaBaseDepth = 0};
}

bool VirtualMachine::handleRuntimeHostCall(const ir::BytecodeModule& module,
                                           ExecContext& ctx,
                                           uint16_t hostId,
                                           uint64_t* baseRegs,
                                           std::string& outError,
                                           ObjectHeader** outException) {
    (void)ctx;
    using ir::HostFuncId;

    const uint64_t selfH = baseRegs[0];
    const uint64_t* argRegs = baseRegs + 1;

    auto getType = [&](uint64_t h) -> const ir::ReflectTypeEntry* {
        return resolveReflectType(module, h);
    };
    auto getField = [&](uint64_t h) -> const ir::ReflectFieldEntry* {
        return resolveReflectField(module, h);
    };
    auto getMethod = [&](uint64_t h) -> const ir::ReflectMethodEntry* {
        return resolveReflectMethod(module, h);
    };
    auto getParam = [&](uint64_t h) -> const ir::ReflectParamEntry* {
        return resolveReflectParam(module, h);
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
        return resolveTargetMarks(module, selfH);
    };

    auto materializeMark = [&](const ir::ReflectMarkEntry& rme) -> uint64_t {
        return materializeMarkObject(module, rme);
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
        case HostFuncId::TypesClassesWithMark: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            std::vector<uint64_t> ids;
            for (size_t i = 0; i < module.reflectTypes.size(); ++i) {
                const auto& t = module.reflectTypes[i];
                if (t.kind != 0 || t.isPrimitive) continue;
                for (const auto& m : t.marks) {
                    if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                        ids.push_back(static_cast<uint64_t>(i + 1));
                        break;
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassFieldsWithMark: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t fi : rt->fieldIndices) {
                    if (fi >= module.reflectFields.size()) continue;
                    for (const auto& m : module.reflectFields[fi].marks) {
                        if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                            ids.push_back(kTagField | (static_cast<uint64_t>(fi) + 1));
                            break;
                        }
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassMethodsWithMark: {
            const uint64_t mTypeH = argRegs[0];
            const auto* mRt = getType(mTypeH);
            const std::string key = mRt ? toKebab(mRt->name) : std::string{};
            std::vector<uint64_t> ids;
            if (rt) {
                for (const uint32_t mi : rt->methodIndices) {
                    if (mi >= module.reflectMethods.size()) continue;
                    for (const auto& m : module.reflectMethods[mi].marks) {
                        if ((mTypeH != 0 && m.markTypeIdx == mTypeH) || (!key.empty() && m.kebabName == key)) {
                            ids.push_back(kTagMethod | (static_cast<uint64_t>(mi) + 1));
                            break;
                        }
                    }
                }
            }
            return storeU64Arr(ids);
        }
        case HostFuncId::ClassNewInstance: {
            if (!rt || rt->kind != 0 || rt->isPrimitive || rt->isContract || rt->isAbstract ||
                rt->isEnum || rt->isFrame || rt->classIdx == 0xFFFFu || rt->classIdx >= module.classes.size()) {
                baseRegs[0] = 0u;
                baseRegs[1] = 0xFFFFu;
                return true;
            }
            const auto& meta = module.classes[rt->classIdx];
            if (meta.zeroArgCtorFuncIdx == 0xFFFFu || meta.zeroArgCtorFuncIdx >= module.functions.size()) {
                baseRegs[0] = 0u;
                baseRegs[1] = 0xFFFFu;
                return true;
            }
            ObjectHeader* obj = heap_.allocObject(rt->classIdx, meta.totalSlots, HeapColor::Safe, &module);
            if (!obj) {
                outError = "OutOfMemoryError in Class.newInstance";
                return false;
            }
            baseRegs[0] = fromObjPtr(obj);
            baseRegs[1] = static_cast<uint64_t>(meta.zeroArgCtorFuncIdx);
            return true;
        }
        case HostFuncId::RawPtrAlloc: {
            const size_t elemBytes = static_cast<size_t>(std::max<int64_t>(1, asI64(baseRegs[0])));
            const size_t count = static_cast<size_t>(std::max<int64_t>(0, asI64(baseRegs[1])));
            void* p = std::calloc(count == 0 ? 1 : count, elemBytes);
            baseRegs[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
            return true;
        }
        case HostFuncId::RawPtrFree: {
            void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(selfH));
            std::free(p);
            return true;
        }
        case HostFuncId::RawPtrIsNull:
            storeBool(selfH == 0u);
            return true;
        case HostFuncId::RawPtrAddress:
            baseRegs[0] = selfH;
            return true;
        case HostFuncId::RawPtrOffset: {
            const intptr_t elemBytes = static_cast<intptr_t>(asI64(argRegs[0]));
            const intptr_t count = static_cast<intptr_t>(asI64(argRegs[1]));
            const uintptr_t addr = static_cast<uintptr_t>(selfH) + static_cast<uintptr_t>(count * elemBytes);
            baseRegs[0] = static_cast<uint64_t>(addr);
            return true;
        }
        case HostFuncId::RawPtrRead: {
            if (selfH == 0u) {
                outError = "NullPointerException on RawPointer.read";
                return false;
            }
            const uint8_t* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(selfH));
            switch (argRegs[0]) {
                case 0: { int8_t v = 0; std::memcpy(&v, p, 1); baseRegs[0] = fromI64(v); break; }
                case 1: { uint8_t v = 0; std::memcpy(&v, p, 1); baseRegs[0] = v; break; }
                case 2: { int16_t v = 0; std::memcpy(&v, p, 2); baseRegs[0] = fromI64(v); break; }
                case 3: { uint16_t v = 0; std::memcpy(&v, p, 2); baseRegs[0] = v; break; }
                case 4: { int32_t v = 0; std::memcpy(&v, p, 4); baseRegs[0] = fromI64(v); break; }
                case 5: { uint32_t v = 0; std::memcpy(&v, p, 4); baseRegs[0] = v; break; }
                case 6: { int64_t v = 0; std::memcpy(&v, p, 8); baseRegs[0] = fromI64(v); break; }
                case 7: { uint64_t v = 0; std::memcpy(&v, p, 8); baseRegs[0] = v; break; }
                case 8: { float f = 0.0f; std::memcpy(&f, p, 4); baseRegs[0] = fromF64(static_cast<double>(f)); break; }
                case 9: { double d = 0.0; std::memcpy(&d, p, 8); baseRegs[0] = fromF64(d); break; }
                case 10: { uint8_t v = 0; std::memcpy(&v, p, 1); baseRegs[0] = (v != 0) ? 1u : 0u; break; }
                default: baseRegs[0] = 0u; break;
            }
            return true;
        }
        case HostFuncId::RawPtrWrite: {
            if (selfH == 0u) {
                outError = "NullPointerException on RawPointer.write";
                return false;
            }
            uint8_t* p = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(selfH));
            const uint64_t val = argRegs[1];
            switch (argRegs[0]) {
                case 0: { const auto v = static_cast<int8_t>(asI64(val)); std::memcpy(p, &v, 1); break; }
                case 1: { const auto v = static_cast<uint8_t>(val); std::memcpy(p, &v, 1); break; }
                case 2: { const auto v = static_cast<int16_t>(asI64(val)); std::memcpy(p, &v, 2); break; }
                case 3: { const auto v = static_cast<uint16_t>(val); std::memcpy(p, &v, 2); break; }
                case 4: { const auto v = static_cast<int32_t>(asI64(val)); std::memcpy(p, &v, 4); break; }
                case 5: { const auto v = static_cast<uint32_t>(val); std::memcpy(p, &v, 4); break; }
                case 6: { const auto v = asI64(val); std::memcpy(p, &v, 8); break; }
                case 7: { std::memcpy(p, &val, 8); break; }
                case 8: { const auto f = static_cast<float>(asF64(val)); std::memcpy(p, &f, 4); break; }
                case 9: { const auto d = asF64(val); std::memcpy(p, &d, 8); break; }
                case 10: { const uint8_t b = (val != 0) ? 1u : 0u; std::memcpy(p, &b, 1); break; }
                default: break;
            }
            return true;
        }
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

        // ==================== Stage 6.2 Concurrency ====================
        case HostFuncId::OnceLockEnter: {
            const uint16_t slot = static_cast<uint16_t>(baseRegs[0]);
            std::unique_lock<std::mutex> lk(rt_->onceMutex);
            auto& entry = rt_->onceLocks[slot];
            if (!entry) entry = std::make_unique<ConcurrencyRuntime::OnceLockEntry>();
            auto* ptr = entry.get();
            ptr->cv.wait(lk, [&] { return !ptr->locked; });
            ptr->locked = true;
            return true;
        }
        case HostFuncId::OnceLockExit: {
            const uint16_t slot = static_cast<uint16_t>(baseRegs[0]);
            std::lock_guard<std::mutex> lk(rt_->onceMutex);
            if (auto it = rt_->onceLocks.find(slot); it != rt_->onceLocks.end() && it->second) {
                it->second->locked = false;
                it->second->cv.notify_one();
            }
            return true;
        }

        // AtomicInt
        case HostFuncId::AtomicIntNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt"; return false; }
            std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .store(asI64(baseRegs[1]), std::memory_order_release);
            return true;
        }
        case HostFuncId::AtomicIntGet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.get"; return false; }
            baseRegs[0] = fromI64(
                std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                    .load(std::memory_order_seq_cst));
            return true;
        }
        case HostFuncId::AtomicIntSet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.set"; return false; }
            std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .store(asI64(baseRegs[1]), std::memory_order_seq_cst);
            return true;
        }
        case HostFuncId::AtomicIntAdd: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.add"; return false; }
            const int64_t d = asI64(baseRegs[1]);
            const int64_t prev = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .fetch_add(d, std::memory_order_seq_cst);
            baseRegs[0] = fromI64(prev + d);
            return true;
        }
        case HostFuncId::AtomicIntSub: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.sub"; return false; }
            const int64_t d = asI64(baseRegs[1]);
            const int64_t prev = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .fetch_sub(d, std::memory_order_seq_cst);
            baseRegs[0] = fromI64(prev - d);
            return true;
        }
        case HostFuncId::AtomicIntCas: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicInt.compareAndSet"; return false; }
            int64_t exp = asI64(baseRegs[1]);
            const bool ok = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(heap_.objectSlots(obj)))
                .compare_exchange_strong(exp, asI64(baseRegs[2]), std::memory_order_seq_cst);
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }

        // AtomicBool
        case HostFuncId::AtomicBoolNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool"; return false; }
            std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .store(baseRegs[1] != 0 ? 1u : 0u, std::memory_order_release);
            return true;
        }

        // kinet.io (File, FileReader, FileWriter)
        case HostFuncId::FileNew: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File"; return false; }
            StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
            std::string p(sf.view());
            sf.destroy();
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextIoId++;
            rt_->filePaths.emplace(id, std::move(p));
            heap_.objectSlots(obj)[0] = id;
            return true;
        }
        case HostFuncId::FileFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->filePaths.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::FilePath: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.path"; return false; }
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            storeStr(p);
            return true;
        }
        case HostFuncId::FileExists: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.exists"; return false; }
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::error_code ec;
            storeBool(std::filesystem::exists(p, ec));
            return true;
        }
        case HostFuncId::FileSize: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.size"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::error_code ec;
            const auto sz = std::filesystem::file_size(p, ec);
            if (ec) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("File.size failed: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                baseRegs[0] = fromI64(static_cast<int64_t>(sz));
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileRemove: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.remove"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::error_code ec;
            const bool removed = std::filesystem::remove(p, ec);
            if (ec) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("File.remove failed: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                baseRegs[0] = removed ? 1u : 0u;
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileReadAll: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.readAll"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            std::ifstream ifs(p, std::ios::binary);
            if (!ifs) {
                std::memset(baseRegs, 0, ir::kStringSlots * sizeof(uint64_t));
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open file for reading: " + p));
                baseRegs[ir::kStringSlots] = fromObjPtr(exObj);
            } else {
                std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(content));
                baseRegs[ir::kStringSlots] = 0u;
            }
            return true;
        }
        case HostFuncId::FileWrite:
        case HostFuncId::FileAppend: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.write"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            StringFrame dataSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string data(dataSf.view());
            dataSf.destroy();
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            const auto mode = (static_cast<HostFuncId>(hostId) == HostFuncId::FileAppend)
                ? (std::ios::binary | std::ios::app)
                : (std::ios::binary | std::ios::trunc);
            std::ofstream ofs(p, mode);
            if (!ofs) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open file for writing: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
                baseRegs[0] = ofs.good() ? 1u : 0u;
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileOpenReader: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.openReader"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t rClsIdx = static_cast<uint16_t>(baseRegs[2]);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            auto ifs = std::make_unique<std::ifstream>(p, std::ios::binary);
            if (!ifs->is_open()) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open FileReader: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                ObjectHeader* rObj = (rClsIdx < module.classes.size())
                    ? heap_.allocObject(rClsIdx, module.classes[rClsIdx].totalSlots, HeapColor::Owned, &module) : nullptr;
                if (!rObj) { outError = "OutOfMemoryError in File.openReader"; return false; }
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->fileReaders.emplace(id, std::move(ifs));
                heap_.objectSlots(rObj)[0] = id;
                baseRegs[0] = fromObjPtr(rObj);
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileOpenWriter: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in File.openWriter"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const uint16_t wClsIdx = static_cast<uint16_t>(baseRegs[2]);
            const bool isApp = (baseRegs[3] != 0);
            std::string p;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->filePaths.find(heap_.objectSlots(obj)[0]); it != rt_->filePaths.end()) p = it->second;
            }
            auto ofs = std::make_unique<std::ofstream>(p, isApp ? (std::ios::binary | std::ios::app) : (std::ios::binary | std::ios::trunc));
            if (!ofs->is_open()) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("Cannot open FileWriter: " + p));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                ObjectHeader* wObj = (wClsIdx < module.classes.size())
                    ? heap_.allocObject(wClsIdx, module.classes[wClsIdx].totalSlots, HeapColor::Owned, &module) : nullptr;
                if (!wObj) { outError = "OutOfMemoryError in File.openWriter"; return false; }
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                const uint64_t id = rt_->nextIoId++;
                rt_->fileWriters.emplace(id, std::move(ofs));
                heap_.objectSlots(wObj)[0] = id;
                baseRegs[0] = fromObjPtr(wObj);
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileReaderRead:
        case HostFuncId::FileReaderReadAll: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in FileReader"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            const size_t maxBytes = (static_cast<HostFuncId>(hostId) == HostFuncId::FileReaderRead)
                ? static_cast<size_t>(std::max<int64_t>(0, asI64(baseRegs[2]))) : 0u;
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            auto it = rt_->fileReaders.find(heap_.objectSlots(obj)[0]);
            if (it == rt_->fileReaders.end() || !it->second || !it->second->is_open()) {
                std::memset(baseRegs, 0, ir::kStringSlots * sizeof(uint64_t));
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("FileReader is closed"));
                baseRegs[ir::kStringSlots] = fromObjPtr(exObj);
            } else {
                std::string content;
                if (static_cast<HostFuncId>(hostId) == HostFuncId::FileReaderReadAll) {
                    content.assign(std::istreambuf_iterator<char>(*it->second), std::istreambuf_iterator<char>());
                } else {
                    content.resize(maxBytes);
                    it->second->read(content.data(), static_cast<std::streamsize>(maxBytes));
                    content.resize(static_cast<size_t>(it->second->gcount()));
                }
                StringFrame::storeToSlots(baseRegs, StringFrame::makeFromView(content));
                baseRegs[ir::kStringSlots] = 0u;
            }
            return true;
        }
        case HostFuncId::FileReaderClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->fileReaders.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::FileWriterWrite:
        case HostFuncId::FileWriterAppend: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in FileWriter"; return false; }
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            StringFrame dataSf = StringFrame::loadFromSlots(baseRegs + 2);
            const std::string data(dataSf.view());
            dataSf.destroy();
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            auto it = rt_->fileWriters.find(heap_.objectSlots(obj)[0]);
            if (it == rt_->fileWriters.end() || !it->second || !it->second->is_open()) {
                baseRegs[0] = 0u;
                ObjectHeader* exObj = (exClsIdx < module.classes.size())
                    ? heap_.allocObject(exClsIdx, module.classes[exClsIdx].totalSlots, HeapColor::Safe, &module) : nullptr;
                if (exObj) StringFrame::storeToSlots(heap_.objectSlots(exObj), StringFrame::makeFromView("FileWriter is closed"));
                baseRegs[1] = fromObjPtr(exObj);
            } else {
                it->second->write(data.data(), static_cast<std::streamsize>(data.size()));
                baseRegs[0] = it->second->good() ? 1u : 0u;
                baseRegs[1] = 0u;
            }
            return true;
        }
        case HostFuncId::FileWriterFlush: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->fileWriters.find(heap_.objectSlots(obj)[0]); it != rt_->fileWriters.end() && it->second) {
                    it->second->flush();
                }
            }
            return true;
        }
        case HostFuncId::FileWriterClose: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (obj) {
                const uint64_t id = heap_.objectSlots(obj)[0];
                if (id != 0) {
                    std::lock_guard<std::mutex> lk(rt_->regMutex);
                    rt_->fileWriters.erase(id);
                    heap_.objectSlots(obj)[0] = 0;
                }
            }
            return true;
        }
        case HostFuncId::AtomicBoolGet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool.get"; return false; }
            baseRegs[0] = std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .load(std::memory_order_seq_cst) != 0 ? 1u : 0u;
            return true;
        }
        case HostFuncId::AtomicBoolSet: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool.set"; return false; }
            std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .store(baseRegs[1] != 0 ? 1u : 0u, std::memory_order_seq_cst);
            return true;
        }
        case HostFuncId::AtomicBoolCas: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { outError = "NullPointerException in AtomicBool.compareAndSet"; return false; }
            uint64_t exp = (baseRegs[1] != 0) ? 1u : 0u;
            const bool ok = std::atomic_ref<uint64_t>(heap_.objectSlots(obj)[0])
                .compare_exchange_strong(exp, baseRegs[2] != 0 ? 1u : 0u, std::memory_order_seq_cst);
            baseRegs[0] = ok ? 1u : 0u;
            return true;
        }

        // Shared<T>
        case HostFuncId::SharedNew: {
            auto sb = std::make_shared<ConcurrencyRuntime::SharedBox>();
            sb->elemKind = static_cast<uint8_t>(baseRegs[0]);
            sb->elemSlots = static_cast<uint8_t>(baseRegs[1]);
            sb->data.resize(sb->elemSlots, 0u);
            if (sb->elemKind == 1 && sb->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 2);
                StringFrame::storeToSlots(sb->data.data(), sf.clone());
            } else {
                std::memcpy(sb->data.data(), baseRegs + 2, static_cast<size_t>(sb->elemSlots) * sizeof(uint64_t));
            }
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextHandle++;
            rt_->shareds.emplace(id, std::move(sb));
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::SharedClone:
        case HostFuncId::SharedRetain: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) sb = it->second;
            }
            if (!sb) { outError = "NullPointerException in Shared<T>"; return false; }
            sb->refCount.fetch_add(1u, std::memory_order_relaxed);
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::SharedGet: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) sb = it->second;
            }
            if (!sb) { outError = "NullPointerException in Shared<T>.get"; return false; }
            if (sb->elemKind == 1 && sb->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(sb->data.data());
                StringFrame::storeToSlots(baseRegs, sf.clone());
            } else {
                std::memcpy(baseRegs, sb->data.data(), static_cast<size_t>(sb->elemSlots) * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::SharedRefCount: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) sb = it->second;
            }
            baseRegs[0] = sb ? static_cast<uint64_t>(sb->refCount.load(std::memory_order_acquire)) : 0u;
            return true;
        }
        case HostFuncId::SharedFree: {
            const uint64_t id = baseRegs[0];
            if (id == 0) return true;
            std::shared_ptr<ConcurrencyRuntime::SharedBox> sb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->shareds.find(id); it != rt_->shareds.end()) {
                    sb = it->second;
                    if (sb->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                        rt_->shareds.erase(it);
                    } else {
                        sb.reset();
                    }
                }
            }
            if (sb) {
                ConcurrencyRuntime::destroyBoxPayload(sb->elemKind, sb->elemSlots, sb->data, heap_, module);
            }
            baseRegs[0] = 0;
            return true;
        }

        // Channel<T>
        case HostFuncId::ChannelNew: {
            auto cb = std::make_shared<ConcurrencyRuntime::ChannelBox>();
            cb->elemKind = static_cast<uint8_t>(baseRegs[0]);
            cb->elemSlots = static_cast<uint8_t>(baseRegs[1]);
            std::lock_guard<std::mutex> lk(rt_->regMutex);
            const uint64_t id = rt_->nextHandle++;
            rt_->channels.emplace(id, std::move(cb));
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::ChannelSend: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.send"; return false; }
            std::vector<uint64_t> item(cb->elemSlots, 0u);
            if (cb->elemKind == 1 && cb->elemSlots >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(baseRegs + 1);
                StringFrame::storeToSlots(item.data(), sf.clone());
            } else {
                std::memcpy(item.data(), baseRegs + 1, static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
            }
            {
                std::lock_guard<std::mutex> clk(cb->mtx);
                if (cb->closed) {
                    ConcurrencyRuntime::destroyBoxPayload(cb->elemKind, cb->elemSlots, item, heap_, module);
                    outError = "ChannelClosedException: cannot send to closed channel";
                    return false;
                }
                cb->queue.push_back(std::move(item));
            }
            cb->cv.notify_one();
            return true;
        }
        case HostFuncId::ChannelReceive: {
            const uint64_t id = baseRegs[0];
            const uint16_t exClsIdx = static_cast<uint16_t>(baseRegs[1]);
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.receive"; return false; }
            std::unique_lock<std::mutex> clk(cb->mtx);
            cb->cv.wait(clk, [&] { return !cb->queue.empty() || cb->closed; });
            if (!cb->queue.empty()) {
                auto item = std::move(cb->queue.front());
                cb->queue.pop_front();
                clk.unlock();
                std::memcpy(baseRegs, item.data(), static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
                return true;
            }
            clk.unlock();
            if (outException && exClsIdx != 0xFFFFu && exClsIdx < module.classes.size()) {
                ObjectHeader* exObj = heap_.allocObject(
                    exClsIdx, module.classes[exClsIdx].totalSlots,
                    ctx.isWorker ? HeapColor::Owned : HeapColor::Safe, &module);
                if (exObj && !module.classes[exClsIdx].stringFieldOffsets.empty()) {
                    const uint16_t msgOff = module.classes[exClsIdx].stringFieldOffsets[0];
                    StringFrame::storeToSlots(heap_.objectSlots(exObj) + msgOff,
                                              StringFrame::makeFromView("ChannelClosedException"));
                }
                *outException = exObj;
            }
            outError = "ChannelClosedException";
            return false;
        }
        case HostFuncId::ChannelTryReceive: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.tryReceive"; return false; }
            std::lock_guard<std::mutex> clk(cb->mtx);
            if (!cb->queue.empty()) {
                auto item = std::move(cb->queue.front());
                cb->queue.pop_front();
                std::memcpy(baseRegs, item.data(), static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
            } else {
                std::memset(baseRegs, 0, static_cast<size_t>(cb->elemSlots) * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::ChannelClose: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { outError = "NullPointerException in Channel.close"; return false; }
            {
                std::lock_guard<std::mutex> clk(cb->mtx);
                cb->closed = true;
            }
            cb->cv.notify_all();
            return true;
        }
        case HostFuncId::ChannelIsClosed: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { baseRegs[0] = 1u; return true; }
            std::lock_guard<std::mutex> clk(cb->mtx);
            baseRegs[0] = cb->closed ? 1u : 0u;
            return true;
        }
        case HostFuncId::ChannelSize: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (!cb) { baseRegs[0] = 0u; return true; }
            std::lock_guard<std::mutex> clk(cb->mtx);
            baseRegs[0] = static_cast<uint64_t>(cb->queue.size());
            return true;
        }
        case HostFuncId::ChannelRetain: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) cb = it->second;
            }
            if (cb) cb->refCount.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        case HostFuncId::ChannelFree: {
            const uint64_t id = baseRegs[0];
            if (id == 0) return true;
            std::shared_ptr<ConcurrencyRuntime::ChannelBox> cb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->channels.find(id); it != rt_->channels.end()) {
                    cb = it->second;
                    if (cb->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                        rt_->channels.erase(it);
                    } else {
                        cb.reset();
                    }
                }
            }
            if (cb) {
                std::lock_guard<std::mutex> clk(cb->mtx);
                while (!cb->queue.empty()) {
                    ConcurrencyRuntime::destroyBoxPayload(cb->elemKind, cb->elemSlots, cb->queue.front(), heap_, module);
                    cb->queue.pop_front();
                }
            }
            baseRegs[0] = 0;
            return true;
        }

        // Thread
        case HostFuncId::ThreadStart: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[1]);
            if (!obj) { outError = "NullPointerException in Thread.start"; return false; }
            if (obj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in Thread.start"; return false; }
            const auto& vt = module.classes[obj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Thread.run not implemented";
                return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                auto& slot = rt_->threads[obj];
                if (!slot) slot = std::make_shared<ConcurrencyRuntime::ThreadBox>();
                tb = slot;
            }
            if (tb->started.exchange(true, std::memory_order_acq_rel)) {
                outError = "IllegalStateException: Thread already started";
                return false;
            }
            tb->running.store(true, std::memory_order_release);
            heap_.setMultithreaded(true);
            tb->worker = std::thread([this, &module, fnIdx, obj, tb]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(obj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                (void)runLoop<false>(module, wCtx, nullptr, activeOutput_);
                tb->workerEx = wCtx.thrownExceptionObj;
                tb->workerError = std::move(wCtx.error);
                tb->running.store(false, std::memory_order_release);
            });
            return true;
        }
        case HostFuncId::ThreadSpawnNoGc: {
            ObjectHeader* actionObj = asObjPtr(baseRegs[0]);
            const uint16_t actionRunVslot = static_cast<uint16_t>(baseRegs[1]);
            const bool ownsAction = (baseRegs[2] != 0);
            const uint16_t threadClsIdx = static_cast<uint16_t>(baseRegs[3]);
            if (!actionObj) { outError = "NullPointerException in Thread.spawnNoGc"; return false; }
            if (actionObj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in Thread.spawnNoGc"; return false; }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (actionRunVslot >= vt.size() || vt[actionRunVslot] == 0xFFFFu || vt[actionRunVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Action.run not implemented";
                return false;
            }
            if (threadClsIdx >= module.classes.size()) { outError = "Invalid Thread class index"; return false; }
            const uint16_t fnIdx = vt[actionRunVslot];
            heap_.setMultithreaded(true);
            ObjectHeader* threadObj = heap_.allocObject(threadClsIdx, module.classes[threadClsIdx].totalSlots, HeapColor::Owned, &module);
            if (!threadObj) { outError = "OutOfMemoryError in Thread.spawnNoGc"; return false; }
            auto tb = std::make_shared<ConcurrencyRuntime::ThreadBox>();
            tb->actionObj = actionObj;
            tb->ownsAction = ownsAction;
            tb->started.store(true, std::memory_order_release);
            tb->running.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                rt_->threads.emplace(threadObj, tb);
            }
            tb->worker = std::thread([this, &module, fnIdx, actionObj, tb]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(actionObj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                (void)runLoop<false>(module, wCtx, nullptr, activeOutput_);
                tb->workerEx = wCtx.thrownExceptionObj;
                tb->workerError = std::move(wCtx.error);
                tb->running.store(false, std::memory_order_release);
            });
            baseRegs[0] = fromObjPtr(threadObj);
            return true;
        }
        case HostFuncId::ThreadJoin: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threads.find(obj); it != rt_->threads.end()) tb = it->second;
            }
            if (!tb) return true;
            std::lock_guard<std::mutex> jlk(tb->joinMtx);
            if (tb->worker.joinable()) tb->worker.join();
            tb->joined = true;
            return true;
        }
        case HostFuncId::ThreadIsRunning: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) { baseRegs[0] = 0; return true; }
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threads.find(obj); it != rt_->threads.end()) tb = it->second;
            }
            baseRegs[0] = (tb && tb->running.load(std::memory_order_acquire)) ? 1u : 0u;
            return true;
        }
        case HostFuncId::ThreadYield:
            std::this_thread::yield();
            return true;
        case HostFuncId::ThreadSleep: {
            const int64_t ms = asI64(baseRegs[1]);
            if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            return true;
        }
        case HostFuncId::ThreadFree: {
            ObjectHeader* obj = asObjPtr(baseRegs[0]);
            if (!obj) return true;
            std::shared_ptr<ConcurrencyRuntime::ThreadBox> tb;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->threads.find(obj); it != rt_->threads.end()) {
                    tb = std::move(it->second);
                    rt_->threads.erase(it);
                }
            }
            if (tb) {
                {
                    std::lock_guard<std::mutex> jlk(tb->joinMtx);
                    if (tb->worker.joinable()) tb->worker.join();
                    tb->joined = true;
                }
                if (tb->ownsAction && tb->actionObj &&
                    tb->actionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(tb->actionObj, module);
                    tb->actionObj = nullptr;
                }
                if (tb->workerEx && tb->workerEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(tb->workerEx, module);
                    tb->workerEx = nullptr;
                }
            }
            return true;
        }

        // Tasks.scope & TaskScope.spawn
        case HostFuncId::TasksScopeRun: {
            ObjectHeader* actionObj = asObjPtr(baseRegs[1]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[2]);
            if (!actionObj) { outError = "NullPointerException in Tasks.scope"; return false; }
            if (actionObj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in Tasks.scope"; return false; }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: TaskScopeAction.run not implemented";
                return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            ConcurrencyRuntime::TaskScopeBox scopeBox;

            ExecContext sCtx;
            sCtx.isWorker = true;
            sCtx.stack.assign(kWorkerStackSlots, 0u);
            sCtx.stack[0] = fromObjPtr(actionObj);
            sCtx.stack[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&scopeBox));
            sCtx.frames[sCtx.frameCount++] = CallFrame{
                .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
            };
            const bool scopeOk = runLoop<false>(module, sCtx, nullptr, activeOutput_);

            for (auto& w : scopeBox.workers) {
                if (w.joinable()) w.join();
            }
            for (const auto& [aObj, owns] : scopeBox.ownedActions) {
                if (owns && aObj && aObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(aObj, module);
                }
            }
            if (!scopeOk) {
                if (sCtx.thrownExceptionObj) {
                    if (outException) *outException = sCtx.thrownExceptionObj;
                    outError = std::move(sCtx.error);
                    if (scopeBox.firstEx && scopeBox.firstEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                        (void)heap_.freeOwned(scopeBox.firstEx, module);
                    }
                    return false;
                }
                outError = std::move(sCtx.error);
                return false;
            }
            if (scopeBox.firstEx) {
                if (outException) *outException = scopeBox.firstEx;
                outError = std::move(scopeBox.firstError);
                return false;
            }
            if (!scopeBox.firstError.empty()) {
                outError = std::move(scopeBox.firstError);
                return false;
            }
            return true;
        }
        case HostFuncId::TaskScopeSpawn: {
            auto* scopeBox = reinterpret_cast<ConcurrencyRuntime::TaskScopeBox*>(static_cast<uintptr_t>(baseRegs[0]));
            ObjectHeader* actionObj = asObjPtr(baseRegs[1]);
            const uint16_t runVslot = static_cast<uint16_t>(baseRegs[2]);
            const bool ownsAction = (baseRegs[3] != 0);
            if (!scopeBox || !actionObj) { outError = "NullPointerException in TaskScope.spawn"; return false; }
            if (actionObj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in TaskScope.spawn"; return false; }
            const auto& vt = module.classes[actionObj->classIdx].vtable;
            if (runVslot >= vt.size() || vt[runVslot] == 0xFFFFu || vt[runVslot] >= module.functions.size()) {
                outError = "AbstractMethodError: Action.run not implemented";
                return false;
            }
            const uint16_t fnIdx = vt[runVslot];
            heap_.setMultithreaded(true);
            std::lock_guard<std::mutex> slk(scopeBox->mtx);
            scopeBox->ownedActions.emplace_back(actionObj, ownsAction);
            scopeBox->workers.emplace_back([this, &module, fnIdx, actionObj, scopeBox]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                wCtx.stack[0] = fromObjPtr(actionObj);
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                if (!runLoop<false>(module, wCtx, nullptr, activeOutput_)) {
                    std::lock_guard<std::mutex> elk(scopeBox->mtx);
                    if (scopeBox->firstError.empty() && !scopeBox->firstEx) {
                        scopeBox->firstEx = wCtx.thrownExceptionObj;
                        scopeBox->firstError = std::move(wCtx.error);
                    } else if (wCtx.thrownExceptionObj &&
                               wCtx.thrownExceptionObj->color == static_cast<uint8_t>(HeapColor::Owned)) {
                        (void)heap_.freeOwned(wCtx.thrownExceptionObj, module);
                    }
                }
            });
            return true;
        }

        // async / Incoming<T> / wait
        case HostFuncId::AsyncSpawn: {
            const uint16_t fnOrSlot = static_cast<uint16_t>(baseRegs[0]);
            const bool isVirtual = (baseRegs[1] != 0);
            const uint8_t elemKind = static_cast<uint8_t>(baseRegs[2]);
            const uint8_t elemSlots = static_cast<uint8_t>(baseRegs[3]);
            const uint8_t paramSlots = static_cast<uint8_t>(baseRegs[4]);
            uint16_t fnIdx = fnOrSlot;
            if (isVirtual) {
                ObjectHeader* obj = (paramSlots > 0) ? asObjPtr(baseRegs[5]) : nullptr;
                if (!obj) { outError = "NullPointerException in async call"; return false; }
                if (obj->classIdx >= module.classes.size()) { outError = "InvalidClassIndexError in async call"; return false; }
                const auto& vt = module.classes[obj->classIdx].vtable;
                if (fnOrSlot >= vt.size() || vt[fnOrSlot] == 0xFFFFu || vt[fnOrSlot] >= module.functions.size()) {
                    outError = "AbstractMethodError in async call";
                    return false;
                }
                fnIdx = vt[fnOrSlot];
            }
            if (fnIdx >= module.functions.size()) { outError = "Invalid async function index"; return false; }
            std::vector<uint64_t> initArgs(baseRegs + 5, baseRegs + 5 + paramSlots);
            auto ib = std::make_shared<ConcurrencyRuntime::IncomingBox>();
            ib->elemKind = elemKind;
            ib->elemSlots = elemSlots;
            heap_.setMultithreaded(true);
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                id = rt_->nextHandle++;
                rt_->incomings.emplace(id, ib);
            }
            ib->worker = std::thread([this, &module, fnIdx, initArgs = std::move(initArgs), ib]() {
                ExecContext wCtx;
                wCtx.isWorker = true;
                wCtx.stack.assign(kWorkerStackSlots, 0u);
                const size_t copyCount = std::min(initArgs.size(), wCtx.stack.size());
                if (copyCount > 0) {
                    std::memcpy(wCtx.stack.data(), initArgs.data(), copyCount * sizeof(uint64_t));
                }
                wCtx.frames[wCtx.frameCount++] = CallFrame{
                    .fn = &module.functions[fnIdx], .base = 0, .ip = 0, .arenaBaseDepth = 0
                };
                if (runLoop<false>(module, wCtx, nullptr, activeOutput_)) {
                    ib->resultSlots = std::move(wCtx.returnSlots);
                } else {
                    ib->thrownEx = wCtx.thrownExceptionObj;
                    ib->error = std::move(wCtx.error);
                }
                ib->ready.store(true, std::memory_order_release);
            });
            baseRegs[0] = id;
            return true;
        }
        case HostFuncId::IncomingWait: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (!ib) { outError = "NullPointerException in wait"; return false; }
            {
                std::lock_guard<std::mutex> jlk(ib->joinMtx);
                if (ib->worker.joinable()) ib->worker.join();
                ib->joined = true;
            }
            if (ib->thrownEx) {
                if (outException) {
                    *outException = ib->thrownEx;
                    ib->thrownEx = nullptr;
                }
                outError = std::move(ib->error);
                return false;
            }
            if (!ib->error.empty()) {
                outError = ib->error;
                return false;
            }
            if (ib->elemKind == 1 && ib->resultSlots.size() >= ir::kStringSlots) {
                const StringFrame sf = StringFrame::loadFromSlots(ib->resultSlots.data());
                StringFrame::storeToSlots(baseRegs, sf.clone());
            } else if (!ib->resultSlots.empty()) {
                std::memcpy(baseRegs, ib->resultSlots.data(), ib->resultSlots.size() * sizeof(uint64_t));
            }
            return true;
        }
        case HostFuncId::IncomingIsReady: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            baseRegs[0] = (ib && ib->ready.load(std::memory_order_acquire)) ? 1u : 0u;
            return true;
        }
        case HostFuncId::IncomingRetain: {
            const uint64_t id = baseRegs[0];
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) ib = it->second;
            }
            if (ib) ib->refCount.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        case HostFuncId::IncomingFree: {
            const uint64_t id = baseRegs[0];
            if (id == 0) return true;
            std::shared_ptr<ConcurrencyRuntime::IncomingBox> ib;
            {
                std::lock_guard<std::mutex> lk(rt_->regMutex);
                if (auto it = rt_->incomings.find(id); it != rt_->incomings.end()) {
                    ib = it->second;
                    if (ib->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                        rt_->incomings.erase(it);
                    } else {
                        ib.reset();
                    }
                }
            }
            if (ib) {
                {
                    std::lock_guard<std::mutex> jlk(ib->joinMtx);
                    if (ib->worker.joinable()) ib->worker.join();
                    ib->joined = true;
                }
                ConcurrencyRuntime::destroyBoxPayload(ib->elemKind, ib->elemSlots, ib->resultSlots, heap_, module);
                if (ib->thrownEx && ib->thrownEx->color == static_cast<uint8_t>(HeapColor::Owned)) {
                    (void)heap_.freeOwned(ib->thrownEx, module);
                    ib->thrownEx = nullptr;
                }
            }
            baseRegs[0] = 0;
            return true;
        }

        default:
            outError = "Unsupported runtime host function ID: " + std::to_string(hostId);
            return false;
    }
}

} // namespace kinet::vm
