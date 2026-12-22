#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::core {

struct KarEntry {
    std::string path{};
    std::vector<uint8_t> data{};
};

class KarArchive {
public:
    static constexpr char kMagic[4] = {'K', 'A', 'R', '1'};
    static constexpr uint16_t kVersion = 1;

    std::vector<KarEntry> entries{};

    void addEntry(std::string path, std::vector<uint8_t> data) {
        for (auto& e : entries) {
            if (e.path == path) {
                e.data = std::move(data);
                return;
            }
        }
        entries.push_back(KarEntry{.path = std::move(path), .data = std::move(data)});
    }

    void addTextEntry(std::string path, std::string_view text) {
        std::vector<uint8_t> bytes(text.begin(), text.end());
        addEntry(std::move(path), std::move(bytes));
    }

    const KarEntry* findEntry(std::string_view path) const noexcept {
        for (const auto& e : entries) {
            if (e.path == path) return &e;
        }
        return nullptr;
    }

    std::vector<const KarEntry*> entriesWithPrefix(std::string_view prefix) const {
        std::vector<const KarEntry*> out;
        for (const auto& e : entries) {
            if (e.path.starts_with(prefix)) out.push_back(&e);
        }
        std::sort(out.begin(), out.end(), [](const KarEntry* a, const KarEntry* b) {
            return a->path < b->path;
        });
        return out;
    }

    std::vector<uint8_t> serialize() const {
        std::vector<uint8_t> out;
        auto pushU16 = [&](uint16_t v) {
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        };
        auto pushU32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto pushU64 = [&](uint64_t v) {
            for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };

        out.insert(out.end(), kMagic, kMagic + 4);
        pushU16(kVersion);
        pushU32(static_cast<uint32_t>(entries.size()));
        for (const auto& e : entries) {
            pushU32(static_cast<uint32_t>(e.path.size()));
            out.insert(out.end(), e.path.begin(), e.path.end());
            pushU64(static_cast<uint64_t>(e.data.size()));
            out.insert(out.end(), e.data.begin(), e.data.end());
        }
        return out;
    }

    bool writeToFile(const std::filesystem::path& outPath, std::string* err = nullptr) const {
        std::error_code ec;
        if (outPath.has_parent_path()) {
            std::filesystem::create_directories(outPath.parent_path(), ec);
        }
        std::ofstream out(outPath, std::ios::binary);
        if (!out) {
            if (err) *err = "Cannot open output .kar file: " + outPath.string();
            return false;
        }
        const auto bytes = serialize();
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out.good()) {
            if (err) *err = "Failed writing .kar file: " + outPath.string();
            return false;
        }
        return true;
    }

    static std::optional<KarArchive> deserialize(const std::vector<uint8_t>& bytes, std::string* err = nullptr) {
        auto fail = [&](std::string msg) -> std::optional<KarArchive> {
            if (err) *err = std::move(msg);
            return std::nullopt;
        };
        if (bytes.size() < 10 || std::memcmp(bytes.data(), kMagic, 4) != 0) {
            return fail("Invalid .kar archive header (expected KAR1)");
        }
        size_t pos = 4;
        auto readU16 = [&](uint16_t& v) -> bool {
            if (pos + 2 > bytes.size()) return false;
            v = static_cast<uint16_t>(bytes[pos] | (static_cast<uint16_t>(bytes[pos + 1]) << 8));
            pos += 2;
            return true;
        };
        auto readU32 = [&](uint32_t& v) -> bool {
            if (pos + 4 > bytes.size()) return false;
            v = 0;
            for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(bytes[pos + i]) << (i * 8);
            pos += 4;
            return true;
        };
        auto readU64 = [&](uint64_t& v) -> bool {
            if (pos + 8 > bytes.size()) return false;
            v = 0;
            for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(bytes[pos + i]) << (i * 8);
            pos += 8;
            return true;
        };

        auto isSafeEntryPath = [](std::string_view p) -> bool {
            if (p.empty() || p.front() == '/' || p.front() == '\\') return false;
            if (p.find('\0') != std::string_view::npos || p.find('\\') != std::string_view::npos) return false;
            if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') return false;
            size_t s = 0;
            while (s <= p.size()) {
                const size_t slash = p.find('/', s);
                const std::string_view seg = (slash == std::string_view::npos) ? p.substr(s) : p.substr(s, slash - s);
                if (seg == "..") return false;
                if (slash == std::string_view::npos) break;
                s = slash + 1;
            }
            return true;
        };

        uint16_t ver = 0;
        uint32_t count = 0;
        if (!readU16(ver) || ver != kVersion) return fail("Unsupported .kar version");
        if (!readU32(count)) return fail("Truncated .kar entry count");
        if (count > (bytes.size() - pos) / 12) return fail("Invalid .kar entry count");

        KarArchive arch;
        arch.entries.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t pLen = 0;
            if (!readU32(pLen) || pLen > bytes.size() - pos) return fail("Truncated .kar entry path");
            std::string path(reinterpret_cast<const char*>(bytes.data() + pos), pLen);
            if (!isSafeEntryPath(path)) return fail("Unsafe .kar entry path: " + path);
            pos += pLen;
            uint64_t dLen = 0;
            if (!readU64(dLen) || dLen > bytes.size() - pos) return fail("Truncated .kar entry data");
            std::vector<uint8_t> data(bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                                      bytes.begin() + static_cast<std::ptrdiff_t>(pos + static_cast<size_t>(dLen)));
            pos += static_cast<size_t>(dLen);
            arch.entries.push_back(KarEntry{.path = std::move(path), .data = std::move(data)});
        }
        return arch;
    }

    static std::optional<KarArchive> readFromFile(const std::filesystem::path& path, std::string* err = nullptr) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            if (err) *err = "Cannot open .kar archive: " + path.string();
            return std::nullopt;
        }
        const auto sz = in.tellg();
        if (sz < 10) {
            if (err) *err = "Empty or truncated .kar archive: " + path.string();
            return std::nullopt;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(sz));
        in.seekg(0);
        if (!in.read(reinterpret_cast<char*>(bytes.data()), sz)) {
            if (err) *err = "Failed to read .kar archive: " + path.string();
            return std::nullopt;
        }
        return deserialize(bytes, err);
    }

    static std::string extractManifestString(std::string_view json, std::string_view key) {
        const std::string needle = "\"" + std::string(key) + "\"";
        const size_t kPos = json.find(needle);
        if (kPos == std::string_view::npos) return {};
        const size_t colon = json.find(':', kPos + needle.size());
        if (colon == std::string_view::npos) return {};
        const size_t q1 = json.find('"', colon + 1);
        if (q1 == std::string_view::npos) return {};
        std::string out;
        for (size_t i = q1 + 1; i < json.size(); ++i) {
            if (json[i] == '\\' && i + 1 < json.size()) {
                out.push_back(json[++i]);
            } else if (json[i] == '"') {
                return out;
            } else {
                out.push_back(json[i]);
            }
        }
        return {};
    }

    static std::string jsonEscape(std::string_view s) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(s.size() + 4);
        for (const unsigned char uc : s) {
            if (uc == '"' || uc == '\\') { out.push_back('\\'); out.push_back(static_cast<char>(uc)); }
            else if (uc == '\b') out += "\\b";
            else if (uc == '\f') out += "\\f";
            else if (uc == '\n') out += "\\n";
            else if (uc == '\r') out += "\\r";
            else if (uc == '\t') out += "\\t";
            else if (uc < 0x20) {
                out += "\\u00";
                out.push_back(kHex[(uc >> 4) & 0x0Fu]);
                out.push_back(kHex[uc & 0x0Fu]);
            } else {
                out.push_back(static_cast<char>(uc));
            }
        }
        return out;
    }
};

} // namespace kinet::core
