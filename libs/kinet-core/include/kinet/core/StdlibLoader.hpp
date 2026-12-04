#pragma once

#include "kinet/core/Diagnostics.hpp"
#include "kinet/frontend/Lexer.hpp"
#include "kinet/frontend/Parser.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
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

inline LoadedUnit loadSource(std::string filename, std::string source) {
    LoadedUnit unit;
    unit.filename = std::move(filename);
    unit.source = std::move(source);

    const auto tLex = std::chrono::steady_clock::now();
    frontend::Lexer lex(unit.source);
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

inline LoadedUnit loadFile(const std::filesystem::path& path) {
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
    return loadSource(path.filename().string(), buf.str());
}

inline std::vector<LoadedUnit> loadCoreStdlib(const std::filesystem::path& dir) {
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
    for (const auto& f : files) {
        units.push_back(loadFile(f));
    }
    return units;
}

inline bool loadAllStdlib(const std::filesystem::path& stdlibRoot,
                          const DiagnosticRenderer& renderer,
                          std::vector<LoadedUnit>& outUnits,
                          std::vector<const frontend::Program*>& outProgs) {
    outUnits = loadCoreStdlib(stdlibRoot / "kinet" / "core");
    if (outUnits.empty()) {
        std::cerr << "[FATAL] No core stdlib files found in " << (stdlibRoot / "kinet" / "core") << "\n";
        return false;
    }
    for (auto& iu : loadCoreStdlib(stdlibRoot / "kinet" / "io")) {
        outUnits.push_back(std::move(iu));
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

} // namespace kinet::core
