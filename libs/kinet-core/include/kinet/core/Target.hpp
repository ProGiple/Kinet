#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::core {

enum class TargetOS : uint8_t {
    Linux = 0,
    MacOS = 1,
    Windows = 2,
    Android = 3,
    IOS = 4,
};

enum class TargetArch : uint8_t {
    X86_64 = 0,
    Arm64 = 1,
    X86 = 2,
    Arm32 = 3,
    Wasm32 = 4,
};

enum class TargetEnv : uint8_t {
    Default = 0,
    Gnu = 1,
    Musl = 2,
    Msvc = 3,
    AndroidAbi = 4,
    Simulator = 5,
};

struct TargetSpec {
    TargetOS os = TargetOS::Linux;
    TargetArch arch = TargetArch::X86_64;
    TargetEnv env = TargetEnv::Default;
    uint32_t apiLevel = 0;

    bool operator==(const TargetSpec& other) const noexcept {
        return os == other.os && arch == other.arch && env == other.env && apiLevel == other.apiLevel;
    }
    bool operator!=(const TargetSpec& other) const noexcept { return !(*this == other); }

    static TargetSpec host() noexcept {
        TargetSpec t{};
#if defined(__ANDROID__)
        t.os = TargetOS::Android;
        t.env = TargetEnv::AndroidAbi;
        t.apiLevel = 24;
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE || TARGET_OS_SIMULATOR
        t.os = TargetOS::IOS;
#if TARGET_OS_SIMULATOR
        t.env = TargetEnv::Simulator;
#endif
        t.apiLevel = 15;
#else
        t.os = TargetOS::MacOS;
#endif
#elif defined(_WIN32)
        t.os = TargetOS::Windows;
        t.env = TargetEnv::Msvc;
#else
        t.os = TargetOS::Linux;
        t.env = TargetEnv::Gnu;
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
        t.arch = TargetArch::Arm64;
#elif defined(__arm__) || defined(_M_ARM)
        t.arch = TargetArch::Arm32;
#elif defined(__i386__) || defined(_M_IX86)
        t.arch = TargetArch::X86;
#elif defined(__wasm32__)
        t.arch = TargetArch::Wasm32;
#else
        t.arch = TargetArch::X86_64;
#endif
        return t;
    }

    static std::optional<TargetSpec> parse(std::string_view spec) {
        std::string low;
        low.reserve(spec.size());
        for (char c : spec) {
            if (!std::isspace(static_cast<unsigned char>(c))) {
                low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
        }
        if (low.empty() || low == "host" || low == "native") {
            return host();
        }

        // Short aliases
        if (low == "linux-x64" || low == "linux-x86_64" || low == "linux") {
            return TargetSpec{TargetOS::Linux, TargetArch::X86_64, TargetEnv::Gnu, 0};
        }
        if (low == "linux-arm64" || low == "linux-aarch64") {
            return TargetSpec{TargetOS::Linux, TargetArch::Arm64, TargetEnv::Gnu, 0};
        }
        if (low == "linux-musl-x64") {
            return TargetSpec{TargetOS::Linux, TargetArch::X86_64, TargetEnv::Musl, 0};
        }
        if (low == "macos-arm64" || low == "macos-aarch64" || low == "darwin-arm64" || low == "macos") {
            return TargetSpec{TargetOS::MacOS, TargetArch::Arm64, TargetEnv::Default, 0};
        }
        if (low == "macos-x64" || low == "macos-x86_64" || low == "darwin-x64") {
            return TargetSpec{TargetOS::MacOS, TargetArch::X86_64, TargetEnv::Default, 0};
        }
        if (low == "windows-x64" || low == "windows-x86_64" || low == "win-x64" || low == "windows") {
            return TargetSpec{TargetOS::Windows, TargetArch::X86_64, TargetEnv::Msvc, 0};
        }
        if (low == "windows-arm64" || low == "win-arm64") {
            return TargetSpec{TargetOS::Windows, TargetArch::Arm64, TargetEnv::Msvc, 0};
        }
        if (low == "android-arm64" || low == "android-aarch64" || low == "android") {
            return TargetSpec{TargetOS::Android, TargetArch::Arm64, TargetEnv::AndroidAbi, 24};
        }
        if (low == "android-arm32" || low == "android-armv7") {
            return TargetSpec{TargetOS::Android, TargetArch::Arm32, TargetEnv::AndroidAbi, 24};
        }
        if (low == "android-x64" || low == "android-x86_64") {
            return TargetSpec{TargetOS::Android, TargetArch::X86_64, TargetEnv::AndroidAbi, 24};
        }
        if (low == "ios-arm64" || low == "ios-aarch64" || low == "ios") {
            return TargetSpec{TargetOS::IOS, TargetArch::Arm64, TargetEnv::Default, 15};
        }
        if (low == "ios-sim-arm64" || low == "ios-simulator-arm64") {
            return TargetSpec{TargetOS::IOS, TargetArch::Arm64, TargetEnv::Simulator, 15};
        }
        if (low == "ios-sim-x64" || low == "ios-simulator-x64") {
            return TargetSpec{TargetOS::IOS, TargetArch::X86_64, TargetEnv::Simulator, 15};
        }

        // LLVM triple parsing
        TargetSpec out{};
        bool matchedArch = false;
        if (low.rfind("x86_64-", 0) == 0 || low.rfind("amd64-", 0) == 0) {
            out.arch = TargetArch::X86_64;
            matchedArch = true;
        } else if (low.rfind("aarch64-", 0) == 0 || low.rfind("arm64-", 0) == 0) {
            out.arch = TargetArch::Arm64;
            matchedArch = true;
        } else if (low.rfind("armv7", 0) == 0 || low.rfind("arm-", 0) == 0) {
            out.arch = TargetArch::Arm32;
            matchedArch = true;
        } else if (low.rfind("i386-", 0) == 0 || low.rfind("i686-", 0) == 0) {
            out.arch = TargetArch::X86;
            matchedArch = true;
        } else if (low.rfind("wasm32-", 0) == 0) {
            out.arch = TargetArch::Wasm32;
            matchedArch = true;
        }
        if (!matchedArch) return std::nullopt;

        if (low.find("android") != std::string::npos) {
            out.os = TargetOS::Android;
            out.env = TargetEnv::AndroidAbi;
            out.apiLevel = 24;
            return out;
        }
        if (low.find("ios") != std::string::npos) {
            out.os = TargetOS::IOS;
            out.env = (low.find("simulator") != std::string::npos) ? TargetEnv::Simulator : TargetEnv::Default;
            out.apiLevel = 15;
            return out;
        }
        if (low.find("darwin") != std::string::npos || low.find("macos") != std::string::npos) {
            out.os = TargetOS::MacOS;
            return out;
        }
        if (low.find("windows") != std::string::npos || low.find("win32") != std::string::npos ||
            low.find("mingw") != std::string::npos) {
            out.os = TargetOS::Windows;
            out.env = (low.find("gnu") != std::string::npos) ? TargetEnv::Gnu : TargetEnv::Msvc;
            return out;
        }
        if (low.find("linux") != std::string::npos) {
            out.os = TargetOS::Linux;
            out.env = (low.find("musl") != std::string::npos) ? TargetEnv::Musl : TargetEnv::Gnu;
            return out;
        }
        return std::nullopt;
    }

    static std::vector<TargetSpec> allBuiltinTargets() {
        return {
            TargetSpec{TargetOS::Linux, TargetArch::X86_64, TargetEnv::Gnu, 0},
            TargetSpec{TargetOS::Linux, TargetArch::Arm64, TargetEnv::Gnu, 0},
            TargetSpec{TargetOS::MacOS, TargetArch::Arm64, TargetEnv::Default, 0},
            TargetSpec{TargetOS::MacOS, TargetArch::X86_64, TargetEnv::Default, 0},
            TargetSpec{TargetOS::Windows, TargetArch::X86_64, TargetEnv::Msvc, 0},
            TargetSpec{TargetOS::Windows, TargetArch::Arm64, TargetEnv::Msvc, 0},
            TargetSpec{TargetOS::Android, TargetArch::Arm64, TargetEnv::AndroidAbi, 24},
            TargetSpec{TargetOS::Android, TargetArch::X86_64, TargetEnv::AndroidAbi, 24},
            TargetSpec{TargetOS::IOS, TargetArch::Arm64, TargetEnv::Default, 15},
            TargetSpec{TargetOS::IOS, TargetArch::Arm64, TargetEnv::Simulator, 15},
        };
    }

    constexpr std::string_view osName() const noexcept {
        switch (os) {
            case TargetOS::Linux:   return "linux";
            case TargetOS::MacOS:   return "macos";
            case TargetOS::Windows: return "windows";
            case TargetOS::Android: return "android";
            case TargetOS::IOS:     return "ios";
        }
        return "linux";
    }

    constexpr std::string_view archName() const noexcept {
        switch (arch) {
            case TargetArch::X86_64: return "x64";
            case TargetArch::Arm64:  return "arm64";
            case TargetArch::X86:    return "x86";
            case TargetArch::Arm32:  return "arm32";
            case TargetArch::Wasm32: return "wasm32";
        }
        return "x64";
    }

    std::string shortName() const {
        if (os == TargetOS::IOS && env == TargetEnv::Simulator) {
            return std::string("ios-sim-") + std::string(archName());
        }
        return std::string(osName()) + "-" + std::string(archName());
    }

    std::string karPlatformId() const {
        return std::string(osName()) + "-" + std::string(archName());
    }

    std::string llvmTriple() const {
        std::string a;
        switch (arch) {
            case TargetArch::X86_64: a = "x86_64"; break;
            case TargetArch::Arm64:  a = (os == TargetOS::MacOS || os == TargetOS::IOS) ? "arm64" : "aarch64"; break;
            case TargetArch::X86:    a = "i686"; break;
            case TargetArch::Arm32:  a = "armv7a"; break;
            case TargetArch::Wasm32: a = "wasm32"; break;
        }
        switch (os) {
            case TargetOS::Linux:
                return a + "-unknown-linux-" + (env == TargetEnv::Musl ? "musl" : "gnu");
            case TargetOS::MacOS:
                return a + "-apple-darwin";
            case TargetOS::Windows:
                return a + "-pc-windows-" + (env == TargetEnv::Gnu ? "gnu" : "msvc");
            case TargetOS::Android: {
                const uint32_t api = apiLevel > 0 ? apiLevel : 24;
                return a + "-linux-android" + std::to_string(api);
            }
            case TargetOS::IOS: {
                const uint32_t api = apiLevel > 0 ? apiLevel : 15;
                return a + "-apple-ios" + std::to_string(api) + ".0" +
                       (env == TargetEnv::Simulator ? "-simulator" : "");
            }
        }
        return a + "-unknown-linux-gnu";
    }

    std::string llvmDataLayout() const {
        if (os == TargetOS::Windows && arch == TargetArch::X86_64) {
            return "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128";
        }
        if ((os == TargetOS::MacOS || os == TargetOS::IOS) && arch == TargetArch::Arm64) {
            return "e-m:o-i64:64-i128:128-n32:64-S128";
        }
        if (os == TargetOS::MacOS && arch == TargetArch::X86_64) {
            return "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128";
        }
        if (arch == TargetArch::Arm64) {
            return "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128";
        }
        if (arch == TargetArch::X86 || arch == TargetArch::Arm32 || arch == TargetArch::Wasm32) {
            return "e-m:e-p:32:32-i64:64-n32-S128";
        }
        return "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128";
    }

    constexpr std::string_view sharedLibExt() const noexcept {
        switch (os) {
            case TargetOS::Windows: return ".dll";
            case TargetOS::MacOS:
            case TargetOS::IOS:     return ".dylib";
            default:                return ".so";
        }
    }

    constexpr std::string_view exeExt() const noexcept {
        return (os == TargetOS::Windows) ? ".exe" : "";
    }

    constexpr std::string_view pathSeparator() const noexcept {
        return (os == TargetOS::Windows) ? "\\" : "/";
    }

    constexpr std::string_view lineSeparator() const noexcept {
        return (os == TargetOS::Windows) ? "\r\n" : "\n";
    }

    constexpr int pointerSizeBytes() const noexcept {
        return (arch == TargetArch::X86 || arch == TargetArch::Arm32 || arch == TargetArch::Wasm32) ? 4 : 8;
    }

    constexpr bool isPosix() const noexcept { return os != TargetOS::Windows; }
    constexpr bool isApple() const noexcept { return os == TargetOS::MacOS || os == TargetOS::IOS; }
    constexpr bool isMobile() const noexcept { return os == TargetOS::Android || os == TargetOS::IOS; }
    constexpr bool isDesktop() const noexcept { return !isMobile(); }
    constexpr bool supportsJit() const noexcept {
        return arch == TargetArch::X86_64 && os != TargetOS::IOS;
    }
};

}
