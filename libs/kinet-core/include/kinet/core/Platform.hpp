#pragma once

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <dlfcn.h>
#  include <sys/mman.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <TargetConditionals.h>
#    include <mach-o/dyld.h>
#    include <pthread.h>
#  endif
#endif

namespace kinet::core::platform {

using DynLibHandle = void*;

inline DynLibHandle openLibrary(const char* path, bool noDelete = false) noexcept {
    if (!path || !*path) return nullptr;
#if defined(_WIN32)
    (void)noDelete;
    return static_cast<DynLibHandle>(::LoadLibraryA(path));
#else
    int flags = RTLD_LAZY | RTLD_LOCAL;
#  ifdef RTLD_NODELETE
    if (noDelete) flags |= RTLD_NODELETE;
#  else
    (void)noDelete;
#  endif
    return ::dlopen(path, flags);
#endif
}

inline void* findSymbol(DynLibHandle lib, const char* name) noexcept {
    if (!name) return nullptr;
#if defined(_WIN32)
    if (!lib) return nullptr;
    return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    return ::dlsym(lib, name);
#endif
}

inline void closeLibrary(DynLibHandle lib) noexcept {
    if (!lib) return;
#if defined(_WIN32)
    ::FreeLibrary(static_cast<HMODULE>(lib));
#else
    ::dlclose(lib);
#endif
}

inline std::string envVar(const char* name);
inline std::filesystem::path homeDir();
inline std::filesystem::path executablePath(const char* argv0);

inline DynLibHandle openLibraryPortable(const std::string& libSpec, bool noDelete = false) {
    if (libSpec.empty()) {
#if defined(_WIN32)
        return static_cast<DynLibHandle>(::GetModuleHandleA(nullptr));
#else
        return RTLD_DEFAULT;
#endif
    }

    if (DynLibHandle direct = openLibrary(libSpec.c_str(), noDelete)) {
        return direct;
    }

    std::string stem = std::filesystem::path(libSpec).filename().string();
    auto stripSuffix = [](std::string& s, const std::string& suf) {
        if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
            s.erase(s.size() - suf.size());
        }
    };
    stripSuffix(stem, ".so");
    stripSuffix(stem, ".dll");
    stripSuffix(stem, ".dylib");
    if (stem.size() > 3 && stem.rfind("lib", 0) == 0) {
        stem.erase(0, 3);
    }
    if (stem.empty()) {
        return nullptr;
    }

    std::vector<std::string> names;
#if defined(_WIN32)
    names.push_back(stem + ".dll");
    names.push_back("lib" + stem + ".dll");
#elif defined(__APPLE__)
    names.push_back("lib" + stem + ".dylib");
    names.push_back(stem + ".dylib");
    names.push_back(stem + ".framework/" + stem);
#else
    names.push_back("lib" + stem + ".so");
    names.push_back(stem + ".so");
#endif

    std::vector<std::filesystem::path> trustedDirs;
    const std::string envPaths = envVar("KINET_LIB_PATH");
    if (!envPaths.empty()) {
#if defined(_WIN32)
        const char sep = ';';
#else
        const char sep = ':';
#endif
        size_t start = 0;
        while (start <= envPaths.size()) {
            size_t end = envPaths.find(sep, start);
            std::string entry = (end == std::string::npos)
                ? envPaths.substr(start)
                : envPaths.substr(start, end - start);
            if (!entry.empty()) {
                trustedDirs.emplace_back(entry);
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }

    if (const auto exe = executablePath(nullptr); !exe.empty()) {
        const auto exeDir = exe.parent_path();
        if (!exeDir.empty()) {
            trustedDirs.push_back(exeDir);
            trustedDirs.push_back(exeDir / "lib");
            trustedDirs.push_back(exeDir / "libs");
        }
    }

    std::error_code ec;
    for (const auto& dir : trustedDirs) {
        for (const auto& name : names) {
            const auto candidate = dir / name;
            if (std::filesystem::exists(candidate, ec)) {
                if (DynLibHandle h = openLibrary(candidate.string().c_str(), noDelete)) {
                    return h;
                }
            }
        }
    }

    // Try system loader paths before CWD/relative fallbacks to prevent CWD hijacking.
    for (const auto& name : names) {
        if (DynLibHandle h = openLibrary(name.c_str(), noDelete)) {
            return h;
        }
    }

    std::vector<std::filesystem::path> fallbackDirs;
    fallbackDirs.emplace_back(".");
    fallbackDirs.emplace_back("build");
    fallbackDirs.emplace_back("libs");
    fallbackDirs.emplace_back("../KinetUI/build");

    if (const auto home = homeDir(); !home.empty()) {
        fallbackDirs.push_back(home / "KinetProjects" / "KinetUI" / "build");
    }

    for (const auto& dir : fallbackDirs) {
        for (const auto& name : names) {
            const auto candidate = dir / name;
            if (std::filesystem::exists(candidate, ec)) {
                if (DynLibHandle h = openLibrary(candidate.string().c_str(), noDelete)) {
                    return h;
                }
            }
        }
    }
    return nullptr;
}

inline std::string lastLibraryError() {
#if defined(_WIN32)
    const DWORD err = ::GetLastError();
    return err == 0 ? std::string{} : ("Win32 error " + std::to_string(err));
#else
    const char* msg = ::dlerror();
    return msg ? std::string(msg) : std::string{};
#endif
}

inline void* allocExecMem(size_t size) noexcept {
    if (size == 0) return nullptr;
#if defined(_WIN32)
    return ::VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#elif defined(__APPLE__) && (TARGET_OS_IPHONE || TARGET_OS_SIMULATOR)
    // iOS W^X forbids dynamic JIT RWX mapping outside signed entitlements
    return nullptr;
#elif defined(__APPLE__)
    void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
#else
    void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

inline void freeExecMem(void* ptr, size_t size) noexcept {
    if (!ptr || size == 0) return;
#if defined(_WIN32)
    (void)size;
    ::VirtualFree(ptr, 0, MEM_RELEASE);
#else
    ::munmap(ptr, size);
#endif
}

inline void beginWriteExecMem() noexcept {
#if defined(__APPLE__) && !(TARGET_OS_IPHONE || TARGET_OS_SIMULATOR)
    ::pthread_jit_write_protect_np(0);
#endif
}

inline bool endWriteExecMem(void* ptr = nullptr, size_t size = 0) noexcept {
#if defined(_WIN32)
    if (ptr && size > 0) {
        DWORD oldProt = 0;
        return ::VirtualProtect(ptr, size, PAGE_EXECUTE_READ, &oldProt) != 0;
    }
    return true;
#elif defined(__APPLE__) && !(TARGET_OS_IPHONE || TARGET_OS_SIMULATOR)
    (void)ptr; (void)size;
    ::pthread_jit_write_protect_np(1);
    return true;
#else
    if (ptr && size > 0) {
        return ::mprotect(ptr, size, PROT_READ | PROT_EXEC) == 0;
    }
    return true;
#endif
}

inline std::string envVar(const char* name) {
    if (!name || !*name) return {};
#if defined(_WIN32)
    char buf[32768];
    const DWORD n = ::GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= sizeof(buf)) return {};
    return std::string(buf, n);
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string{};
#endif
}

inline std::filesystem::path homeDir() {
    if (const std::string h = envVar("HOME"); !h.empty()) {
        return std::filesystem::path(h);
    }
#if defined(_WIN32)
    if (const std::string up = envVar("USERPROFILE"); !up.empty()) {
        return std::filesystem::path(up);
    }
#endif
    return {};
}

inline std::filesystem::path executablePath(const char* argv0) {
    std::error_code ec;
#if defined(_WIN32)
    char buf[MAX_PATH];
    const DWORD n = ::GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(std::string(buf, n));
    }
#elif defined(__APPLE__)
    uint32_t sz = 0;
    (void)::_NSGetExecutablePath(nullptr, &sz);
    if (sz > 0) {
        std::string buf(sz, '\0');
        if (::_NSGetExecutablePath(buf.data(), &sz) == 0) {
            return std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
        }
    }
#else
    const std::filesystem::path procExe("/proc/self/exe");
    if (std::filesystem::exists(procExe, ec)) {
        return std::filesystem::read_symlink(procExe, ec);
    }
#endif
    if (argv0 && *argv0) {
        const std::filesystem::path a0(argv0);
        if (a0.is_absolute() || a0.has_parent_path()) {
            return std::filesystem::weakly_canonical(a0, ec);
        }
    }
    return {};
}

inline std::string quoteShellArg(const std::string& s) {
#if defined(_WIN32)
    std::string q = "\"";
    size_t bs = 0;
    for (const char ch : s) {
        if (ch == '\\') {
            ++bs;
        } else if (ch == '"') {
            q.append(bs * 2 + 1, '\\');
            q.push_back('"');
            bs = 0;
        } else {
            q.append(bs, '\\');
            bs = 0;
            q.push_back(ch);
        }
    }
    q.append(bs * 2, '\\');
    q += "\"";
    return q;
#else
    std::string q = "'";
    for (const char ch : s) {
        if (ch == '\'') q += "'\\''";
        else q += ch;
    }
    q += "'";
    return q;
#endif
}

}
