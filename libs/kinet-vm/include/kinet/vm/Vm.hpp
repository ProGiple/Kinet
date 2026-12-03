#pragma once

#include "kinet/ir/Bytecode.hpp"
#include "kinet/vm/Heap.hpp"
#include "kinet/vm/StringFrame.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::vm {

struct VmConfig {
    bool debugTrace = false;
    bool skipValidation = false;
    std::ostream* traceOut = nullptr;
    std::function<void(VmHeap&, const ir::BytecodeModule&, uint64_t* regs)> initRegs{};
};

struct VmResult {
    bool ok = true;
    std::string error{};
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
    static constexpr size_t kMaxCallDepth = 1024;

    using HostCallHandler = std::function<bool(uint16_t hostId, uint64_t* baseRegs, VmHeap& heap, std::string& outError)>;

    VirtualMachine();

    VirtualMachine(const VirtualMachine&) = delete;
    VirtualMachine& operator=(const VirtualMachine&) = delete;

    void setHostHandler(HostCallHandler handler) noexcept {
        hostHandler_ = std::move(handler);
    }

    const std::vector<uint64_t>& globals() const noexcept { return globals_; }

    VmResult execute(const ir::BytecodeModule& module,
                     std::string_view entryFunc,
                     const VmConfig& config = {});

    static bool validateModule(const ir::BytecodeModule& module, std::string& outError);

private:
    struct CallFrame {
        const ir::FunctionChunk* fn = nullptr;
        uint32_t base = 0;
        size_t ip = 0;
        size_t arenaBaseDepth = 0;
    };

    template <bool DebugTrace>
    VmResult executeImpl(const ir::BytecodeModule& module,
                         std::string_view entryFunc,
                         const VmConfig& config);

    void scanGcRoots(const ir::BytecodeModule& module,
                     const std::function<void(ObjectHeader*)>& markRoot,
                     ObjectHeader* activeException) noexcept;
    bool handleRuntimeHostCall(const ir::BytecodeModule& module,
                               uint16_t hostId,
                               uint64_t* baseRegs,
                               std::string& outError);

    std::vector<uint64_t> stack_;
    std::vector<uint64_t> globals_;
    std::array<CallFrame, kMaxCallDepth> frames_{};
    size_t frameCount_ = 0;
    VmHeap heap_;
    HostCallHandler hostHandler_{};
    std::vector<ir::ReflectTypeEntry> dynReflectTypes_{};
};

} // namespace kinet::vm
