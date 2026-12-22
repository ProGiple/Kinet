#pragma once

#include "kinet/core/Target.hpp"
#include "kinet/core/KarArchive.hpp"
#include "kinet/ir/Bytecode.hpp"
#include "kinet/vm/Heap.hpp"
#include "kinet/vm/StringFrame.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::vm {

struct VmConfig {
    bool debugTrace = false;
    bool skipValidation = false;
    std::ostream* traceOut = nullptr;
    std::ostream* stdoutStream = nullptr;
    std::istream* stdinStream = nullptr;
    std::vector<std::string> programArgs{};
    size_t initialGcThreshold = 64;
    core::TargetSpec target = core::TargetSpec::host();
    std::function<void(VmHeap&, const ir::BytecodeModule&, uint64_t* regs)> initRegs{};
};

struct VmResult {
    bool ok = true;
    std::string error{};
    std::string hint{};
    std::vector<uint64_t> returnSlots{};
    std::vector<std::string> output{};
    std::vector<std::string> stackTrace{};
    size_t liveOwnedAfterRun = 0;
    size_t liveGcAfterRun = 0;
    size_t totalOwnedAllocs = 0;
    size_t totalGcAllocs = 0;
    size_t totalArenaAllocs = 0;
    size_t arenaChunksAllocated = 0;
    size_t arenaChunkReuses = 0;
    size_t slabAllocs = 0;
    size_t gcCycles = 0;
    size_t gcObjectsCollected = 0;
    uint64_t instructionsExecuted = 0;
};

class VirtualMachine {
public:
    static constexpr size_t kStackSlots = 65536;
    static constexpr size_t kWorkerStackSlots = 16384;
    static constexpr size_t kMaxCallDepth = 1024;

    using HostCallHandler = std::function<bool(uint16_t hostId, uint64_t* baseRegs, VmHeap& heap, std::string& outError)>;

    VirtualMachine();
    ~VirtualMachine();

    VirtualMachine(const VirtualMachine&) = delete;
    VirtualMachine& operator=(const VirtualMachine&) = delete;

    void setHostHandler(HostCallHandler handler) noexcept {
        hostHandler_ = std::move(handler);
    }
    HostCallHandler takeHostHandler() noexcept {
        return std::exchange(hostHandler_, HostCallHandler{});
    }

    const std::vector<uint64_t>& globals() const noexcept { return globals_; }

    VmResult execute(const ir::BytecodeModule& module,
                     std::string_view entryFunc,
                     const VmConfig& config = {});

    static bool validateModule(const ir::BytecodeModule& module, std::string& outError);

    struct ConcurrencyRuntime;

private:
    struct CallFrame {
        const ir::FunctionChunk* fn = nullptr;
        uint16_t fnIdx = 0;
        uint32_t base = 0;
        size_t ip = 0;
        size_t arenaBaseDepth = 0;
    };

    struct ExecContext {
        std::vector<uint64_t> stack{};
        std::array<CallFrame, kMaxCallDepth> frames{};
        size_t frameCount = 0;
        VmHeap::ArenaState arena{};
        ObjectHeader* activeException = nullptr;
        bool isWorker = false;
        bool runningInit = false;
        size_t bootstrapNext = 0;
        const ir::FunctionChunk* entryFn = nullptr;
        bool ok = true;
        std::string error{};
        std::string errorHint{};
        std::vector<uint64_t> returnSlots{};
        std::vector<std::string> stackTrace{};
        std::string throwFnName{};
        uint32_t throwLine = 0;
        uint64_t opCount = 0;
        ObjectHeader* thrownExceptionObj = nullptr;
    };

    template <bool DebugTrace>
    VmResult executeImpl(const ir::BytecodeModule& module,
                         std::string_view entryFunc,
                         const VmConfig& config);

    template <bool DebugTrace>
    bool runLoop(ir::BytecodeModule& module,
                 ExecContext& ctx,
                 const VmConfig* config,
                 std::vector<std::string>* outOutput);

    void scanGcRoots(const ir::BytecodeModule& module,
                     const ExecContext& ctx,
                     const std::function<void(ObjectHeader*)>& markRoot) noexcept;
    const ir::ReflectTypeEntry* resolveReflectType(const ir::BytecodeModule& module, uint64_t handle) const noexcept;
    const ir::ReflectFieldEntry* resolveReflectField(const ir::BytecodeModule& module, uint64_t handle) const noexcept;
    const ir::ReflectMethodEntry* resolveReflectMethod(const ir::BytecodeModule& module, uint64_t handle) const noexcept;
    const ir::ReflectParamEntry* resolveReflectParam(const ir::BytecodeModule& module, uint64_t handle) const noexcept;
    const std::vector<ir::ReflectMarkEntry>* resolveTargetMarks(const ir::BytecodeModule& module, uint64_t handle) const noexcept;
    uint64_t materializeMarkObject(const ir::BytecodeModule& module, const ir::ReflectMarkEntry& rme);
    void setupBootstrapFrame(const ir::BytecodeModule& module, ExecContext& ctx, size_t bootIdx);
    bool linkDynamicModule(ir::BytecodeModule& host,
                           const ir::BytecodeModule& plugin,
                           std::vector<std::string>& outLoadedClasses,
                           std::string& outError);
    bool handleRuntimeHostCall(ir::BytecodeModule& module,
                               ExecContext& ctx,
                               uint16_t hostId,
                               uint64_t* baseRegs,
                               std::string& outError,
                               ObjectHeader** outException = nullptr);

    struct PrototypeEntry {
        ObjectHeader* handlerObj = nullptr;
        uint32_t targetTypeIdx = 0; // 1-based reflectTypes index
        uint16_t invokeFnIdx = 0xFFFFu;
    };

    ExecContext mainCtx_{};
    std::vector<uint64_t> globals_;
    VmHeap heap_;
    HostCallHandler hostHandler_{};
    std::vector<ir::ReflectTypeEntry> dynReflectTypes_{};
    std::unordered_map<ObjectHeader*, PrototypeEntry> prototypeHandlers_{};
    std::unique_ptr<ConcurrencyRuntime> rt_{};
    std::unordered_map<std::string, void*> dlHandles_{};
    std::unordered_map<int64_t, core::KarArchive> karHandles_{};
    int64_t nextKarHandle_ = 1;
    std::vector<std::string>* activeOutput_ = nullptr;
    const VmConfig* activeConfig_ = nullptr;
    std::istream* activeInput_ = nullptr;
    std::mutex outputMutex_{};
    mutable std::mutex activeCtxMutex_{};
    std::vector<const ExecContext*> activeCtxs_{};
};

}
