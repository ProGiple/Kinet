#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

namespace kinet::vm {

// Неизменяемый 24-байтный `string`-фрейм (3 слота стека ВМ).
// Старшие 2 бита байта 23 кодируют режим:
//   00 = SSO (до 23 байт в bytes[0..22], длина в младших 6 битах байта 23)
//   01 = Static (.rodata в ConstantPool, 0 аллокаций, FREE = no-op)
//   10 = Owned Heap (CoW буфер с atomic refCount перед строковыми байтами)
struct alignas(8) StringFrame {
    struct alignas(8) RefHeader {
        std::atomic<uint32_t> refCount;
        uint32_t reserved;
    };

    static constexpr uint8_t kTagMask   = 0xC0u;
    static constexpr uint8_t kLenMask   = 0x3Fu;
    static constexpr uint8_t kTagSso    = 0x00u;
    static constexpr uint8_t kTagStatic = 0x40u;
    static constexpr uint8_t kTagOwned  = 0x80u;
    static constexpr size_t  kMaxSsoLen = 23;

    uint8_t bytes[24]{};

    uint8_t tag() const noexcept {
        return static_cast<uint8_t>(bytes[23] & kTagMask);
    }

    static StringFrame makeStatic(const char* ptr, uint64_t len) noexcept {
        StringFrame f{};
        std::memcpy(f.bytes, &ptr, sizeof(ptr));
        std::memcpy(f.bytes + 8, &len, sizeof(len));
        f.bytes[23] = kTagStatic;
        return f;
    }

    static StringFrame makeFromView(std::string_view sv) noexcept {
        StringFrame f{};
        if (sv.size() <= kMaxSsoLen) {
            if (!sv.empty()) {
                std::memcpy(f.bytes, sv.data(), sv.size());
            }
            f.bytes[23] = static_cast<uint8_t>(kTagSso | (sv.size() & kLenMask));
            return f;
        }

        const uint64_t len = sv.size();
        auto* raw = static_cast<RefHeader*>(std::malloc(sizeof(RefHeader) + len));
        char* dataPtr = nullptr;
        if (raw) {
            new (raw) RefHeader{1u, 0u};
            dataPtr = reinterpret_cast<char*>(raw + 1);
            std::memcpy(dataPtr, sv.data(), len);
        }
        std::memcpy(f.bytes, &dataPtr, sizeof(dataPtr));
        std::memcpy(f.bytes + 8, &len, sizeof(len));
        f.bytes[23] = kTagOwned;
        return f;
    }

    std::string_view view() const noexcept {
        const uint8_t t = tag();
        if (t == kTagSso) {
            return std::string_view(reinterpret_cast<const char*>(bytes), bytes[23] & kLenMask);
        }
        const char* ptr = nullptr;
        uint64_t len = 0;
        std::memcpy(&ptr, bytes, sizeof(ptr));
        std::memcpy(&len, bytes + 8, sizeof(len));
        return ptr ? std::string_view(ptr, len) : std::string_view{};
    }

    static StringFrame concat(const StringFrame& a, const StringFrame& b) noexcept {
        const std::string_view sa = a.view();
        const std::string_view sb = b.view();
        const size_t total = sa.size() + sb.size();

        StringFrame f{};
        if (total <= kMaxSsoLen) {
            if (!sa.empty()) std::memcpy(f.bytes, sa.data(), sa.size());
            if (!sb.empty()) std::memcpy(f.bytes + sa.size(), sb.data(), sb.size());
            f.bytes[23] = static_cast<uint8_t>(kTagSso | (total & kLenMask));
            return f;
        }

        const uint64_t len = total;
        auto* raw = static_cast<RefHeader*>(std::malloc(sizeof(RefHeader) + len));
        char* dataPtr = nullptr;
        if (raw) {
            new (raw) RefHeader{1u, 0u};
            dataPtr = reinterpret_cast<char*>(raw + 1);
            if (!sa.empty()) std::memcpy(dataPtr, sa.data(), sa.size());
            if (!sb.empty()) std::memcpy(dataPtr + sa.size(), sb.data(), sb.size());
        }
        std::memcpy(f.bytes, &dataPtr, sizeof(dataPtr));
        std::memcpy(f.bytes + 8, &len, sizeof(len));
        f.bytes[23] = kTagOwned;
        return f;
    }

    StringFrame clone() const noexcept {
        if (tag() != kTagOwned) {
            return *this; // SSO и Static копируются побайтово за 3 регистра без malloc
        }
        char* ptr = nullptr;
        std::memcpy(&ptr, bytes, sizeof(ptr));
        if (ptr) {
            auto* hdr = reinterpret_cast<RefHeader*>(ptr) - 1;
            hdr->refCount.fetch_add(1u, std::memory_order_relaxed);
        }
        return *this;
    }

    void destroy() noexcept {
        if (tag() == kTagOwned) {
            char* ptr = nullptr;
            std::memcpy(&ptr, bytes, sizeof(ptr));
            if (ptr) {
                auto* hdr = reinterpret_cast<RefHeader*>(ptr) - 1;
                if (hdr->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                    std::free(hdr);
                }
            }
        }
        std::memset(bytes, 0, sizeof(bytes));
    }

    static StringFrame loadFromSlots(const uint64_t* slots) noexcept {
        StringFrame f{};
        std::memcpy(f.bytes, slots, sizeof(f.bytes));
        return f;
    }

    static void storeToSlots(uint64_t* slots, const StringFrame& f) noexcept {
        std::memcpy(slots, f.bytes, sizeof(f.bytes));
    }
};

static_assert(sizeof(StringFrame) == 24, "StringFrame must occupy exactly 3 64-bit VM slots");

} // namespace kinet::vm