#pragma once

#include "kinet/ir/Bytecode.hpp"
#include "kinet/vm/StringFrame.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kinet::vm {

enum class HeapKind : uint8_t {
    Object = 0,
    Array  = 1
};

enum class HeapColor : uint8_t {
    Safe  = 0,
    Owned = 1,
    Arena = 2
};

enum class GcMarkColor : uint8_t {
    White = 0,
    Gray  = 1,
    Black = 2
};

inline constexpr uint8_t kHdrFlagStringElem = 0x02u;
inline constexpr uint8_t kHdrFlagRefElem    = 0x04u;
inline constexpr uint8_t kHdrGcColorMask    = 0x18u;
inline constexpr uint8_t kHdrGcColorShift   = 3u;
inline constexpr uint8_t kHdrFlagFreed      = 0x20u;
inline constexpr uint8_t kSlabClassNone     = 0xFFu;
inline constexpr uint32_t kStringTypeId     = 13u;

struct alignas(8) ObjectHeader {
    uint32_t classIdx   = 0;
    uint16_t phaseState = 0;
    uint8_t  kind       = 0;
    uint8_t  color      = 0;
    uint8_t  flags      = 0;
    uint8_t  slabClass  = kSlabClassNone;
    ObjectHeader* prev  = nullptr;
    ObjectHeader* next  = nullptr;

    GcMarkColor gcColor() const noexcept {
        return static_cast<GcMarkColor>((flags & kHdrGcColorMask) >> kHdrGcColorShift);
    }

    void setGcColor(GcMarkColor c) noexcept {
        flags = static_cast<uint8_t>((flags & ~kHdrGcColorMask) |
                                     ((static_cast<uint8_t>(c) << kHdrGcColorShift) & kHdrGcColorMask));
    }
};

static_assert(sizeof(ObjectHeader) == 32, "ObjectHeader must be 32 bytes (8-byte aligned)");

struct alignas(8) ArrayHeader {
    ObjectHeader header{};
    uint64_t length    = 0;
    uint64_t elemSlots = 1;
};

static_assert(sizeof(ArrayHeader) == 48, "ArrayHeader must be 48 bytes (8-byte aligned)");

enum class GcPhase : uint8_t {
    Idle  = 0,
    Mark  = 1,
    Sweep = 2
};

class SlabAllocator {
public:
    static constexpr size_t kNumClasses = 6;
    static constexpr std::array<size_t, kNumClasses> kClassSizes = {48, 64, 96, 128, 192, 256};
    static constexpr size_t kPageBytes = 16384;

    ~SlabAllocator() { releaseAllPages(); }

    static uint8_t classForBytes(size_t bytes) noexcept {
        for (uint8_t i = 0; i < kNumClasses; ++i) {
            if (bytes <= kClassSizes[i]) return i;
        }
        return kSlabClassNone;
    }

    void* alloc(size_t bytes, uint8_t& outClass) {
        outClass = classForBytes(bytes);
        if (outClass == kSlabClassNone) {
            ++osAllocs_;
            return std::calloc(1, bytes);
        }
        void* slot = freeLists_[outClass];
        if (!slot) {
            if (!refillClass(outClass)) return nullptr;
            slot = freeLists_[outClass];
        }
        freeLists_[outClass] = *reinterpret_cast<void**>(slot);
        std::memset(slot, 0, bytes);
        ++slabAllocs_;
        return slot;
    }

    void dealloc(void* ptr, uint8_t slabClass) noexcept {
        if (!ptr) return;
        if (slabClass >= kNumClasses) {
            std::free(ptr);
            return;
        }
        *reinterpret_cast<void**>(ptr) = freeLists_[slabClass];
        freeLists_[slabClass] = ptr;
    }

    void releaseAllPages() noexcept {
        for (void* page : pages_) {
            std::free(page);
        }
        pages_.clear();
        freeLists_.fill(nullptr);
        slabAllocs_ = 0;
        osAllocs_ = 0;
    }

    size_t slabAllocs() const noexcept { return slabAllocs_; }
    size_t osAllocs() const noexcept { return osAllocs_; }
    size_t pageCount() const noexcept { return pages_.size(); }

private:
    bool refillClass(uint8_t cls) {
        const size_t stride = kClassSizes[cls];
        const size_t count = kPageBytes / stride;
        auto* page = static_cast<uint8_t*>(std::malloc(kPageBytes));
        if (!page) return false;
        pages_.push_back(page);

        void* head = freeLists_[cls];
        for (size_t i = count; i > 0; --i) {
            void* slot = page + (i - 1) * stride;
            *reinterpret_cast<void**>(slot) = head;
            head = slot;
        }
        freeLists_[cls] = head;
        return true;
    }

    std::array<void*, kNumClasses> freeLists_{};
    std::vector<void*> pages_{};
    size_t slabAllocs_ = 0;
    size_t osAllocs_ = 0;
};

class VmHeap {
public:
    static constexpr size_t kMinGcThreshold  = 64;
    static constexpr size_t kMarkBudget      = 64;
    static constexpr size_t kSweepBudget     = 64;
    static constexpr size_t kMaxPooledChunks = 16;

    using RootScanFn = std::function<void(const std::function<void(ObjectHeader*)>&)>;

    struct ArenaChunk {
        uint8_t* memory = nullptr;
        size_t capacity = 0;
        size_t offset = 0;
        ArenaChunk* next = nullptr;
    };

    struct ArenaScope {
        size_t defaultChunkSize = 0;
        ArenaChunk* head = nullptr;
        std::vector<ObjectHeader*> stringTracked{};
    };

    struct ArenaState {
        std::vector<ArenaScope> arenas{};
        std::vector<ArenaChunk*> chunkPool{};
        size_t totalArenaAllocs = 0;
        size_t arenaChunksAllocated = 0;
        size_t arenaChunkReuses = 0;

        ~ArenaState() { releaseAll(nullptr); }

        void releaseAll(const ir::BytecodeModule* mod) {
            while (!arenas.empty()) {
                if (mod) {
                    exitArena(*mod);
                } else {
                    ArenaScope scope = std::move(arenas.back());
                    arenas.pop_back();
                    ArenaChunk* cur = scope.head;
                    while (cur) {
                        ArenaChunk* next = cur->next;
                        std::free(cur->memory);
                        delete cur;
                        cur = next;
                    }
                }
            }
            for (ArenaChunk* c : chunkPool) {
                std::free(c->memory);
                delete c;
            }
            chunkPool.clear();
        }

        ArenaChunk* acquireChunk(size_t minCapacity) {
            for (size_t i = 0; i < chunkPool.size(); ++i) {
                if (chunkPool[i]->capacity >= minCapacity) {
                    ArenaChunk* c = chunkPool[i];
                    chunkPool[i] = chunkPool.back();
                    chunkPool.pop_back();
                    c->offset = 0;
                    c->next = nullptr;
                    ++arenaChunkReuses;
                    return c;
                }
            }
            auto* mem = static_cast<uint8_t*>(std::malloc(minCapacity));
            if (!mem) return nullptr;
            ++arenaChunksAllocated;
            return new ArenaChunk{.memory = mem, .capacity = minCapacity, .offset = 0, .next = nullptr};
        }

        void recycleChunk(ArenaChunk* chunk) noexcept {
            if (!chunk) return;
            if (chunkPool.size() < kMaxPooledChunks) {
                chunk->offset = 0;
                chunk->next = nullptr;
                chunkPool.push_back(chunk);
            } else {
                std::free(chunk->memory);
                delete chunk;
            }
        }

        void* alloc(size_t bytes) {
            if (bytes > std::numeric_limits<size_t>::max() - 7u) return nullptr;
            const size_t aligned = (bytes + 7u) & ~size_t(7u);
            ArenaScope& scope = arenas.back();
            if (scope.head && scope.head->offset <= scope.head->capacity &&
                aligned <= scope.head->capacity - scope.head->offset) {
                void* ptr = scope.head->memory + scope.head->offset;
                scope.head->offset += aligned;
                return ptr;
            }
            const size_t doubled = (aligned <= std::numeric_limits<size_t>::max() / 2) ? (aligned * 2) : aligned;
            const size_t newCap = std::max(scope.defaultChunkSize, doubled);
            ArenaChunk* chunk = acquireChunk(newCap);
            if (!chunk) return nullptr;
            chunk->next = scope.head;
            scope.head = chunk;
            chunk->offset = aligned;
            return chunk->memory;
        }

        void enterArena(size_t initialBytes) {
            const size_t cap = std::max<size_t>(64, (initialBytes + 7u) & ~size_t(7u));
            ArenaChunk* chunk = acquireChunk(cap);
            ArenaScope scope;
            scope.defaultChunkSize = cap;
            scope.head = chunk;
            arenas.push_back(std::move(scope));
        }

        void exitArena(const ir::BytecodeModule& mod) {
            if (arenas.empty()) return;
            ArenaScope scope = std::move(arenas.back());
            arenas.pop_back();
            for (ObjectHeader* hdr : scope.stringTracked) {
                destroyPayloadStatic(hdr, mod);
            }
            ArenaChunk* cur = scope.head;
            while (cur) {
                ArenaChunk* next = cur->next;
                recycleChunk(cur);
                cur = next;
            }
        }

        void exitArenasDownTo(size_t targetDepth, const ir::BytecodeModule& mod) {
            while (arenas.size() > targetDepth) exitArena(mod);
        }

        bool containsPtr(const void* p) const noexcept {
            const auto addr = reinterpret_cast<uintptr_t>(p);
            for (const auto& scope : arenas) {
                for (const ArenaChunk* c = scope.head; c != nullptr; c = c->next) {
                    const auto base = reinterpret_cast<uintptr_t>(c->memory);
                    if (addr >= base && addr < base + c->offset) return true;
                }
            }
            return false;
        }
    };

    VmHeap() = default;
    ~VmHeap() { releaseAll(); }

    VmHeap(const VmHeap&) = delete;
    VmHeap& operator=(const VmHeap&) = delete;

    void setMultithreaded(bool enabled) noexcept {
        multithreaded_.store(enabled, std::memory_order_release);
    }

    bool isMultithreaded() const noexcept {
        return multithreaded_.load(std::memory_order_relaxed);
    }

    void reset() {
        releaseAll();
        multithreaded_.store(false, std::memory_order_relaxed);
        totalGcAllocs_ = 0;
        totalOwnedAllocs_ = 0;
        mainArena_.totalArenaAllocs = 0;
        mainArena_.arenaChunksAllocated = 0;
        mainArena_.arenaChunkReuses = 0;
        gcCycles_ = 0;
        gcObjectsCollected_ = 0;
        gcPhase_ = GcPhase::Idle;
        gcThreshold_ = kMinGcThreshold;
        grayStack_.clear();
        sweepCursor_ = nullptr;
    }

    void setInitialGcThreshold(size_t t) noexcept {
        gcThreshold_ = std::max<size_t>(16, t);
    }

    static uint64_t* objectSlots(ObjectHeader* hdr) noexcept {
        return reinterpret_cast<uint64_t*>(hdr + 1);
    }

    static uint64_t* arrayData(ArrayHeader* arr) noexcept {
        return reinterpret_cast<uint64_t*>(arr + 1);
    }

    void enterArena(size_t initialBytes, ArenaState* arena = nullptr) {
        (arena ? *arena : mainArena_).enterArena(initialBytes);
    }

    size_t arenaDepth(const ArenaState* arena = nullptr) const noexcept {
        return (arena ? *arena : mainArena_).arenas.size();
    }

    void exitArenasDownTo(size_t targetDepth, const ir::BytecodeModule& mod, ArenaState* arena = nullptr) {
        (arena ? *arena : mainArena_).exitArenasDownTo(targetDepth, mod);
    }

    void exitArena(const ir::BytecodeModule& mod, ArenaState* arena = nullptr) {
        (arena ? *arena : mainArena_).exitArena(mod);
    }

    ObjectHeader* allocObject(uint16_t classIdx,
                              uint16_t totalSlots,
                              HeapColor color,
                              const ir::BytecodeModule* mod = nullptr,
                              ArenaState* arena = nullptr) {
        ArenaState& aState = arena ? *arena : mainArena_;
        if (color == HeapColor::Arena && !aState.arenas.empty()) {
            const size_t bytes = sizeof(ObjectHeader) + static_cast<size_t>(totalSlots) * sizeof(uint64_t);
            auto* raw = static_cast<ObjectHeader*>(aState.alloc(bytes));
            if (!raw) return nullptr;
            std::memset(static_cast<void*>(raw), 0, bytes);
            raw->classIdx  = classIdx;
            raw->kind      = static_cast<uint8_t>(HeapKind::Object);
            raw->color     = static_cast<uint8_t>(HeapColor::Arena);
            raw->slabClass = kSlabClassNone;
            if (mod && classIdx < mod->classes.size() && !mod->classes[classIdx].stringFieldOffsets.empty()) {
                aState.arenas.back().stringTracked.push_back(raw);
            }
            ++aState.totalArenaAllocs;
            return raw;
        }
        if (color == HeapColor::Arena) color = HeapColor::Owned;

        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            return allocObjectSlabUnlocked(classIdx, totalSlots, color);
        }
        return allocObjectSlabUnlocked(classIdx, totalSlots, color);
    }

    ArrayHeader* allocArray(uint64_t length,
                            uint64_t elemSlots,
                            bool isStringElem,
                            HeapColor color,
                            bool isRefElem = false,
                            ArenaState* arena = nullptr) {
        if (elemSlots == 0) return nullptr;
        const size_t maxSlots = (std::numeric_limits<size_t>::max() - sizeof(ArrayHeader)) / sizeof(uint64_t);
        if (length > maxSlots / elemSlots) return nullptr;

        const size_t bytes = sizeof(ArrayHeader) + static_cast<size_t>(length * elemSlots) * sizeof(uint64_t);
        const uint8_t elemFlags = static_cast<uint8_t>(
            (isStringElem ? kHdrFlagStringElem : 0u) |
            (isRefElem ? kHdrFlagRefElem : 0u));

        ArenaState& aState = arena ? *arena : mainArena_;
        if (color == HeapColor::Arena && !aState.arenas.empty()) {
            auto* raw = static_cast<ArrayHeader*>(aState.alloc(bytes));
            if (!raw) return nullptr;
            std::memset(static_cast<void*>(raw), 0, bytes);
            raw->header.kind      = static_cast<uint8_t>(HeapKind::Array);
            raw->header.color     = static_cast<uint8_t>(HeapColor::Arena);
            raw->header.flags     = elemFlags;
            raw->header.slabClass = kSlabClassNone;
            raw->length           = length;
            raw->elemSlots        = elemSlots;
            if (isStringElem) aState.arenas.back().stringTracked.push_back(&raw->header);
            ++aState.totalArenaAllocs;
            return raw;
        }
        if (color == HeapColor::Arena) color = HeapColor::Owned;

        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            return allocArraySlabUnlocked(length, elemSlots, bytes, elemFlags, color);
        }
        return allocArraySlabUnlocked(length, elemSlots, bytes, elemFlags, color);
    }

    inline bool isMarking() const noexcept {
        return gcPhase_.load(std::memory_order_relaxed) == GcPhase::Mark;
    }

    inline bool needsGcStep() const noexcept {
        return gcPhase_.load(std::memory_order_relaxed) != GcPhase::Idle ||
               liveGcCount_ >= gcThreshold_;
    }

    inline void writeBarrier(ObjectHeader* container, ObjectHeader* newChild, ObjectHeader* oldChild = nullptr) noexcept {
        if (gcPhase_.load(std::memory_order_relaxed) != GcPhase::Mark) [[likely]] return;
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            if (gcPhase_.load(std::memory_order_relaxed) != GcPhase::Mark) return;
            writeBarrierUnlocked(container, newChild, oldChild);
            return;
        }
        writeBarrierUnlocked(container, newChild, oldChild);
    }

    void gcStep(const ir::BytecodeModule& mod, const RootScanFn& scanRoots) {
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            gcStepUnlocked(mod, scanRoots);
            return;
        }
        gcStepUnlocked(mod, scanRoots);
    }

    void collectFull(const ir::BytecodeModule& mod, const RootScanFn& scanRoots) {
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            collectFullUnlocked(mod, scanRoots);
            return;
        }
        collectFullUnlocked(mod, scanRoots);
    }

    bool freeOwned(ObjectHeader* hdr, const ir::BytecodeModule& mod) {
        if (!hdr) return true;
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            return freeOwnedUnlocked(hdr, mod);
        }
        return freeOwnedUnlocked(hdr, mod);
    }

    void shadeChildrenOnCopy(ObjectHeader* dst, const ir::BytecodeModule& mod) noexcept {
        if (!dst || gcPhase_.load(std::memory_order_relaxed) != GcPhase::Mark) return;
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            if (gcPhase_.load(std::memory_order_relaxed) != GcPhase::Mark) return;
            shadeChildrenOnCopyUnlocked(dst, mod);
            return;
        }
        shadeChildrenOnCopyUnlocked(dst, mod);
    }

    ObjectHeader* promoteArenaObject(ObjectHeader* src, HeapColor targetCol, const ir::BytecodeModule& mod) {
        if (!src) return nullptr;
        if (src->color != static_cast<uint8_t>(HeapColor::Arena)) return src;
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            return promoteArenaObjectUnlocked(src, targetCol, mod);
        }
        return promoteArenaObjectUnlocked(src, targetCol, mod);
    }

    void releaseAll(const ir::BytecodeModule* mod = nullptr) {
        std::lock_guard<std::mutex> lk(heapMutex_);
        mainArena_.releaseAll(mod);

        ObjectHeader* cur = gcHead_;
        while (cur) {
            ObjectHeader* next = cur->next;
            const uint8_t sCls = cur->slabClass;
            if (mod) destroyPayloadStatic(cur, *mod);
            if (sCls == kSlabClassNone) std::free(cur);
            cur = next;
        }
        gcHead_ = nullptr;
        liveGcCount_ = 0;

        cur = ownedHead_;
        while (cur) {
            ObjectHeader* next = cur->next;
            const uint8_t sCls = cur->slabClass;
            if (mod) destroyPayloadStatic(cur, *mod);
            if (sCls == kSlabClassNone) std::free(cur);
            cur = next;
        }
        ownedHead_ = nullptr;
        liveOwnedCount_ = 0;
        slab_.releaseAllPages();
        grayStack_.clear();
        sweepCursor_ = nullptr;
        gcPhase_ = GcPhase::Idle;
    }

    size_t liveOwnedCount() const noexcept {
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            return liveOwnedCount_;
        }
        return liveOwnedCount_;
    }
    size_t liveGcCount() const noexcept { return liveGcCount_; }
    size_t totalGcAllocs() const noexcept { return totalGcAllocs_; }
    size_t totalOwnedAllocs() const noexcept { return totalOwnedAllocs_; }
    size_t totalArenaAllocs() const noexcept { return mainArena_.totalArenaAllocs; }
    size_t arenaChunksAllocated() const noexcept { return mainArena_.arenaChunksAllocated; }
    size_t arenaChunkReuses() const noexcept { return mainArena_.arenaChunkReuses; }
    size_t slabAllocs() const noexcept { return slab_.slabAllocs(); }
    size_t slabPages() const noexcept { return slab_.pageCount(); }
    size_t gcCycles() const noexcept { return gcCycles_; }
    size_t gcObjectsCollected() const noexcept { return gcObjectsCollected_; }

private:
    ObjectHeader* allocObjectSlabUnlocked(uint16_t classIdx, uint16_t totalSlots, HeapColor color) {
        const size_t bytes = sizeof(ObjectHeader) + static_cast<size_t>(totalSlots) * sizeof(uint64_t);
        uint8_t slabCls = kSlabClassNone;
        auto* raw = static_cast<ObjectHeader*>(slab_.alloc(bytes, slabCls));
        if (!raw) return nullptr;
        raw->classIdx  = classIdx;
        raw->kind      = static_cast<uint8_t>(HeapKind::Object);
        raw->color     = static_cast<uint8_t>(color);
        raw->flags     = 0;
        raw->slabClass = slabCls;
        if (color == HeapColor::Safe) {
            if (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Mark) raw->setGcColor(GcMarkColor::Black);
            linkNode(gcHead_, raw);
            ++liveGcCount_;
            ++totalGcAllocs_;
        } else {
            if (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Mark) raw->setGcColor(GcMarkColor::Black);
            linkNode(ownedHead_, raw);
            ++liveOwnedCount_;
            ++totalOwnedAllocs_;
        }
        return raw;
    }

    ArrayHeader* allocArraySlabUnlocked(uint64_t length, uint64_t elemSlots, size_t bytes, uint8_t elemFlags, HeapColor color) {
        uint8_t slabCls = kSlabClassNone;
        auto* raw = static_cast<ArrayHeader*>(slab_.alloc(bytes, slabCls));
        if (!raw) return nullptr;
        raw->header.kind      = static_cast<uint8_t>(HeapKind::Array);
        raw->header.color     = static_cast<uint8_t>(color);
        raw->header.flags     = elemFlags;
        raw->header.slabClass = slabCls;
        raw->length           = length;
        raw->elemSlots        = elemSlots;
        if (color == HeapColor::Safe) {
            if (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Mark) raw->header.setGcColor(GcMarkColor::Black);
            linkNode(gcHead_, &raw->header);
            ++liveGcCount_;
            ++totalGcAllocs_;
        } else {
            if (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Mark) raw->header.setGcColor(GcMarkColor::Black);
            linkNode(ownedHead_, &raw->header);
            ++liveOwnedCount_;
            ++totalOwnedAllocs_;
        }
        return raw;
    }

    void writeBarrierUnlocked(ObjectHeader* container, ObjectHeader* newChild, ObjectHeader* oldChild) noexcept {
        if (oldChild && oldChild->color == static_cast<uint8_t>(HeapColor::Safe) &&
            oldChild->gcColor() == GcMarkColor::White) {
            shadeGray(oldChild);
        }
        if (container && container->gcColor() == GcMarkColor::Black &&
            newChild &&
            (newChild->color == static_cast<uint8_t>(HeapColor::Safe) || newChild->color == static_cast<uint8_t>(HeapColor::Owned)) &&
            newChild->gcColor() == GcMarkColor::White) {
            shadeGray(newChild);
        }
    }

    void shadeChildrenOnCopyUnlocked(ObjectHeader* dst, const ir::BytecodeModule& mod) noexcept {
        if (!dst || dst->color != static_cast<uint8_t>(HeapColor::Safe)) return;
        if (dst->kind == static_cast<uint8_t>(HeapKind::Object)) {
            if (dst->classIdx < mod.classes.size()) {
                uint64_t* slots = objectSlots(dst);
                const auto& meta = mod.classes[dst->classIdx];
                for (const uint16_t off : meta.refFieldOffsets) {
                    auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(slots[off]));
                    if (child) shadeGray(child);
                }
                for (const auto& uf : meta.unionFieldSlots) {
                    const uint32_t tag = static_cast<uint32_t>(slots[uf.tagOffset]);
                    if (std::find(uf.refTags.begin(), uf.refTags.end(), tag) != uf.refTags.end()) {
                        auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(slots[uf.tagOffset + 1]));
                        if (child) shadeGray(child);
                    }
                }
            }
        } else if ((dst->flags & kHdrFlagRefElem) != 0) {
            auto* arr = reinterpret_cast<ArrayHeader*>(dst);
            uint64_t* data = arrayData(arr);
            for (uint64_t i = 0; i < arr->length; ++i) {
                auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(data[i * arr->elemSlots]));
                if (child) shadeGray(child);
            }
        }
    }

    bool freeOwnedUnlocked(ObjectHeader* hdr, const ir::BytecodeModule& mod) {
        if (!hdr) return true;
        if (!isLiveObjectPtrUnlocked(hdr)) return false;
        if ((hdr->flags & kHdrFlagFreed) != 0) return false;
        if (hdr->color == static_cast<uint8_t>(HeapColor::Safe)) return false;
        if (hdr->color == static_cast<uint8_t>(HeapColor::Arena)) return true;
        hdr->flags |= kHdrFlagFreed;
        unlinkNode(ownedHead_, hdr);
        --liveOwnedCount_;
        const uint8_t sCls = hdr->slabClass;
        destroyPayloadStatic(hdr, mod);
        slab_.dealloc(hdr, sCls);
        return true;
    }

    void gcStepUnlocked(const ir::BytecodeModule& mod, const RootScanFn& scanRoots) {
        const GcPhase ph = gcPhase_.load(std::memory_order_relaxed);
        if (ph == GcPhase::Idle) {
            if (liveGcCount_ < gcThreshold_) return;
            beginMark(scanRoots);
        }
        const GcPhase cur = gcPhase_.load(std::memory_order_relaxed);
        if (cur == GcPhase::Mark) {
            markStep(mod, kMarkBudget);
        } else if (cur == GcPhase::Sweep) {
            sweepStep(mod, kSweepBudget);
        }
    }

    void collectFullUnlocked(const ir::BytecodeModule& mod, const RootScanFn& scanRoots) {
        if (gcHead_ == nullptr && gcPhase_.load(std::memory_order_relaxed) == GcPhase::Idle) return;
        if (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Sweep) {
            while (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Sweep) sweepStep(mod, std::numeric_limits<size_t>::max());
            if (gcHead_ == nullptr) return;
        }
        if (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Idle) beginMark(scanRoots);
        while (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Mark) markStep(mod, std::numeric_limits<size_t>::max());
        while (gcPhase_.load(std::memory_order_relaxed) == GcPhase::Sweep) sweepStep(mod, std::numeric_limits<size_t>::max());
    }

    ObjectHeader* promoteArenaObjectUnlocked(ObjectHeader* src, HeapColor targetCol, const ir::BytecodeModule& mod) {
        std::unordered_map<ObjectHeader*, ObjectHeader*> visited;
        struct PatchTask {
            ObjectHeader* srcObj;
            ObjectHeader* dstObj;
        };
        std::vector<PatchTask> worklist;

        auto cloneShallow = [&](ObjectHeader* cur) -> ObjectHeader* {
            if (!cur || cur->color != static_cast<uint8_t>(HeapColor::Arena)) return cur;
            if (auto vit = visited.find(cur); vit != visited.end()) return vit->second;

            if (cur->kind == static_cast<uint8_t>(HeapKind::Object)) {
                if (cur->classIdx >= mod.classes.size()) return cur;
                const auto& meta = mod.classes[cur->classIdx];
                ObjectHeader* dstObj = allocObjectSlabUnlocked(static_cast<uint16_t>(cur->classIdx), meta.totalSlots, targetCol);
                if (!dstObj) return nullptr;
                visited.emplace(cur, dstObj);
                dstObj->phaseState = cur->phaseState;
                uint64_t* srcSlots = objectSlots(cur);
                uint64_t* dstSlots = objectSlots(dstObj);
                std::memcpy(dstSlots, srcSlots, static_cast<size_t>(meta.totalSlots) * sizeof(uint64_t));
                for (const uint16_t off : meta.stringFieldOffsets) {
                    std::memset(srcSlots + off, 0, sizeof(StringFrame));
                }
                for (const auto& uf : meta.unionFieldSlots) {
                    const uint32_t tag = static_cast<uint32_t>(dstSlots[uf.tagOffset]);
                    if (uf.hasString && tag == kStringTypeId) {
                        std::memset(srcSlots + uf.tagOffset + 1, 0, sizeof(StringFrame));
                    }
                }
                worklist.push_back(PatchTask{cur, dstObj});
                return dstObj;
            }

            if (cur->kind == static_cast<uint8_t>(HeapKind::Array)) {
                auto* srcArr = reinterpret_cast<ArrayHeader*>(cur);
                const bool isStr = (cur->flags & kHdrFlagStringElem) != 0;
                const size_t bytes = sizeof(ArrayHeader) + static_cast<size_t>(srcArr->length * srcArr->elemSlots) * sizeof(uint64_t);
                const uint8_t elemFlags = static_cast<uint8_t>(
                    (isStr ? kHdrFlagStringElem : 0u) | ((cur->flags & kHdrFlagRefElem) != 0 ? kHdrFlagRefElem : 0u));
                ArrayHeader* dstArr = allocArraySlabUnlocked(srcArr->length, srcArr->elemSlots, bytes, elemFlags, targetCol);
                if (!dstArr) return nullptr;
                visited.emplace(cur, &dstArr->header);
                uint64_t* srcData = arrayData(srcArr);
                uint64_t* dstData = arrayData(dstArr);
                const size_t dataBytes = static_cast<size_t>(srcArr->length * srcArr->elemSlots) * sizeof(uint64_t);
                std::memcpy(dstData, srcData, dataBytes);
                if (isStr) {
                    std::memset(srcData, 0, dataBytes);
                } else {
                    worklist.push_back(PatchTask{cur, &dstArr->header});
                }
                return &dstArr->header;
            }
            return cur;
        };

        ObjectHeader* rootDst = cloneShallow(src);
        if (!rootDst) return nullptr;

        while (!worklist.empty()) {
            const PatchTask task = worklist.back();
            worklist.pop_back();
            ObjectHeader* dst = task.dstObj;
            if (dst->kind == static_cast<uint8_t>(HeapKind::Object)) {
                const auto& meta = mod.classes[dst->classIdx];
                uint64_t* dstSlots = objectSlots(dst);
                for (const uint16_t off : meta.refFieldOffsets) {
                    auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(dstSlots[off]));
                    if (child && child->color == static_cast<uint8_t>(HeapColor::Arena)) {
                        ObjectHeader* pChild = cloneShallow(child);
                        if (!pChild) return nullptr;
                        dstSlots[off] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pChild));
                    }
                }
                for (const auto& uf : meta.unionFieldSlots) {
                    const uint32_t tag = static_cast<uint32_t>(dstSlots[uf.tagOffset]);
                    if (!(uf.hasString && tag == kStringTypeId) &&
                        std::find(uf.refTags.begin(), uf.refTags.end(), tag) != uf.refTags.end()) {
                        auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(dstSlots[uf.tagOffset + 1]));
                        if (child && child->color == static_cast<uint8_t>(HeapColor::Arena)) {
                            ObjectHeader* pChild = cloneShallow(child);
                            if (!pChild) return nullptr;
                            dstSlots[uf.tagOffset + 1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pChild));
                        }
                    }
                }
                if (targetCol == HeapColor::Safe) shadeChildrenOnCopyUnlocked(dst, mod);
            } else if (dst->kind == static_cast<uint8_t>(HeapKind::Array)) {
                auto* dstArr = reinterpret_cast<ArrayHeader*>(dst);
                const bool isRef = (dst->flags & kHdrFlagRefElem) != 0;
                if (isRef && dstArr->elemSlots == 1) {
                    uint64_t* dstData = arrayData(dstArr);
                    for (uint64_t i = 0; i < dstArr->length; ++i) {
                        auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(dstData[i]));
                        if (child && child->color == static_cast<uint8_t>(HeapColor::Arena)) {
                            ObjectHeader* pChild = cloneShallow(child);
                            if (!pChild) return nullptr;
                            dstData[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pChild));
                        }
                    }
                }
                if (targetCol == HeapColor::Safe) shadeChildrenOnCopyUnlocked(dst, mod);
            }
        }
        return rootDst;
    }

    void linkNode(ObjectHeader*& head, ObjectHeader* node) noexcept {
        node->prev = nullptr;
        node->next = head;
        if (head) head->prev = node;
        head = node;
        livePtrs_.insert(node);
    }

    void unlinkNode(ObjectHeader*& head, ObjectHeader* node) noexcept {
        if (node->prev) node->prev->next = node->next;
        else if (head == node) head = node->next;
        if (node->next) node->next->prev = node->prev;
        node->prev = nullptr;
        node->next = nullptr;
        livePtrs_.erase(node);
    }

    void shadeGray(ObjectHeader* obj) noexcept {
        if (!obj || !livePtrs_.contains(obj)) return;
        if (obj->color != static_cast<uint8_t>(HeapColor::Safe) &&
            obj->color != static_cast<uint8_t>(HeapColor::Owned)) return;
        if (obj->gcColor() != GcMarkColor::White) return;
        obj->setGcColor(GcMarkColor::Gray);
        grayStack_.push_back(obj);
    }

    void beginMark(const RootScanFn& scanRoots) {
        gcPhase_ = GcPhase::Mark;
        grayStack_.clear();
        for (ObjectHeader* o = ownedHead_; o; o = o->next) {
            o->setGcColor(GcMarkColor::White);
        }
        scanRoots([this](ObjectHeader* root) { shadeGray(root); });
    }

    void markStep(const ir::BytecodeModule& mod, size_t budget) {
        size_t work = 0;
        while (!grayStack_.empty() && work < budget) {
            ObjectHeader* obj = grayStack_.back();
            grayStack_.pop_back();
            obj->setGcColor(GcMarkColor::Black);
            ++work;

            if (obj->kind == static_cast<uint8_t>(HeapKind::Object)) {
                if (obj->classIdx < mod.classes.size()) {
                    uint64_t* slots = objectSlots(obj);
                    const auto& meta = mod.classes[obj->classIdx];
                    for (const uint16_t off : meta.refFieldOffsets) {
                        auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(slots[off]));
                        if (child) shadeGray(child);
                    }
                    for (const auto& uf : meta.unionFieldSlots) {
                        const uint32_t tag = static_cast<uint32_t>(slots[uf.tagOffset]);
                        if (std::find(uf.refTags.begin(), uf.refTags.end(), tag) != uf.refTags.end()) {
                            auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(slots[uf.tagOffset + 1]));
                            if (child) shadeGray(child);
                        }
                    }
                }
            } else if ((obj->flags & kHdrFlagRefElem) != 0) {
                auto* arr = reinterpret_cast<ArrayHeader*>(obj);
                uint64_t* data = arrayData(arr);
                for (uint64_t i = 0; i < arr->length; ++i) {
                    auto* child = reinterpret_cast<ObjectHeader*>(static_cast<uintptr_t>(data[i * arr->elemSlots]));
                    if (child) shadeGray(child);
                }
            }
        }
        if (grayStack_.empty()) {
            gcPhase_ = GcPhase::Sweep;
            sweepCursor_ = gcHead_;
        }
    }

    void sweepStep(const ir::BytecodeModule& mod, size_t budget) {
        size_t work = 0;
        while (sweepCursor_ && work < budget) {
            ObjectHeader* obj = sweepCursor_;
            sweepCursor_ = obj->next;
            ++work;

            if (obj->gcColor() == GcMarkColor::White) {
                unlinkNode(gcHead_, obj);
                --liveGcCount_;
                ++gcObjectsCollected_;
                const uint8_t sCls = obj->slabClass;
                destroyPayloadStatic(obj, mod);
                slab_.dealloc(obj, sCls);
            } else {
                obj->setGcColor(GcMarkColor::White);
            }
        }
        if (!sweepCursor_) {
            gcPhase_ = GcPhase::Idle;
            ++gcCycles_;
            gcThreshold_ = std::max(kMinGcThreshold, liveGcCount_ * 2);
        }
    }

    static void destroyPayloadStatic(ObjectHeader* hdr, const ir::BytecodeModule& mod) {
        if (hdr->kind == static_cast<uint8_t>(HeapKind::Object)) {
            if (hdr->classIdx < mod.classes.size()) {
                uint64_t* slots = objectSlots(hdr);
                const auto& meta = mod.classes[hdr->classIdx];
                for (const uint16_t off : meta.stringFieldOffsets) {
                    StringFrame s = StringFrame::loadFromSlots(slots + off);
                    s.destroy();
                }
                for (const auto& uf : meta.unionFieldSlots) {
                    if (uf.hasString && static_cast<uint32_t>(slots[uf.tagOffset]) == kStringTypeId) {
                        StringFrame s = StringFrame::loadFromSlots(slots + uf.tagOffset + 1);
                        s.destroy();
                    }
                }
            }
        } else if ((hdr->flags & kHdrFlagStringElem) != 0) {
            auto* arr = reinterpret_cast<ArrayHeader*>(hdr);
            uint64_t* data = arrayData(arr);
            for (uint64_t i = 0; i < arr->length; ++i) {
                StringFrame s = StringFrame::loadFromSlots(data + i * arr->elemSlots);
                s.destroy();
            }
        }
    }

    struct FlatPtrSet {
        static constexpr uintptr_t kEmpty = 0;
        static constexpr uintptr_t kTomb  = 1;
        std::vector<uintptr_t> slots{};
        size_t count = 0;
        size_t tombs = 0;

        static size_t hashPtr(uintptr_t v) noexcept {
            v >>= 4;
            v ^= v >> 30;
            v *= 0xbf58476d1ce4e5b9ULL;
            v ^= v >> 27;
            v *= 0x94d049bb133111ebULL;
            v ^= v >> 31;
            return static_cast<size_t>(v);
        }

        void clear() noexcept {
            slots.clear();
            count = 0;
            tombs = 0;
        }

        void rehash(size_t newCap) {
            std::vector<uintptr_t> next(newCap, kEmpty);
            const size_t mask = newCap - 1;
            for (uintptr_t v : slots) {
                if (v > kTomb) {
                    size_t idx = hashPtr(v) & mask;
                    while (next[idx] != kEmpty) idx = (idx + 1) & mask;
                    next[idx] = v;
                }
            }
            slots = std::move(next);
            tombs = 0;
        }

        void insert(const ObjectHeader* p) {
            const uintptr_t key = reinterpret_cast<uintptr_t>(p);
            if (slots.empty()) {
                slots.assign(256, kEmpty);
            } else if ((count + tombs + 1) * 4 >= slots.size() * 3) {
                const size_t nextCap = (count * 2 >= slots.size()) ? (slots.size() * 2) : slots.size();
                rehash(nextCap);
            }
            const size_t mask = slots.size() - 1;
            size_t idx = hashPtr(key) & mask;
            size_t firstTomb = std::numeric_limits<size_t>::max();
            while (true) {
                const uintptr_t cur = slots[idx];
                if (cur == key) return;
                if (cur == kEmpty) {
                    if (firstTomb != std::numeric_limits<size_t>::max()) {
                        slots[firstTomb] = key;
                        --tombs;
                    } else {
                        slots[idx] = key;
                    }
                    ++count;
                    return;
                }
                if (cur == kTomb && firstTomb == std::numeric_limits<size_t>::max()) {
                    firstTomb = idx;
                }
                idx = (idx + 1) & mask;
            }
        }

        void erase(const ObjectHeader* p) noexcept {
            if (slots.empty()) return;
            const uintptr_t key = reinterpret_cast<uintptr_t>(p);
            const size_t mask = slots.size() - 1;
            size_t idx = hashPtr(key) & mask;
            while (true) {
                const uintptr_t cur = slots[idx];
                if (cur == kEmpty) return;
                if (cur == key) {
                    slots[idx] = kTomb;
                    --count;
                    ++tombs;
                    return;
                }
                idx = (idx + 1) & mask;
            }
        }

        bool contains(const ObjectHeader* p) const noexcept {
            if (count == 0 || slots.empty()) return false;
            const uintptr_t key = reinterpret_cast<uintptr_t>(p);
            const size_t mask = slots.size() - 1;
            size_t idx = hashPtr(key) & mask;
            while (true) {
                const uintptr_t cur = slots[idx];
                if (cur == kEmpty) return false;
                if (cur == key) return true;
                idx = (idx + 1) & mask;
            }
        }
    };

    std::atomic<bool> multithreaded_{false};
    mutable std::mutex heapMutex_{};

    SlabAllocator slab_{};
    ObjectHeader* gcHead_ = nullptr;
    ObjectHeader* ownedHead_ = nullptr;
    size_t liveGcCount_ = 0;
    size_t liveOwnedCount_ = 0;
    size_t totalGcAllocs_ = 0;
    size_t totalOwnedAllocs_ = 0;

    std::atomic<GcPhase> gcPhase_{GcPhase::Idle};
    size_t gcThreshold_ = kMinGcThreshold;
    std::vector<ObjectHeader*> grayStack_{};
    ObjectHeader* sweepCursor_ = nullptr;
    size_t gcCycles_ = 0;
    size_t gcObjectsCollected_ = 0;

    ArenaState mainArena_{};
    FlatPtrSet livePtrs_{};

    bool isLiveObjectPtrUnlocked(const ObjectHeader* ptr, const ArenaState* arena = nullptr) const noexcept {
        if (!ptr || reinterpret_cast<uintptr_t>(ptr) < 0x10000u || (reinterpret_cast<uintptr_t>(ptr) & 7u) != 0) {
            return false;
        }
        return livePtrs_.contains(ptr) ||
               mainArena_.containsPtr(ptr) ||
               (arena && arena != &mainArena_ && arena->containsPtr(ptr));
    }

public:
    bool isLiveObjectPtr(const ObjectHeader* ptr, const ArenaState* arena = nullptr) const noexcept {
        if (!ptr || reinterpret_cast<uintptr_t>(ptr) < 0x10000u || (reinterpret_cast<uintptr_t>(ptr) & 7u) != 0) {
            return false;
        }
        if (isMultithreaded()) {
            std::lock_guard<std::mutex> lk(heapMutex_);
            return livePtrs_.contains(ptr) ||
                   mainArena_.containsPtr(ptr) ||
                   (arena && arena != &mainArena_ && arena->containsPtr(ptr));
        }
        return livePtrs_.contains(ptr) ||
               mainArena_.containsPtr(ptr) ||
               (arena && arena != &mainArena_ && arena->containsPtr(ptr));
    }
};

}
