#pragma once

#include "kinet/core/Diagnostics.hpp"
#include "kinet/core/KarArchive.hpp"
#include "kinet/frontend/Lexer.hpp"
#include "kinet/frontend/Parser.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace kinet::core {

struct LoadedUnit {
    std::string filename;
    std::string source;
    frontend::Program program;
    std::vector<Diagnostic> diagnostics;
    bool ok = false;
    double lexMs = 0.0;
    double parseMs = 0.0;
    size_t tokenCount = 0;
};

inline double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

inline LoadedUnit loadSource(std::string filename, std::string source, uint16_t fileId = 0) {
    LoadedUnit unit;
    unit.filename = std::move(filename);
    unit.source = std::move(source);

    const auto tLex = std::chrono::steady_clock::now();
    frontend::Lexer lex(unit.source, fileId);
    const auto lexRes = lex.tokenize();
    unit.lexMs = msSince(tLex);
    unit.tokenCount = lexRes.tokens.size();

    if (!lexRes.errors.empty()) {
        for (const auto& e : lexRes.errors) {
            unit.diagnostics.push_back(Diagnostic{
                .severity = DiagSeverity::Error,
                .code = "E0001",
                .message = e.message,
                .hint = DiagnosticRenderer::inferHint(e.message),
                .filename = unit.filename,
                .span = e.span
            });
        }
        return unit;
    }

    const auto tParse = std::chrono::steady_clock::now();
    frontend::Parser parser(lexRes.tokens, unit.source);
    unit.program = parser.parseProgram();
    unit.parseMs = msSince(tParse);

    if (parser.hasErrors()) {
        for (const auto& e : parser.errors()) {
            unit.diagnostics.push_back(Diagnostic{
                .severity = DiagSeverity::Error,
                .code = "E1001",
                .message = e.message,
                .hint = DiagnosticRenderer::inferHint(e.message),
                .filename = unit.filename,
                .span = e.span
            });
        }
        return unit;
    }

    unit.ok = true;
    return unit;
}

inline LoadedUnit loadFile(const std::filesystem::path& path, uint16_t fileId = 0) {
    std::ifstream in(path);
    if (!in) {
        LoadedUnit unit;
        unit.filename = path.string();
        const int errNo = errno;
        unit.diagnostics.push_back(Diagnostic{
            .severity = DiagSeverity::Error,
            .code = "E0000",
            .message = "Cannot open file '" + path.string() + "': " + std::strerror(errNo),
            .hint = "Current directory: " + std::filesystem::current_path().string() +
                    ". Verify the path and rebuild if KINET_STDLIB_DIR changed.",
            .filename = path.string(),
            .span = {}
        });
        return unit;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    LoadedUnit unit = loadSource(path.filename().string(), buf.str(), fileId);
    unit.program.sourcePath = path.string();
    return unit;
}

inline std::vector<LoadedUnit> loadCoreStdlib(const std::filesystem::path& dir, uint16_t startFileId = 0x8000u) {
    std::vector<std::filesystem::path> files;
    if (std::filesystem::exists(dir) && std::filesystem::is_directory(dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            if (entry.is_regular_file() && entry.path().extension() == ".kn") {
                files.push_back(entry.path());
            }
        }
    }
    std::sort(files.begin(), files.end());

    std::vector<LoadedUnit> units;
    units.reserve(files.size());
    uint16_t fid = startFileId;
    for (const auto& f : files) {
        units.push_back(loadFile(f, fid++));
    }
    return units;
}

inline bool loadAllStdlib(const std::filesystem::path& stdlibRoot,
                          const DiagnosticRenderer& renderer,
                          std::vector<LoadedUnit>& outUnits,
                          std::vector<const frontend::Program*>& outProgs) {
    uint16_t nextFid = 0x8000u;
    outUnits = loadCoreStdlib(stdlibRoot / "kinet" / "core", nextFid);
    if (outUnits.empty()) {
        std::cerr << "[FATAL] No core stdlib files found in " << (stdlibRoot / "kinet" / "core") << "\n";
        return false;
    }
    nextFid = static_cast<uint16_t>(0x8000u + outUnits.size());
    for (auto& iu : loadCoreStdlib(stdlibRoot / "kinet" / "io", nextFid)) {
        outUnits.push_back(std::move(iu));
        ++nextFid;
    }
    for (auto& hu : loadCoreStdlib(stdlibRoot / "kinet" / "net" / "http", nextFid)) {
        outUnits.push_back(std::move(hu));
        ++nextFid;
    }
    for (auto& uu : loadCoreStdlib(stdlibRoot / "kinet" / "util", nextFid)) {
        outUnits.push_back(std::move(uu));
        ++nextFid;
    }
    for (auto& du : loadCoreStdlib(stdlibRoot / "kinet" / "db", nextFid)) {
        outUnits.push_back(std::move(du));
        ++nextFid;
    }
    outProgs.reserve(outUnits.size());
    for (const auto& u : outUnits) {
        if (!u.ok) {
            for (const auto& d : u.diagnostics) {
                std::cerr << renderer.render(d, u.source);
            }
            return false;
        }
        outProgs.push_back(&u.program);
    }
    return true;
}

inline bool loadAllStdlibFromKar(const std::filesystem::path& karPath,
                                 const DiagnosticRenderer& renderer,
                                 std::vector<LoadedUnit>& outUnits,
                                 std::vector<const frontend::Program*>& outProgs) {
    std::string err;
    auto arch = KarArchive::readFromFile(karPath, &err);
    if (!arch) return false;

    const auto srcEntries = arch->entriesWithPrefix("sources/");
    if (srcEntries.empty()) return false;

    // Preserve stdlib load order: core -> io -> net/http -> util -> db
    const std::string_view order[] = {
        "sources/kinet/core/",
        "sources/kinet/io/",
        "sources/kinet/net/http/",
        "sources/kinet/util/",
        "sources/kinet/db/"
    };
    uint16_t nextFid = 0x8000u;
    for (const auto& pref : order) {
        for (const KarEntry* e : srcEntries) {
            if (!e->path.starts_with(pref) || !e->path.ends_with(".kn")) continue;
            std::string src(e->data.begin(), e->data.end());
            std::string fname = std::filesystem::path(e->path).filename().string();
            LoadedUnit u = loadSource(std::move(fname), std::move(src), nextFid++);
            u.program.sourcePath = karPath.string() + "!" + e->path;
            outUnits.push_back(std::move(u));
        }
    }
    if (outUnits.empty()) return false;

    outProgs.reserve(outUnits.size());
    for (const auto& u : outUnits) {
        if (!u.ok) {
            for (const auto& d : u.diagnostics) {
                std::cerr << renderer.render(d, u.source);
            }
            return false;
        }
        outProgs.push_back(&u.program);
    }
    return true;
}

inline std::filesystem::path resolveStdlibKar(const char* argv0) {
    std::error_code ec;
    if (const char* envKar = std::getenv("KINET_STDLIB_KAR"); envKar && *envKar) {
        const std::filesystem::path p(envKar);
        if (std::filesystem::is_regular_file(p, ec)) return std::filesystem::weakly_canonical(p, ec);
    }
    std::filesystem::path exePath;
    const std::filesystem::path procExe("/proc/self/exe");
    if (std::filesystem::exists(procExe, ec)) {
        exePath = std::filesystem::read_symlink(procExe, ec);
    }
    if (exePath.empty() && argv0 && *argv0) {
        const std::filesystem::path a0(argv0);
        if (a0.is_absolute() || a0.has_parent_path()) exePath = std::filesystem::weakly_canonical(a0, ec);
    }
    if (!exePath.empty()) {
        const std::filesystem::path exeDir = exePath.parent_path();
        const std::filesystem::path cands[] = {
            exeDir / ".." / "lib" / "kinet-std.kar",
            exeDir / "kinet-std.kar"
        };
        for (const auto& c : cands) {
            if (std::filesystem::is_regular_file(c, ec)) return std::filesystem::weakly_canonical(c, ec);
        }
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path homeKar = std::filesystem::path(home) / ".kinet" / "lib" / "kinet-std.kar";
        if (std::filesystem::is_regular_file(homeKar, ec)) return std::filesystem::weakly_canonical(homeKar, ec);
    }
    return {};
}

inline std::filesystem::path resolveStdlibDir(const char* argv0,
                                              const std::filesystem::path& compileTimeFallback = {}) {
    std::error_code ec;
    auto isValidStdlib = [&](const std::filesystem::path& p) {
        return !p.empty() && std::filesystem::is_directory(p / "kinet" / "core", ec);
    };

    if (const char* envDir = std::getenv("KINET_STDLIB_DIR"); envDir && *envDir) {
        const std::filesystem::path p(envDir);
        if (isValidStdlib(p)) return std::filesystem::weakly_canonical(p, ec);
    }

    std::filesystem::path exePath;
    const std::filesystem::path procExe("/proc/self/exe");
    if (std::filesystem::exists(procExe, ec)) {
        exePath = std::filesystem::read_symlink(procExe, ec);
    }
    if (exePath.empty() && argv0 && *argv0) {
        const std::filesystem::path a0(argv0);
        if (a0.is_absolute() || a0.has_parent_path()) {
            exePath = std::filesystem::weakly_canonical(a0, ec);
        }
    }
    if (!exePath.empty()) {
        const std::filesystem::path exeDir = exePath.parent_path();
        const std::filesystem::path candidates[] = {
            exeDir / ".." / "share" / "kinet" / "stdlib",
            exeDir / ".." / "stdlib",
            exeDir / ".." / ".." / "stdlib"
        };
        for (const auto& cand : candidates) {
            if (isValidStdlib(cand)) return std::filesystem::weakly_canonical(cand, ec);
        }
    }

    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path homeStdlib = std::filesystem::path(home) / ".kinet" / "stdlib";
        if (isValidStdlib(homeStdlib)) return std::filesystem::weakly_canonical(homeStdlib, ec);
    }
#ifdef _WIN32
    if (const char* userProfile = std::getenv("USERPROFILE"); userProfile && *userProfile) {
        const std::filesystem::path winStdlib = std::filesystem::path(userProfile) / ".kinet" / "stdlib";
        if (isValidStdlib(winStdlib)) return std::filesystem::weakly_canonical(winStdlib, ec);
    }
#endif

    const std::filesystem::path sysCandidates[] = {
        "/usr/local/share/kinet/stdlib",
        "/usr/share/kinet/stdlib"
    };
    for (const auto& cand : sysCandidates) {
        if (isValidStdlib(cand)) return std::filesystem::weakly_canonical(cand, ec);
    }

    if (isValidStdlib(compileTimeFallback)) {
        return std::filesystem::weakly_canonical(compileTimeFallback, ec);
    }
    return compileTimeFallback;
}

}
