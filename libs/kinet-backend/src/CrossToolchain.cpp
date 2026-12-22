#include "kinet/backend/CrossToolchain.hpp"
#include "kinet/core/Platform.hpp"

#include <atomic>
#include <cstdlib>
#include <sstream>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace kinet::backend {

namespace {

std::string findExecutableInPath(const std::string& name) {
    if (name.empty()) return {};
    const std::filesystem::path p(name);
    if (p.has_parent_path()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) return p.string();
        return {};
    }
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return {};
#if defined(_WIN32)
    constexpr char kSep = ';';
#else
    constexpr char kSep = ':';
#endif
    std::stringstream ss(pathEnv);
    std::string dir;
    while (std::getline(ss, dir, kSep)) {
        if (dir.empty()) continue;
        std::filesystem::path cand = std::filesystem::path(dir) / name;
        std::error_code ec;
        if (std::filesystem::is_regular_file(cand, ec)) {
#if !defined(_WIN32)
            if (::access(cand.c_str(), X_OK) == 0) return cand.string();
#else
            return cand.string();
#endif
        }
#if defined(_WIN32)
        if (cand.extension().empty()) {
            cand += ".exe";
            if (std::filesystem::is_regular_file(cand, ec)) return cand.string();
        }
#endif
    }
    return {};
}

std::string firstExistingExe(std::initializer_list<const char*> names) {
    for (const char* n : names) {
        std::string found = findExecutableInPath(n);
        if (!found.empty()) return found;
    }
    return {};
}

std::filesystem::path findKinetSourceDir() {
#ifdef KINET_SOURCE_DIR
    if (std::filesystem::exists(std::filesystem::path(KINET_SOURCE_DIR) / "libs/kinet-rt/src/KinetRt.cpp")) {
        return std::filesystem::path(KINET_SOURCE_DIR);
    }
#endif
    if (const char* kh = std::getenv("KINET_HOME"); kh && *kh) {
        const std::filesystem::path p(kh);
        if (std::filesystem::exists(p / "libs/kinet-rt/src/KinetRt.cpp")) return p;
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path p = std::filesystem::path(home) / ".kinet/src";
        if (std::filesystem::exists(p / "libs/kinet-rt/src/KinetRt.cpp")) return p;
    }
    return {};
}

std::string quoteArg(const std::string& s) {
    return core::platform::quoteShellArg(s);
}

} // namespace

std::filesystem::path CrossToolchain::targetLibDir(const core::TargetSpec& target) {
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".kinet" / "lib" / target.shortName();
    }
#if defined(_WIN32)
    if (const char* up = std::getenv("USERPROFILE"); up && *up) {
        return std::filesystem::path(up) / ".kinet" / "lib" / target.shortName();
    }
#endif
    return std::filesystem::path(".kinet") / "lib" / target.shortName();
}

bool CrossToolchain::isTargetRuntimeInstalled(const core::TargetSpec& target) {
    const std::filesystem::path dir = targetLibDir(target);
    if (std::filesystem::exists(dir / "libkinet-rt.a") &&
        std::filesystem::exists(dir / "libkinet-vm.a")) {
        return true;
    }
    if (target == core::TargetSpec::host()) {
        if (const char* home = std::getenv("HOME"); home && *home) {
            const std::filesystem::path hostLib = std::filesystem::path(home) / ".kinet" / "lib";
            if (std::filesystem::exists(hostLib / "libkinet-rt.a") &&
                std::filesystem::exists(hostLib / "libkinet-vm.a")) {
                return true;
            }
        }
#ifdef KINET_RT_LIB_PATH
        const std::filesystem::path rtP(KINET_RT_LIB_PATH);
        if (std::filesystem::exists(rtP) && std::filesystem::exists(rtP.parent_path() / "libkinet-vm.a")) {
            return true;
        }
#endif
    }
    return false;
}

ResolvedToolchain CrossToolchain::resolveToolchain(const core::TargetSpec& target,
                                                   const std::filesystem::path& sysroot) {
    ResolvedToolchain tc;
    const core::TargetSpec host = core::TargetSpec::host();
    const std::string tName = target.shortName();

    auto effectiveSysroot = [&]() -> std::filesystem::path {
        if (!sysroot.empty()) return sysroot;
        if (const char* home = std::getenv("HOME"); home && *home) {
            const std::filesystem::path p = std::filesystem::path(home) / ".kinet" / "sysroots" / tName;
            if (std::filesystem::exists(p)) return p;
        }
        return {};
    };
    const std::filesystem::path sr = effectiveSysroot();

    if (target == host) {
        if (host.os == core::TargetOS::Windows) {
            tc.cxx = firstExistingExe({"g++", "x86_64-w64-mingw32-g++", "clang++"});
            tc.ar = firstExistingExe({"ar", "x86_64-w64-mingw32-ar", "llvm-ar"});
            tc.extraLinkFlags = "-lws2_32 -lbcrypt -static-libgcc -static-libstdc++ -Wl,-Bstatic -lpthread -Wl,-Bdynamic";
        } else if (host.os == core::TargetOS::MacOS) {
            tc.cxx = firstExistingExe({"clang++", "g++"});
            tc.ar = firstExistingExe({"ar", "llvm-ar"});
            tc.isClang = (tc.cxx.find("clang") != std::string::npos);
            tc.extraLinkFlags = "-lc++ -lpthread";
        } else {
            tc.cxx = firstExistingExe({"g++", "clang++"});
            tc.ar = firstExistingExe({"ar", "llvm-ar"});
            tc.isClang = (tc.cxx.find("clang") != std::string::npos);
            tc.extraLinkFlags = "-lstdc++ -lpthread -ldl";
        }
        tc.available = !tc.cxx.empty() && !tc.ar.empty();
        if (!tc.available) tc.installHint = "Install system C++ compiler (g++ or clang++) and binutils (ar).";
        return tc;
    }

    switch (target.os) {
        case core::TargetOS::Windows: {
            if (target.arch == core::TargetArch::X86_64) {
                tc.cxx = firstExistingExe({"x86_64-w64-mingw32-g++", "x86_64-w64-mingw32-clang++"});
                tc.ar = firstExistingExe({"x86_64-w64-mingw32-ar", "llvm-ar", "ar"});
                tc.extraLinkFlags = "-lws2_32 -lbcrypt -static-libgcc -static-libstdc++ -Wl,-Bstatic -lpthread -Wl,-Bdynamic";
                if (tc.cxx.empty() && (!sr.empty() || std::filesystem::exists("/usr/x86_64-w64-mingw32"))) {
                    const std::string cl = firstExistingExe({"clang++"});
                    if (!cl.empty()) {
                        tc.cxx = cl;
                        tc.isClang = true;
                        tc.extraCompileFlags = "--target=x86_64-w64-mingw32";
                        if (!sr.empty()) tc.extraCompileFlags += " --sysroot=" + quoteArg(sr.string());
                        tc.extraLinkFlags = "--target=x86_64-w64-mingw32 -fuse-ld=lld " + tc.extraLinkFlags;
                        if (!sr.empty()) tc.extraLinkFlags += " --sysroot=" + quoteArg(sr.string());
                        tc.ar = firstExistingExe({"llvm-ar", "x86_64-w64-mingw32-ar", "ar"});
                    }
                }
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
                if (!tc.available) {
                    tc.installHint = "Install MinGW-w64: `sudo pacman -S mingw-w64-gcc` (Arch) or `sudo apt install g++-mingw-w64-x86-64` (Ubuntu/Debian).";
                }
            } else {
                tc.cxx = firstExistingExe({"aarch64-w64-mingw32-g++", "aarch64-w64-mingw32-clang++"});
                tc.ar = firstExistingExe({"aarch64-w64-mingw32-ar", "llvm-ar", "ar"});
                tc.extraLinkFlags = "-lws2_32 -lbcrypt -static-libgcc -static-libstdc++ -Wl,-Bstatic -lpthread -Wl,-Bdynamic";
                if (tc.cxx.empty() && !sr.empty()) {
                    const std::string cl = firstExistingExe({"clang++"});
                    if (!cl.empty()) {
                        tc.cxx = cl;
                        tc.isClang = true;
                        tc.extraCompileFlags = "--target=aarch64-w64-mingw32 --sysroot=" + quoteArg(sr.string());
                        tc.extraLinkFlags = "--target=aarch64-w64-mingw32 -fuse-ld=lld --sysroot=" + quoteArg(sr.string()) + " " + tc.extraLinkFlags;
                        tc.ar = firstExistingExe({"llvm-ar", "ar"});
                    }
                }
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
                if (!tc.available) {
                    tc.installHint = "Install llvm-mingw (`aarch64-w64-mingw32-clang++`) or pass `--sysroot <llvm-mingw-sysroot>`.";
                }
            }
            break;
        }
        case core::TargetOS::Linux: {
            if (target.arch == core::TargetArch::Arm64) {
                tc.cxx = firstExistingExe({"aarch64-linux-gnu-g++", "aarch64-linux-gnu-clang++"});
                tc.ar = firstExistingExe({"aarch64-linux-gnu-ar", "llvm-ar", "ar"});
                tc.extraLinkFlags = "-lstdc++ -lpthread -ldl";
                if (tc.cxx.empty() && (!sr.empty() || std::filesystem::exists("/usr/aarch64-linux-gnu"))) {
                    const std::string cl = firstExistingExe({"clang++"});
                    if (!cl.empty()) {
                        tc.cxx = cl;
                        tc.isClang = true;
                        const std::string sPath = !sr.empty() ? sr.string() : "/usr/aarch64-linux-gnu";
                        tc.extraCompileFlags = "--target=aarch64-unknown-linux-gnu --sysroot=" + quoteArg(sPath);
                        tc.extraLinkFlags = "--target=aarch64-unknown-linux-gnu -fuse-ld=lld --sysroot=" + quoteArg(sPath) + " " + tc.extraLinkFlags;
                        tc.ar = firstExistingExe({"llvm-ar", "aarch64-linux-gnu-ar", "ar"});
                    }
                }
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
                if (!tc.available) {
                    tc.installHint = "Install AArch64 cross-GCC: `sudo pacman -S aarch64-linux-gnu-gcc` (Arch) or `sudo apt install g++-aarch64-linux-gnu` (Ubuntu/Debian).";
                }
            } else {
                tc.cxx = firstExistingExe({"x86_64-linux-gnu-g++", "g++", "clang++"});
                tc.ar = firstExistingExe({"x86_64-linux-gnu-ar", "ar", "llvm-ar"});
                tc.extraLinkFlags = "-lstdc++ -lpthread -ldl";
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
                if (!tc.available) tc.installHint = "Install x86_64 Linux C++ toolchain (`g++` or `clang++`).";
            }
            break;
        }
        case core::TargetOS::MacOS: {
            const std::string archFlag = (target.arch == core::TargetArch::Arm64) ? "arm64" : "x86_64";
            if (host.os == core::TargetOS::MacOS) {
                tc.cxx = firstExistingExe({"clang++"});
                tc.ar = firstExistingExe({"ar", "llvm-ar"});
                tc.isClang = true;
                tc.extraCompileFlags = "-arch " + archFlag;
                tc.extraLinkFlags = "-arch " + archFlag + " -lc++ -lpthread";
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
                if (!tc.available) tc.installHint = "Install Xcode Command Line Tools (`xcode-select --install`).";
            } else {
                if (target.arch == core::TargetArch::Arm64) {
                    tc.cxx = firstExistingExe({"oa64-clang++", "arm64-apple-darwin23-clang++", "arm64-apple-darwin22-clang++", "arm64-apple-darwin21-clang++"});
                    tc.ar = firstExistingExe({"arm64-apple-darwin23-ar", "arm64-apple-darwin22-ar", "llvm-ar", "ar"});
                } else {
                    tc.cxx = firstExistingExe({"o64-clang++", "x86_64-apple-darwin23-clang++", "x86_64-apple-darwin22-clang++", "x86_64-apple-darwin21-clang++"});
                    tc.ar = firstExistingExe({"x86_64-apple-darwin23-ar", "x86_64-apple-darwin22-ar", "llvm-ar", "ar"});
                }
                tc.isClang = true;
                tc.extraLinkFlags = "-lc++ -lpthread";
                if (tc.cxx.empty() && !sr.empty()) {
                    const std::string cl = firstExistingExe({"clang++"});
                    if (!cl.empty()) {
                        tc.cxx = cl;
                        tc.extraCompileFlags = "--target=" + target.llvmTriple() + " --sysroot=" + quoteArg(sr.string());
                        tc.extraLinkFlags = "--target=" + target.llvmTriple() + " -fuse-ld=lld --sysroot=" + quoteArg(sr.string()) + " -lc++ -lpthread";
                        tc.ar = firstExistingExe({"llvm-ar", "ar"});
                    }
                }
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
                if (!tc.available) {
                    tc.installHint = "Install osxcross (`o64-clang++` / `oa64-clang++`) or place MacOSX.sdk in `~/.kinet/sysroots/" + tName + "` / pass `--sysroot`.";
                }
            }
            break;
        }
        case core::TargetOS::Android: {
            const char* ndk = std::getenv("ANDROID_NDK_HOME");
            if (!ndk || !*ndk) ndk = std::getenv("ANDROID_NDK");
            if (ndk && *ndk) {
                const std::string prefix = (target.arch == core::TargetArch::Arm64)
                    ? "aarch64-linux-android26-clang++"
                    : "x86_64-linux-android26-clang++";
                const std::filesystem::path binDir = std::filesystem::path(ndk) / "toolchains/llvm/prebuilt/linux-x86_64/bin";
                if (std::filesystem::exists(binDir / prefix)) {
                    tc.cxx = (binDir / prefix).string();
                    tc.ar = (binDir / "llvm-ar").string();
                    tc.isClang = true;
                    tc.extraLinkFlags = "-lc++_static -lc++abi -llog -ldl";
                    tc.available = true;
                }
            }
            if (!tc.available) tc.installHint = "Set `ANDROID_NDK_HOME` to Android NDK r25+.";
            break;
        }
        case core::TargetOS::IOS: {
            if (host.os == core::TargetOS::MacOS) {
                tc.cxx = firstExistingExe({"clang++"});
                tc.ar = firstExistingExe({"ar"});
                tc.isClang = true;
                tc.extraCompileFlags = "--target=" + target.llvmTriple();
                tc.extraLinkFlags = "--target=" + target.llvmTriple() + " -lc++ -lpthread";
                tc.available = !tc.cxx.empty() && !tc.ar.empty();
            }
            if (!tc.available) tc.installHint = "Requires macOS with Xcode iOS SDK.";
            break;
        }
    }
    return tc;
}

bool CrossToolchain::buildTargetRuntime(const core::TargetSpec& target,
                                        const std::filesystem::path& sysroot,
                                        bool force,
                                        std::string& outError,
                                        std::ostream* logOut) {
    if (!force && isTargetRuntimeInstalled(target)) {
        return true;
    }

    const ResolvedToolchain tc = resolveToolchain(target, sysroot);
    if (!tc.available) {
        outError = "No cross-toolchain found for target '" + target.shortName() + "'. " + tc.installHint;
        return false;
    }

    const std::filesystem::path srcRoot = findKinetSourceDir();
    if (srcRoot.empty()) {
        outError = "Kinet source directory not found (set KINET_HOME or build from Kinet repo).";
        return false;
    }

    const std::filesystem::path outDir = targetLibDir(target);
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    if (ec) {
        outError = "Failed to create target lib dir '" + outDir.string() + "': " + ec.message();
        return false;
    }

    static std::atomic<uint64_t> tmpCounter{0};
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const uint64_t seq = tmpCounter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() /
        ("kinet_rt_build_" + target.shortName() + "_" + std::to_string(pid) + "_" + std::to_string(seq));
    std::filesystem::create_directories(tmpDir, ec);

    const std::string incFlags =
        " -I" + quoteArg((srcRoot / "libs/kinet-core/include").string()) +
        " -I" + quoteArg((srcRoot / "libs/kinet-ir/include").string()) +
        " -I" + quoteArg((srcRoot / "libs/kinet-vm/include").string()) +
        " -I" + quoteArg((srcRoot / "libs/kinet-rt/include").string());

    std::string hostDefines;
    if (target == core::TargetSpec::host()) {
#ifdef KINET_HAVE_OPENSSL
        hostDefines += " -DKINET_HAVE_OPENSSL=1";
#endif
#ifdef KINET_HAVE_LIBSODIUM
        hostDefines += " -DKINET_HAVE_LIBSODIUM=1";
#endif
    }

    const std::filesystem::path vmSrc = srcRoot / "libs/kinet-vm/src/Vm.cpp";
    const std::filesystem::path rtSrc = srcRoot / "libs/kinet-rt/src/KinetRt.cpp";
    const std::filesystem::path vmObj = tmpDir / "Vm.o";
    const std::filesystem::path rtObj = tmpDir / "KinetRt.o";
    const std::filesystem::path vmLib = outDir / "libkinet-vm.a";
    const std::filesystem::path rtLib = outDir / "libkinet-rt.a";

    auto runStep = [&](const std::string& label, const std::string& cmd) -> bool {
        if (logOut) (*logOut) << "  [" << target.shortName() << "] " << label << "...\n";
        const int rc = std::system(cmd.c_str());
        if (rc != 0) {
            outError = label + " failed for target '" + target.shortName() + "' (cmd: " + cmd + ")";
            return false;
        }
        return true;
    };

    const std::string cFlags = "-std=c++20 -O2 " + tc.extraCompileFlags + incFlags + hostDefines;

    if (!runStep("Compiling Vm.cpp", quoteArg(tc.cxx) + " " + cFlags + " -c " + quoteArg(vmSrc.string()) + " -o " + quoteArg(vmObj.string()) + " 2>&1")) {
        std::filesystem::remove_all(tmpDir, ec);
        return false;
    }
    if (!runStep("Compiling KinetRt.cpp", quoteArg(tc.cxx) + " " + cFlags + " -c " + quoteArg(rtSrc.string()) + " -o " + quoteArg(rtObj.string()) + " 2>&1")) {
        std::filesystem::remove_all(tmpDir, ec);
        return false;
    }

    std::filesystem::remove(vmLib, ec);
    std::filesystem::remove(rtLib, ec);

    if (!runStep("Archiving libkinet-vm.a", quoteArg(tc.ar) + " rcs " + quoteArg(vmLib.string()) + " " + quoteArg(vmObj.string()) + " 2>&1")) {
        std::filesystem::remove_all(tmpDir, ec);
        return false;
    }
    if (!runStep("Archiving libkinet-rt.a", quoteArg(tc.ar) + " rcs " + quoteArg(rtLib.string()) + " " + quoteArg(rtObj.string()) + " 2>&1")) {
        std::filesystem::remove_all(tmpDir, ec);
        return false;
    }

    std::filesystem::remove_all(tmpDir, ec);
    return true;
}

bool CrossToolchain::removeTargetRuntime(const core::TargetSpec& target, std::string& outError) {
    const std::filesystem::path dir = targetLibDir(target);
    if (!std::filesystem::exists(dir)) {
        outError = "Target '" + target.shortName() + "' is not installed.";
        return false;
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (ec) {
        outError = "Failed to remove '" + dir.string() + "': " + ec.message();
        return false;
    }
    return true;
}

} // namespace kinet::backend
