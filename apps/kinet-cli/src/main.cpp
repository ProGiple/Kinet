#include "kinet/backend/JitEngine.hpp"
#include "kinet/backend/LlvmAotEmitter.hpp"
#include "kinet/backend/CrossToolchain.hpp"
#include "kinet/core/Diagnostics.hpp"
#include "kinet/core/KarArchive.hpp"
#include "kinet/core/PackageFetcher.hpp"
#include "kinet/core/Platform.hpp"
#include "kinet/core/Target.hpp"
#include "kinet/core/ProjectTemplate.hpp"
#include "kinet/core/StdlibLoader.hpp"
#include "kinet/frontend/CppBridgeGen.hpp"
#include "kinet/ir/Compiler.hpp"
#include "kinet/ir/Serializer.hpp"
#include "kinet/sema/TypeChecker.hpp"
#include "kinet/vm/MarkProcessorBridge.hpp"
#include "kinet/vm/PropsExecutor.hpp"
#include "kinet/vm/Vm.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kinet::core;
using namespace kinet::frontend;
using namespace kinet::sema;
using namespace kinet::ir;
using namespace kinet::vm;
using namespace kinet::backend;

using Clock = std::chrono::steady_clock;

std::string findDefaultEntry(const BytecodeModule& mod, bool hasArgs = false) {
    return resolveEntryPoint(mod, {}, hasArgs);
}

std::string stripRuntimeErrorPrefix(std::string_view msg) {
    if (msg.starts_with("Runtime error in ")) {
        const size_t colonPos = msg.find("): ");
        if (colonPos != std::string_view::npos) {
            return std::string(msg.substr(colonPos + 3));
        }
    }
    return std::string(msg);
}

std::pair<std::string_view, std::string_view> resolveErrorUnit(
    const VmResult& res,
    const std::vector<LoadedUnit>& units,
    const std::vector<LoadedUnit>& coreUnits,
    std::string_view fallbackName,
    std::string_view fallbackSrc) {
    auto extractClassName = [](std::string_view text) -> std::string_view {
        const size_t sep = text.find("::");
        if (sep == std::string_view::npos) return {};
        std::string_view prefix = text.substr(0, sep);
        while (!prefix.empty() && (prefix.front() == ' ' || prefix.front() == '\t')) prefix.remove_prefix(1);
        const size_t space = prefix.rfind(' ');
        if (space != std::string_view::npos) prefix = prefix.substr(space + 1);
        const size_t angle = prefix.find('<');
        if (angle != std::string_view::npos) prefix = prefix.substr(0, angle);
        if (prefix.empty() || prefix.starts_with("$Lambda")) return {};
        return prefix;
    };

    std::vector<std::string_view> candidates;
    constexpr std::string_view kPrefix = "Runtime error in ";
    if (res.error.starts_with(kPrefix)) {
        std::string_view cand = extractClassName(std::string_view(res.error).substr(kPrefix.size()));
        if (!cand.empty()) candidates.push_back(cand);
    }
    for (const auto& frame : res.stackTrace) {
        std::string_view cand = extractClassName(frame);
        if (!cand.empty()) candidates.push_back(cand);
    }

    auto unitHasType = [](const LoadedUnit& u, std::string_view clsName) -> bool {
        for (const auto& d : u.program.declarations) {
            if (!d) continue;
            if (const auto* c = std::get_if<ClassDecl>(&d->node); c && c->name == clsName) return true;
        }
        return false;
    };

    for (std::string_view clsName : candidates) {
        for (const auto& u : units) {
            if (unitHasType(u, clsName)) return {u.filename, u.source};
        }
        for (const auto& u : coreUnits) {
            if (unitHasType(u, clsName)) return {u.filename, u.source};
        }
    }
    return {fallbackName, fallbackSrc};
}

void renderVmError(const DiagnosticRenderer& renderer,
                   const VmResult& res,
                   std::string_view filename,
                   std::string_view source) {
    Span errSpan{};
    auto parseLineNum = [](std::string_view text) -> uint32_t {
        const size_t pos = text.find("(line ");
        if (pos == std::string_view::npos) return 0;
        size_t i = pos + 6;
        uint32_t ln = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            ln = ln * 10u + static_cast<uint32_t>(text[i] - '0');
            ++i;
        }
        return ln;
    };
    uint32_t errLine = parseLineNum(res.error);
    if (errLine == 0 && !res.stackTrace.empty()) errLine = parseLineNum(res.stackTrace.front());
    if (errLine > 0) {
        errSpan.line = errLine;
        if (!source.empty()) {
            uint32_t curLine = 1;
            size_t lineStart = 0;
            while (lineStart < source.size() && curLine < errLine) {
                if (source[lineStart++] == '\n') ++curLine;
            }
            size_t lineEnd = lineStart;
            while (lineEnd < source.size() && source[lineEnd] != '\n' && source[lineEnd] != '\r') {
                ++lineEnd;
            }
            size_t firstNonWs = lineStart;
            while (firstNonWs < lineEnd && (source[firstNonWs] == ' ' || source[firstNonWs] == '\t')) {
                ++firstNonWs;
            }
            errSpan.column = static_cast<uint32_t>(firstNonWs - lineStart + 1);
            errSpan.length = static_cast<uint32_t>(lineEnd > firstNonWs ? lineEnd - firstNonWs : 1);
        }
    }
    const std::string cleanMsg = stripRuntimeErrorPrefix(res.error);
    std::cerr << renderer.render(Diagnostic{
        .severity = DiagSeverity::Error,
        .code = "E4001",
        .message = cleanMsg,
        .hint = !res.hint.empty() ? res.hint : DiagnosticRenderer::inferHint(cleanMsg),
        .contextLabel = "exception thrown here",
        .filename = std::string(filename),
        .span = errSpan,
        .stackTrace = res.stackTrace
    }, source);
}

int runCliCommand(const std::vector<LoadedUnit>& coreUnits,
                  const std::filesystem::path& stdlibDir,
                  const std::string& command,
                  const std::vector<std::string>& args) {
    bool useColor = true;
    bool debugMode = false;
    bool disasmMode = false;
    bool quietMode = false;
    bool emitLlvmOnly = false;
    bool forceUpdateDeps = false;
    bool cleanCache = false;
    std::optional<TargetMode> forcedMode;
    std::optional<TargetSpec> forcedTarget;
    std::string sysrootPath;
    std::string outExePath;
    DiagMode diagMode = DiagMode::Normal;
    std::string entryName;
    std::vector<std::filesystem::path> files;
    std::vector<std::string> programArgs;
    ProjectProps dynamicProps{};
    bool hasDynamicProps = false;
    bool afterDashDash = false;

    for (size_t i = 0; i < args.size(); ++i) {
        if (afterDashDash) {
            programArgs.push_back(args[i]);
            continue;
        }
        if (args[i] == "--") {
            afterDashDash = true;
        } else if (args[i] == "--no-color") {
            useColor = false;
        } else if (args[i] == "--debug") {
            debugMode = true;
        } else if (args[i] == "--disasm") {
            disasmMode = true;
        } else if (args[i] == "--quiet" || args[i] == "-q") {
            quietMode = true;
        } else if (args[i] == "--update" || args[i] == "-u") {
            forceUpdateDeps = true;
        } else if (args[i] == "--clean" || args[i] == "--no-cache") {
            cleanCache = true;
        } else if (args[i] == "--vm") {
            forcedMode = TargetMode::VM;
        } else if (args[i] == "--jit") {
            forcedMode = TargetMode::JIT;
        } else if (args[i] == "--aot") {
            forcedMode = TargetMode::AOT;
        } else if (args[i] == "--emit-llvm") {
            emitLlvmOnly = true;
            forcedMode = TargetMode::AOT;
        } else if (args[i] == "--target" && i + 1 < args.size()) {
            const std::string specStr = args[++i];
            const auto parsed = TargetSpec::parse(specStr);
            if (!parsed) {
                std::cerr << "Unknown target '" << specStr << "'. Run 'kn targets' to list supported targets.\n";
                return EXIT_FAILURE;
            }
            forcedTarget = *parsed;
        } else if (args[i] == "--sysroot" && i + 1 < args.size()) {
            sysrootPath = args[++i];
        } else if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) {
            outExePath = args[++i];
        } else if (args[i] == "--diag=compact") {
            diagMode = DiagMode::Compact;
        } else if (args[i] == "--diag=normal") {
            diagMode = DiagMode::Normal;
        } else if (args[i] == "--diag=learn") {
            diagMode = DiagMode::Learn;
        } else if (args[i] == "--entry" && i + 1 < args.size()) {
            entryName = args[++i];
        } else if (files.empty() ||
                   std::string_view(args[i]).ends_with(".kn") ||
                   std::string_view(args[i]).ends_with(".kbc")) {
            files.emplace_back(args[i]);
        } else {
            programArgs.push_back(args[i]);
        }
    }

    DiagnosticRenderer renderer(useColor, diagMode);
    if (files.empty()) {
        std::cerr << "Usage: kn " << command << " <file1.kn|file.kbc> [file2.kn ...] [--entry Class::method] [--debug] [--disasm] [--no-color]\n";
        return EXIT_FAILURE;
    }

    if (command == "run" && files.size() == 1 && files[0].extension() == ".kbc") {
        std::string loadErr;
        const auto modOpt = KbcSerializer::loadFromFile(files[0].string(), &loadErr);
        if (!modOpt) {
            std::cerr << "Failed to load .kbc: " << loadErr << '\n';
            return EXIT_FAILURE;
        }
        entryName = resolveEntryPoint(*modOpt, entryName, !programArgs.empty());
        VirtualMachine vm;
        VmConfig vmCfg{.debugTrace = debugMode, .traceOut = &std::cout, .stdoutStream = &std::cout, .programArgs = programArgs};
        const VmResult res = vm.execute(*modOpt, entryName, vmCfg);
        if (!res.ok) {
            renderVmError(renderer, res, files[0].filename().string(), {});
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    if (command == "run" && files.size() == 1 && files[0].extension() == ".kar") {
        std::string karErr;
        const auto archOpt = KarArchive::readFromFile(files[0], &karErr);
        if (!archOpt) {
            std::cerr << "Failed to load .kar: " << karErr << '\n';
            return EXIT_FAILURE;
        }
        const KarEntry* kbcEntry = archOpt->findEntry("classes.kbc");
        if (!kbcEntry) {
            std::cerr << "No 'classes.kbc' bytecode found inside " << files[0].string() << '\n';
            return EXIT_FAILURE;
        }
        std::string loadErr;
        const auto modOpt = KbcSerializer::deserialize(kbcEntry->data, &loadErr);
        if (!modOpt) {
            std::cerr << "Failed to deserialize classes.kbc from .kar: " << loadErr << '\n';
            return EXIT_FAILURE;
        }
        if (entryName.empty()) {
            if (const KarEntry* mf = archOpt->findEntry("META-INF/manifest.json")) {
                std::string mfStr(mf->data.begin(), mf->data.end());
                entryName = KarArchive::extractManifestString(mfStr, "entry");
            }
        }
        entryName = resolveEntryPoint(*modOpt, entryName, !programArgs.empty());
        VirtualMachine vm;
        VmConfig vmCfg{.debugTrace = debugMode, .traceOut = &std::cout, .stdoutStream = &std::cout, .programArgs = programArgs};
        const VmResult res = vm.execute(*modOpt, entryName, vmCfg);
        if (!res.ok) {
            renderVmError(renderer, res, files[0].filename().string(), {});
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    // Fast `.kbc` build cache for `kn run`: skips LEX/PARSE/SEMA/IR when sources & toolchain are unchanged
    std::filesystem::path runCacheFile;
    if (command == "run" && !cleanCache && !debugMode && !disasmMode && !forceUpdateDeps &&
        !files.empty() && files[0].extension() != ".kar" && files[0].extension() != ".kbc") {
        auto fnv1a = [](uint64_t& h, std::string_view data) {
            for (unsigned char c : data) {
                h ^= static_cast<uint64_t>(c);
                h *= 1099511628211ULL;
            }
        };
        uint64_t h = 14695981039346656037ULL;
        fnv1a(h, "kinet-cache-v1:");
        fnv1a(h, KINET_VERSION);
        fnv1a(h, entryName);
        if (forcedMode) fnv1a(h, std::to_string(static_cast<int>(*forcedMode)));

        std::error_code exeEc;
        if (std::filesystem::exists("/proc/self/exe", exeEc)) {
            const auto sz = std::filesystem::file_size("/proc/self/exe", exeEc);
            const auto mt = std::filesystem::last_write_time("/proc/self/exe", exeEc).time_since_epoch().count();
            fnv1a(h, std::to_string(static_cast<long long>(sz)) + ":" + std::to_string(static_cast<long long>(mt)));
        }

        std::vector<std::filesystem::path> hashFiles;
        std::filesystem::path projectRoot;
        for (const auto& f : files) {
            std::error_code ec;
            const auto cf = std::filesystem::weakly_canonical(f, ec);
            if (!cf.empty() && std::filesystem::is_regular_file(cf, ec)) {
                hashFiles.push_back(cf);
                if (projectRoot.empty()) {
                    auto cur = cf.parent_path();
                    for (int up = 0; up < 5 && !cur.empty(); ++up) {
                        const auto pCand = cur / "props.kn";
                        if (std::filesystem::is_regular_file(pCand, ec)) {
                            projectRoot = cur;
                            hashFiles.push_back(pCand);
                            break;
                        }
                        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
                        cur = cur.parent_path();
                    }
                }
            }
        }
        if (projectRoot.empty() && !hashFiles.empty()) {
            projectRoot = hashFiles.front().parent_path();
        }
        std::sort(hashFiles.begin(), hashFiles.end());
        hashFiles.erase(std::unique(hashFiles.begin(), hashFiles.end()), hashFiles.end());

        bool hashOk = !hashFiles.empty();
        for (const auto& hf : hashFiles) {
            std::ifstream ifs(hf, std::ios::binary);
            if (!ifs) { hashOk = false; break; }
            std::string buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            fnv1a(h, hf.string());
            fnv1a(h, "\0");
            fnv1a(h, buf);
            fnv1a(h, "\xFF");
        }
        if (hashOk && !projectRoot.empty()) {
            char hexBuf[17];
            std::snprintf(hexBuf, sizeof(hexBuf), "%016llx", static_cast<unsigned long long>(h));
            runCacheFile = projectRoot / "build" / ".kinet-cache" / (std::string(hexBuf) + ".kbc");
            std::error_code ec;
            if (std::filesystem::is_regular_file(runCacheFile, ec)) {
                const auto tCache = Clock::now();
                std::string cacheErr;
                if (const auto cachedModOpt = KbcSerializer::loadFromFile(runCacheFile.string(), &cacheErr)) {
                    const BytecodeModule& cachedMod = *cachedModOpt;
                    const double cacheMs = msSince(tCache);
                    const std::string resolvedEntry = resolveEntryPoint(cachedMod, entryName, !programArgs.empty());
                    if (!resolvedEntry.empty()) {
                        const auto tVm = Clock::now();
                        VirtualMachine vm;
                        VmConfig vmCfg{
                            .debugTrace = debugMode,
                            .traceOut = &std::cout,
                            .stdoutStream = &std::cout,
                            .programArgs = programArgs
                        };
                        const VmResult res = vm.execute(cachedMod, resolvedEntry, vmCfg);
                        const double vmMs = msSince(tVm);
                        std::vector<PhaseTiming> cPhases;
                        cPhases.push_back(PhaseTiming{"CACHE", cacheMs, "hit " + runCacheFile.filename().string(), true});
                        cPhases.push_back(PhaseTiming{"VM", vmMs,
                            res.ok ? (std::to_string(res.instructionsExecuted) + " ops, leaks=" + std::to_string(res.liveOwnedAfterRun))
                                   : "runtime error",
                            res.ok});
                        if (!quietMode) std::cout << renderer.renderPipelineBanner(resolvedEntry, cPhases, debugMode);
                        if (!res.ok) {
                            renderVmError(renderer, res, files.back().filename().string(), {});
                            return EXIT_FAILURE;
                        }
                        return EXIT_SUCCESS;
                    }
                }
            }
        }
    }

    std::vector<LoadedUnit> units;
    units.reserve(files.size());
    double totalLexMs = 0.0;
    double totalParseMs = 0.0;
    size_t totalTokens = 0;
    size_t totalDecls = 0;

    for (const auto& f : files) {
        const uint16_t fileId = static_cast<uint16_t>(units.size());
        LoadedUnit u = loadFile(f, fileId);
        totalLexMs += u.lexMs;
        totalParseMs += u.parseMs;
        totalTokens += u.tokenCount;
        totalDecls += u.program.declarations.size();
        if (!u.ok) {
            for (const auto& d : u.diagnostics) {
                std::cerr << renderer.render(d, u.source);
            }
            return EXIT_FAILURE;
        }
        units.push_back(std::move(u));
    }

    std::vector<std::filesystem::path> canonUserFiles;
    canonUserFiles.reserve(files.size());
    std::set<std::filesystem::path> loadedCanonFiles;
    for (const auto& f : files) {
        std::error_code ec;
        const auto cf = std::filesystem::weakly_canonical(f, ec);
        canonUserFiles.push_back(cf);
        if (!cf.empty()) loadedCanonFiles.insert(cf);
    }
    std::error_code stdlibEc;
    const auto canonStdlibDir = std::filesystem::weakly_canonical(stdlibDir, stdlibEc);
    const size_t primaryUnitIdx = units.empty() ? 0 : (units.size() - 1);

    std::vector<std::filesystem::path> unitDirs;
    for (const auto& f : files) {
        std::error_code ec;
        unitDirs.push_back(std::filesystem::weakly_canonical(f, ec).parent_path());
    }

    // Auto-discover props.kn (via *props mark, walking up from source dir, or cwd) and load `plugins` & `depends`.
    {
        std::filesystem::path propsDir;
        std::filesystem::path explicitPropsPath;
        for (size_t ui = 0; ui < units.size() && explicitPropsPath.empty(); ++ui) {
            const auto baseDir = (ui < unitDirs.size() && !unitDirs[ui].empty())
                ? unitDirs[ui]
                : std::filesystem::current_path();
            for (const auto& d : units[ui].program.declarations) {
                const auto* cls = std::get_if<ClassDecl>(&d->node);
                if (!cls) continue;
                for (const auto& m : cls->methods) {
                    for (const auto& mk : m.marks) {
                        if (mk.name != "props" && mk.name != "Props") continue;
                        if (!mk.args.empty() && mk.args.front().value) {
                            if (const auto* lit = std::get_if<LiteralExpr>(&mk.args.front().value->node);
                                lit && lit->kind == TokenKind::StringLiteral && lit->value.size() >= 2) {
                                std::filesystem::path p(lit->value.substr(1, lit->value.size() - 2));
                                if (p.is_relative()) p = baseDir / p;
                                std::error_code ec;
                                const auto cand = std::filesystem::weakly_canonical(p, ec);
                                if (!cand.empty() && std::filesystem::exists(cand, ec)) {
                                    explicitPropsPath = cand;
                                    break;
                                }
                            }
                        }
                    }
                    if (!explicitPropsPath.empty()) break;
                }
                if (!explicitPropsPath.empty()) break;
            }
        }

        auto tryLoadPropsFile = [&](const std::filesystem::path& cand) -> bool {
            std::error_code ec;
            if (cand.empty() || !std::filesystem::exists(cand, ec)) return false;
            propsDir = cand.parent_path();
            if (!loadedCanonFiles.contains(cand)) {
                const uint16_t fileId = static_cast<uint16_t>(units.size());
                LoadedUnit pu = loadFile(cand, fileId);
                if (pu.ok) {
                    totalLexMs += pu.lexMs;
                    totalParseMs += pu.parseMs;
                    totalTokens += pu.tokenCount;
                    totalDecls += pu.program.declarations.size();
                    loadedCanonFiles.insert(cand);
                    unitDirs.push_back(propsDir);
                    units.push_back(std::move(pu));
                }
            }
            return true;
        };

        if (!explicitPropsPath.empty()) {
            tryLoadPropsFile(explicitPropsPath);
        } else if (!unitDirs.empty() && !unitDirs.front().empty()) {
            std::filesystem::path cur = unitDirs.front();
            for (int up = 0; up < 16 && !cur.empty(); ++up) {
                std::error_code ec;
                const auto cand = std::filesystem::weakly_canonical(cur / "props.kn", ec);
                if (tryLoadPropsFile(cand)) break;
                if (!cur.has_parent_path() || cur.parent_path() == cur) break;
                cur = cur.parent_path();
            }
        }
        if (propsDir.empty()) {
            std::error_code ec;
            const auto cwdCand = std::filesystem::weakly_canonical(std::filesystem::current_path(ec) / "props.kn", ec);
            tryLoadPropsFile(cwdCand);
        }
        if (propsDir.empty()) {
            std::error_code ec;
            std::filesystem::path cur = std::filesystem::current_path(ec);
            for (int up = 0; up < 8 && !cur.empty(); ++up) {
                const auto cand = std::filesystem::weakly_canonical(cur / "props.kn", ec);
                if (!cand.empty() && std::filesystem::exists(cand, ec)) {
                    propsDir = cand.parent_path();
                    if (!loadedCanonFiles.contains(cand)) {
                        const uint16_t fileId = static_cast<uint16_t>(units.size());
                        LoadedUnit pu = loadFile(cand, fileId);
                        if (pu.ok) {
                            totalLexMs += pu.lexMs;
                            totalParseMs += pu.parseMs;
                            totalTokens += pu.tokenCount;
                            totalDecls += pu.program.declarations.size();
                            loadedCanonFiles.insert(cand);
                            unitDirs.push_back(propsDir);
                            units.push_back(std::move(pu));
                        }
                    }
                    break;
                }
                if (!cur.has_parent_path() || cur.parent_path() == cur) break;
                cur = cur.parent_path();
            }
        }
        // Also load any files referenced by `*props <- "path/to/props.kn"` marks.
        {
            auto tryLoadPropsMark = [&](const Mark& mk, const std::filesystem::path& baseDir) {
                if (mk.name != "props" || mk.args.empty() || !mk.args[0].value) return;
                const auto* lit = std::get_if<LiteralExpr>(&mk.args[0].value->node);
                if (!lit || lit->kind != TokenKind::StringLiteral || lit->value.size() < 2) return;
                const std::string raw(lit->value.substr(1, lit->value.size() - 2));
                std::filesystem::path p(raw);
                if (p.is_relative() && !baseDir.empty()) p = baseDir / p;
                std::error_code ec;
                const auto cand = std::filesystem::weakly_canonical(p, ec);
                if (cand.empty() || !std::filesystem::exists(cand, ec) || loadedCanonFiles.contains(cand)) return;
                if (propsDir.empty()) propsDir = cand.parent_path();
                const uint16_t fileId = static_cast<uint16_t>(units.size());
                LoadedUnit pu = loadFile(cand, fileId);
                if (pu.ok) {
                    totalLexMs += pu.lexMs;
                    totalParseMs += pu.parseMs;
                    totalTokens += pu.tokenCount;
                    totalDecls += pu.program.declarations.size();
                    loadedCanonFiles.insert(cand);
                    unitDirs.push_back(cand.parent_path());
                    units.push_back(std::move(pu));
                }
            };
            const size_t initialUnits = units.size();
            for (size_t ui = 0; ui < initialUnits; ++ui) {
                const auto baseDir = (ui < unitDirs.size() && !unitDirs[ui].empty())
                    ? unitDirs[ui]
                    : std::filesystem::current_path();
                for (const auto& decl : units[ui].program.declarations) {
                    if (const auto* cls = std::get_if<ClassDecl>(&decl->node)) {
                        for (const auto& mk : cls->marks) tryLoadPropsMark(mk, baseDir);
                        for (const auto& m : cls->methods) {
                            for (const auto& mk : m.marks) tryLoadPropsMark(mk, baseDir);
                        }
                    } else if (const auto* m = std::get_if<MethodDecl>(&decl->node)) {
                        for (const auto& mk : m->marks) tryLoadPropsMark(mk, baseDir);
                    }
                }
            }
        }
        if (propsDir.empty() && !unitDirs.empty()) propsDir = unitDirs.front();

        std::vector<const Program*> preProgs;
        preProgs.reserve(units.size());
        for (const auto& u : units) preProgs.push_back(&u.program);
        ProjectProps preProps = TypeChecker::parseProps(preProgs);
        {
            std::vector<const Program*> coreProgPtrs;
            coreProgPtrs.reserve(coreUnits.size());
            for (const auto& cu : coreUnits) coreProgPtrs.push_back(&cu.program);
            std::string propsErr;
            PropsExecOptions peo;
            if (forcedTarget) peo.target = *forcedTarget;
            if (!executeProps(coreProgPtrs, preProgs, preProps, &propsErr, peo)) {
                std::cerr << renderer.render(Diagnostic{
                    .severity = DiagSeverity::Error,
                    .code = "E1001",
                    .message = propsErr,
                    .hint = "Check dynamic expressions and types inside your `props` block",
                    .contextLabel = "props.kn execution failed",
                    .filename = "props.kn",
                }, "");
                return EXIT_FAILURE;
            }
            dynamicProps = preProps;
            hasDynamicProps = true;
        }

        std::set<std::string> visitedExtraSpecs;
        auto isIgnoredPackageEntry = [](const std::filesystem::path& p) {
            const std::string name = p.filename().string();
            return name == ".git" || name == ".kinet" || name == "build" ||
                   name == "tests" || name == "test" ||
                   name == "examples" || name == "example";
        };

        auto loadExtraPath = [&](auto& self,
                                 const std::string& rawPath,
                                 const std::filesystem::path& basePropsDir,
                                 const std::vector<std::string>& repos) -> bool {
            if (rawPath.empty()) return true;
            const std::string visitKey = basePropsDir.string() + "::" + rawPath;
            if (!visitedExtraSpecs.insert(visitKey).second) return true;

            std::error_code ec;
            std::filesystem::path p;
            const PackageSpec spec = parsePackageSpec(rawPath, basePropsDir, repos);
            if (spec.isRemote) {
                std::string fetchErr;
                if (!fetchRemotePackage(spec, propsDir, forceUpdateDeps, quietMode, p, fetchErr)) {
                    std::cerr << renderer.render(Diagnostic{
                        .severity = DiagSeverity::Error,
                        .code = "E1002",
                        .message = fetchErr,
                        .hint = "Check repository URL, branch/tag name, network access, or run `kn install --update`",
                        .filename = (basePropsDir / "props.kn").string()
                    }, "");
                    return false;
                }
            } else {
                p = std::filesystem::path(rawPath);
                if (p.is_relative() && !basePropsDir.empty()) p = basePropsDir / p;
            }

            p = std::filesystem::weakly_canonical(p, ec);
            if (p.empty() || !std::filesystem::exists(p, ec)) return true;

            auto tryAddFile = [&](const std::filesystem::path& fp) {
                const auto cf = std::filesystem::weakly_canonical(fp, ec);
                if (cf.empty() || loadedCanonFiles.contains(cf)) return;
                if (!canonStdlibDir.empty() && cf.string().starts_with(canonStdlibDir.string())) return;
                const uint16_t fileId = static_cast<uint16_t>(units.size());
                LoadedUnit dep = loadFile(cf, fileId);
                if (!dep.ok) return;
                totalLexMs += dep.lexMs;
                totalParseMs += dep.parseMs;
                totalTokens += dep.tokenCount;
                totalDecls += dep.program.declarations.size();
                loadedCanonFiles.insert(cf);
                unitDirs.push_back(cf.parent_path());
                units.push_back(std::move(dep));
            };

            auto loadKarPackage = [&](const std::filesystem::path& karPath) {
                std::string kerr;
                const auto arch = KarArchive::readFromFile(karPath, &kerr);
                if (!arch) return false;
                for (const KarEntry* e : arch->entriesWithPrefix("sources/")) {
                    if (!e->path.ends_with(".kn")) continue;
                    std::string src(e->data.begin(), e->data.end());
                    const uint16_t fileId = static_cast<uint16_t>(units.size());
                    LoadedUnit dep = loadSource(std::filesystem::path(e->path).filename().string(), std::move(src), fileId);
                    if (!dep.ok) continue;
                    dep.program.sourcePath = karPath.string() + "!" + e->path;
                    totalLexMs += dep.lexMs;
                    totalParseMs += dep.parseMs;
                    totalTokens += dep.tokenCount;
                    totalDecls += dep.program.declarations.size();
                    unitDirs.push_back(karPath.parent_path());
                    units.push_back(std::move(dep));
                }
                return true;
            };

            if (std::filesystem::is_regular_file(p, ec) && p.extension() == ".kar") {
                loadKarPackage(p);
            } else if (std::filesystem::is_regular_file(p, ec) && p.extension() == ".kn") {
                tryAddFile(p);
            } else if (std::filesystem::is_directory(p, ec)) {
                // Check if package has its own props.kn for transitive dependencies.
                const auto subPropsPath = p / "props.kn";
                if (std::filesystem::is_regular_file(subPropsPath, ec)) {
                    LoadedUnit subPropsUnit = loadFile(subPropsPath, 0);
                    if (subPropsUnit.ok) {
                        const ProjectProps subProps = TypeChecker::parseProps({&subPropsUnit.program});
                        for (const auto& plug : subProps.plugins) {
                            if (!self(self, plug, p, subProps.repositories)) return false;
                        }
                        for (const auto& dep : subProps.depends) {
                            if (!self(self, dep, p, subProps.repositories)) return false;
                        }
                        for (const auto& sh : subProps.shade) {
                            if (!self(self, sh, p, subProps.repositories)) return false;
                        }
                        if (command == "run") {
                            for (const auto& ro : subProps.runtimeOnly) {
                                if (!self(self, ro, p, subProps.repositories)) return false;
                            }
                        }
                    }
                }

                for (auto it = std::filesystem::recursive_directory_iterator(p, ec);
                     it != std::filesystem::recursive_directory_iterator();
                     ++it) {
                    if (it->is_directory(ec) && isIgnoredPackageEntry(it->path())) {
                        it.disable_recursion_pending();
                        continue;
                    }
                    if (it->is_regular_file(ec) &&
                        it->path().extension() == ".kn" &&
                        it->path().filename() != "props.kn") {
                        tryAddFile(it->path());
                    }
                }
            }
            return true;
        };

        auto isTestOrExampleMode = [&]() {
            for (const auto& f : files) {
                const std::string s = f.generic_string();
                if (s.find("/test/") != std::string::npos || s.find("/tests/") != std::string::npos ||
                    s.find("/example/") != std::string::npos || s.find("/examples/") != std::string::npos ||
                    s.starts_with("test/") || s.starts_with("tests/") ||
                    s.starts_with("example/") || s.starts_with("examples/")) {
                    return true;
                }
            }
            return false;
        }();
        const bool isRunCmd = (command == "run");
        const bool isCompileCmd = (command == "check" || command == "build");

        auto tryAddLocalKnFile = [&](const std::filesystem::path& fp) {
            std::error_code ec;
            const auto cf = std::filesystem::weakly_canonical(fp, ec);
            if (cf.empty() || loadedCanonFiles.contains(cf)) return;
            if (!canonStdlibDir.empty() && cf.string().starts_with(canonStdlibDir.string())) return;
            const uint16_t fileId = static_cast<uint16_t>(units.size());
            LoadedUnit dep = loadFile(cf, fileId);
            if (!dep.ok) return;
            totalLexMs += dep.lexMs;
            totalParseMs += dep.parseMs;
            totalTokens += dep.tokenCount;
            totalDecls += dep.program.declarations.size();
            loadedCanonFiles.insert(cf);
            unitDirs.push_back(cf.parent_path());
            units.push_back(std::move(dep));
        };

        // Auto-load project's own `src/*.kn` when props.kn is present so `kn run examples/Demo.kn` works directly.
        if (!propsDir.empty()) {
            std::error_code ec;
            const auto selfSrcDir = propsDir / "src";
            if (std::filesystem::is_directory(selfSrcDir, ec)) {
                std::vector<std::filesystem::path> selfSrcFiles;
                for (auto it = std::filesystem::recursive_directory_iterator(selfSrcDir, ec);
                     it != std::filesystem::recursive_directory_iterator(); ++it) {
                    if (it->is_regular_file(ec) && it->path().extension() == ".kn" &&
                        it->path().filename() != "props.kn") {
                        selfSrcFiles.push_back(it->path());
                    }
                }
                std::sort(selfSrcFiles.begin(), selfSrcFiles.end());
                for (const auto& sf : selfSrcFiles) tryAddLocalKnFile(sf);
            }
        }

        for (const auto& plug : preProps.plugins) {
            if (!loadExtraPath(loadExtraPath, plug, propsDir, preProps.repositories)) return EXIT_FAILURE;
        }
        for (const auto& dep : preProps.depends) {
            if (!loadExtraPath(loadExtraPath, dep, propsDir, preProps.repositories)) return EXIT_FAILURE;
        }
        for (const auto& sh : preProps.shade) {
            if (!loadExtraPath(loadExtraPath, sh, propsDir, preProps.repositories)) return EXIT_FAILURE;
        }
        if (isCompileCmd) {
            for (const auto& co : preProps.compileOnly) {
                if (!loadExtraPath(loadExtraPath, co, propsDir, preProps.repositories)) return EXIT_FAILURE;
            }
        }
        if (isRunCmd) {
            for (const auto& ro : preProps.runtimeOnly) {
                if (!loadExtraPath(loadExtraPath, ro, propsDir, preProps.repositories)) return EXIT_FAILURE;
            }
        }
        if (isTestOrExampleMode) {
            for (const auto& td : preProps.testDepends) {
                if (!loadExtraPath(loadExtraPath, td, propsDir, preProps.repositories)) return EXIT_FAILURE;
            }
        }
    }

    {
        auto joinNs = [](const std::vector<std::string_view>& segs, size_t count) {
            std::string s;
            for (size_t i = 0; i < count; ++i) {
                if (i > 0) s.push_back('.');
                s.append(segs[i]);
            }
            return s;
        };
        std::set<std::string> scannedKeys;
        for (size_t ui = 0; ui < units.size(); ++ui) {
            const auto baseDir = (ui < unitDirs.size() && !unitDirs[ui].empty())
                ? unitDirs[ui]
                : std::filesystem::current_path();
            const size_t impCount = units[ui].program.imports.size();
            for (size_t ii = 0; ii < impCount; ++ii) {
                const auto& imp = units[ui].program.imports[ii];
                if (imp.isForeign || imp.path.empty()) continue;
                const size_t nsCount = imp.isWildcard ? imp.path.size() : (imp.path.size() > 0 ? imp.path.size() - 1 : 0);
                const std::string targetNs = joinNs(imp.path, nsCount);
                auto isStdlibNs = [](const std::string& ns) {
                    return ns == "kinet" ||
                           ns == "kinet.core" || ns.starts_with("kinet.core.") ||
                           ns == "kinet.util" || ns.starts_with("kinet.util.") ||
                           ns == "kinet.io" || ns.starts_with("kinet.io.") ||
                           ns == "kinet.net" || ns.starts_with("kinet.net.") ||
                           ns == "kinet.db" || ns.starts_with("kinet.db.");
                };
                if (isStdlibNs(targetNs)) continue;

                const std::string scanKey = baseDir.string() + "|" + targetNs + "|" +
                    (imp.isRecursiveWildcard ? std::string("**")
                     : (imp.isWildcard ? std::string("*")
                        : ("file:" + std::string(imp.path.back()))));
                if (!scannedKeys.insert(scanKey).second) continue;

                std::vector<std::filesystem::path> searchDirs;
                searchDirs.push_back(baseDir);
                {
                    std::error_code cwdEc;
                    const auto cwd = std::filesystem::current_path(cwdEc);
                    if (!cwd.empty() && cwd != baseDir) searchDirs.push_back(cwd);
                }
                if (!targetNs.empty()) {
                    std::filesystem::path nsRel;
                    for (size_t k = 0; k < nsCount; ++k) nsRel /= std::string(imp.path[k]);
                    std::filesystem::path cur = baseDir;
                    for (int up = 0; up < 8 && !cur.empty(); ++up) {
                        searchDirs.push_back(cur / nsRel);
                        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
                        cur = cur.parent_path();
                    }
                    std::error_code cwdEc;
                    std::filesystem::path cwdCur = std::filesystem::current_path(cwdEc);
                    for (int up = 0; up < 8 && !cwdCur.empty(); ++up) {
                        searchDirs.push_back(cwdCur / nsRel);
                        if (!cwdCur.has_parent_path() || cwdCur.parent_path() == cwdCur) break;
                        cwdCur = cwdCur.parent_path();
                    }
                }

                auto tryLoadCand = [&](const std::filesystem::path& candPath) {
                    std::error_code ec;
                    if (!imp.isWildcard && !imp.isRecursiveWildcard && candPath.stem() != imp.path.back()) return;
                    const auto candCanon = std::filesystem::weakly_canonical(candPath, ec);
                    if (candCanon.empty() || loadedCanonFiles.contains(candCanon)) return;
                    if (!canonStdlibDir.empty() && candCanon.string().starts_with(canonStdlibDir.string())) return;

                    const uint16_t fileId = static_cast<uint16_t>(units.size());
                    LoadedUnit dep = loadFile(candCanon, fileId);
                    if (!dep.ok) return;
                    const std::string depNs = joinNs(dep.program.namespacePath, dep.program.namespacePath.size());
                    const std::string fullImpNs = joinNs(imp.path, imp.path.size());
                    const bool isExactFile = !imp.isWildcard && !imp.isRecursiveWildcard && candPath.stem() == imp.path.back();
                    bool nsMatches = false;
                    if (imp.isRecursiveWildcard) {
                        nsMatches = targetNs.empty() || depNs == targetNs || depNs.starts_with(targetNs + ".");
                    } else {
                        nsMatches = (depNs == targetNs) ||
                                    (isExactFile && (depNs == fullImpNs || (targetNs.empty() && depNs.empty())));
                    }
                    if (!nsMatches) return;

                    totalLexMs += dep.lexMs;
                    totalParseMs += dep.parseMs;
                    totalTokens += dep.tokenCount;
                    totalDecls += dep.program.declarations.size();
                    loadedCanonFiles.insert(candCanon);
                    unitDirs.push_back(candCanon.parent_path());
                    units.push_back(std::move(dep));
                };

                for (const auto& sdir : searchDirs) {
                    std::error_code ec;
                    if (!std::filesystem::exists(sdir, ec) || !std::filesystem::is_directory(sdir, ec)) continue;
                    if (imp.isRecursiveWildcard) {
                        for (auto it = std::filesystem::recursive_directory_iterator(sdir, ec);
                             it != std::filesystem::recursive_directory_iterator();
                             ++it) {
                            if (it->is_regular_file(ec) && it->path().extension() == ".kn") {
                                tryLoadCand(it->path());
                            }
                        }
                    } else {
                        for (const auto& entry : std::filesystem::directory_iterator(sdir, ec)) {
                            if (entry.is_regular_file(ec) && entry.path().extension() == ".kn") {
                                tryLoadCand(entry.path());
                            }
                        }
                    }
                }
            }
        }
    }

    std::vector<const Program*> allProgs;
    allProgs.reserve(coreUnits.size() + units.size());
    for (const auto& cu : coreUnits) {
        std::error_code ec;
        const auto cuCanon = std::filesystem::weakly_canonical(cu.filename, ec);
        bool overriddenByUser = false;
        for (const auto& uf : canonUserFiles) {
            if (uf.empty()) continue;
            if (cuCanon == uf) {
                overriddenByUser = true;
                break;
            }
            if (!canonStdlibDir.empty() &&
                uf.string().starts_with(canonStdlibDir.string()) &&
                cu.filename == uf.filename().string()) {
                overriddenByUser = true;
                break;
            }
        }
        if (!overriddenByUser) allProgs.push_back(&cu.program);
    }
    for (const auto& u : units) allProgs.push_back(&u.program);

    const auto tSema = Clock::now();
    TypeChecker checker;
    if (forcedTarget) checker.setTarget(*forcedTarget);
    checker.marks().setStrictUnknownMarks(true);
    attachNativeMarkProcessors(checker);
    SemaContext sema = checker.analyze(allProgs);
    if (hasDynamicProps) {
        sema.props = dynamicProps;
    }
    const double semaMs = msSince(tSema);

    const std::string_view primarySrc = units[primaryUnitIdx].source;
    const std::string& primaryName = units[primaryUnitIdx].filename;

    for (const auto& d : sema.diagnostics) {
        const LoadedUnit* diagUnit = nullptr;
        if (d.span.fileId >= 0x8000u && (d.span.fileId - 0x8000u) < coreUnits.size()) {
            diagUnit = &coreUnits[d.span.fileId - 0x8000u];
        } else {
            const size_t uIdx = (d.span.fileId < units.size()) ? d.span.fileId : (units.size() - 1);
            diagUnit = &units[uIdx];
        }
        const std::string_view diagSrc = diagUnit->source;
        const std::string& diagName = diagUnit->filename;
        Diagnostic diag{
            .severity = d.isWarning ? DiagSeverity::Warning : DiagSeverity::Error,
            .code = d.isWarning ? "W2001" : "E2001",
            .message = d.message,
            .hint = DiagnosticRenderer::inferHint(d.message),
            .contextLabel = d.contextLabel,
            .filename = diagName,
            .span = d.span,
            .secondarySpan = d.secondarySpan,
            .secondaryLabel = d.secondaryLabel
        };
        std::cerr << renderer.render(diag, diagSrc);
    }

    std::vector<PhaseTiming> phases;
    phases.push_back(PhaseTiming{"LEX",   totalLexMs,   std::to_string(totalTokens) + " tokens", true});
    phases.push_back(PhaseTiming{"PARSE", totalParseMs, std::to_string(totalDecls) + " top-level decls", true});
    phases.push_back(PhaseTiming{"SEMA",  semaMs,       std::to_string(sema.classes.size()) + " types verified", !sema.hasErrors()});

    if (sema.hasErrors()) {
        std::cerr << renderer.renderPipelineBanner(primaryName, phases, debugMode);
        return EXIT_FAILURE;
    }

    if (command == "check") {
        if (!quietMode) std::cout << renderer.renderPipelineBanner(primaryName, phases, debugMode);
        return EXIT_SUCCESS;
    }

    if (entryName.empty() && !sema.props.entry.empty()) {
        entryName = sema.props.entry;
    }
    if (outExePath.empty() && !sema.props.output.empty()) {
        outExePath = sema.props.output;
    }

    if (command == "build") {
        std::vector<const Program*> userProgs;
        userProgs.reserve(units.size());
        for (const auto& u : units) userProgs.push_back(&u.program);
        const auto tIr = Clock::now();
        Compiler compiler;
        const CompileResult compiled = compiler.compile(userProgs, sema);
        const double irMs = msSince(tIr);
        if (!compiled.ok()) {
            for (const auto& e : compiled.errors) {
                std::cerr << renderer.render(Diagnostic{
                    .severity = DiagSeverity::Error, .code = "E3001", .message = e.message,
                    .filename = primaryName, .span = e.span
                }, primarySrc);
            }
            return EXIT_FAILURE;
        }
        const TargetMode mode = forcedMode.value_or(sema.props.targetMode);
        if (mode == TargetMode::AOT) {
            if (entryName.empty()) entryName = findDefaultEntry(compiled.module);
            if (entryName.empty()) {
                std::cerr << "No entry point found for AOT build (define 'main' or pass --entry Class::method)\n";
                return EXIT_FAILURE;
            }
            const TargetSpec effTarget = forcedTarget.value_or(checker.target());
            const std::string defaultExt = emitLlvmOnly ? ".ll" : (effTarget.os == TargetOS::Windows ? ".exe" : "");
            const std::filesystem::path outExe = outExePath.empty()
                ? std::filesystem::path(files.back().stem().string() + defaultExt)
                : std::filesystem::path(outExePath);
            if (const auto parent = outExe.parent_path(); !parent.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(parent, ec);
            }
            AotBuildOptions aotOpts;
            aotOpts.emitLlvmOnly = emitLlvmOnly;
            aotOpts.target = effTarget;
            if (!sysrootPath.empty()) aotOpts.sysroot = sysrootPath;
            else if (!sema.props.sysroot.empty()) aotOpts.sysroot = sema.props.sysroot;
            const auto tAot = Clock::now();
            const AotBuildResult aotRes = LlvmAotEmitter::buildExecutable(compiled.module, entryName, outExe, aotOpts);
            const double aotMs = msSince(tAot);
            if (!aotRes.ok) {
                std::cerr << "AOT build failed: " << aotRes.error << '\n';
                return EXIT_FAILURE;
            }
            phases.push_back(PhaseTiming{
                "AOT", irMs + aotMs,
                std::string(aotRes.usedLlvmNative ? "llvm-native -> " : "standalone -> ") + aotRes.outputPath.string(),
                true
            });
            if (!quietMode) std::cout << renderer.renderPipelineBanner(aotRes.outputPath.string(), phases, debugMode);
            return EXIT_SUCCESS;
        }
        const std::string outPath = outExePath.empty() ? (files.back().stem().string() + ".kbc") : outExePath;
        if (const auto parent = std::filesystem::path(outPath).parent_path(); !parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
        }
        if (!KbcSerializer::saveToFile(outPath, compiled.module)) {
            std::cerr << "Failed to write " << outPath << '\n';
            return EXIT_FAILURE;
        }
        phases.push_back(PhaseTiming{"BUILD", irMs, "wrote " + outPath, true});
        if (!quietMode) std::cout << renderer.renderPipelineBanner(outPath, phases, debugMode);
        return EXIT_SUCCESS;
    }

    std::vector<const Program*> userProgs;
    userProgs.reserve(units.size());
    for (const auto& u : units) userProgs.push_back(&u.program);

    const auto tIr = Clock::now();
    Compiler compiler;
    const CompileResult compiled = compiler.compile(userProgs, sema);
    const double irMs = msSince(tIr);

    if (!compiled.ok()) {
        for (const auto& e : compiled.errors) {
            std::cerr << renderer.render(Diagnostic{
                .severity = DiagSeverity::Error,
                .code = "E3001",
                .message = e.message,
                .hint = DiagnosticRenderer::inferHint(e.message),
                .filename = primaryName,
                .span = e.span
            }, primarySrc);
        }
        phases.push_back(PhaseTiming{"IR", irMs, "compile failed", false});
        std::cerr << renderer.renderPipelineBanner(primaryName, phases, debugMode);
        return EXIT_FAILURE;
    }

    phases.push_back(PhaseTiming{"IR", irMs, std::to_string(compiled.module.functions.size()) + " chunks", true});

    if (!runCacheFile.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(runCacheFile.parent_path(), ec);
        (void)KbcSerializer::saveToFile(runCacheFile.string(), compiled.module);
    }

    entryName = resolveEntryPoint(compiled.module, entryName, !programArgs.empty());
    if (entryName.empty()) {
        std::cerr << renderer.render(Diagnostic{
            .severity = DiagSeverity::Error,
            .code = "E4000",
            .message = "No entry point found (define 'main' or pass --entry Class::method)",
            .hint = "Example: kn run app.kn --entry App::main",
            .filename = primaryName,
            .span = {}
        }, {});
        return EXIT_FAILURE;
    }

    if (disasmMode) {
        std::cout << disassemble(compiled.module) << "\n";
    }

    const TargetMode mode = forcedMode.value_or(sema.props.targetMode);
    if (mode == TargetMode::JIT) {
        const auto tJit = Clock::now();
        JitEngine jit;
        const JitResult jres = jit.execute(compiled.module, entryName, programArgs);
        const double jitMs = msSince(tJit);
        phases.push_back(PhaseTiming{
            "JIT", jitMs,
            (jres.usedNativeJit ? ("native x86-64 (" + std::to_string(jres.codeBytes) + "B)") : std::string("vm-fallback")) +
                ", leaks=" + std::to_string(jres.liveOwnedAfterRun),
            jres.ok
        });
        if (!quietMode) std::cout << renderer.renderPipelineBanner(entryName, phases, debugMode);
        for (const auto& line : jres.output) std::cout << line << '\n';
        if (!jres.ok) {
            std::cerr << renderer.render(Diagnostic{
                .severity = DiagSeverity::Error,
                .code = "E4001",
                .message = stripRuntimeErrorPrefix(jres.error),
                .hint = DiagnosticRenderer::inferHint(jres.error),
                .contextLabel = "JIT runtime trap",
                .filename = primaryName,
                .span = {}
            }, {});
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    if (mode == TargetMode::AOT) {
        const std::filesystem::path tmpExe = std::filesystem::temp_directory_path() / ("kinet_aot_" + std::to_string(Clock::now().time_since_epoch().count()));
        AotBuildOptions aotOpts;
        aotOpts.target = forcedTarget.value_or(checker.target());
        if (!sysrootPath.empty()) aotOpts.sysroot = sysrootPath;
        else if (!sema.props.sysroot.empty()) aotOpts.sysroot = sema.props.sysroot;
        const auto tAot = Clock::now();
        const AotBuildResult aotRes = LlvmAotEmitter::buildExecutable(compiled.module, entryName, tmpExe, aotOpts);
        const double aotMs = msSince(tAot);
        if (!aotRes.ok) {
            std::cerr << "AOT failed: " << aotRes.error << '\n';
            return EXIT_FAILURE;
        }
        phases.push_back(PhaseTiming{
            "AOT", aotMs,
            aotRes.usedLlvmNative ? "llvm-native ELF" : "standalone ELF",
            true
        });
        if (!quietMode) std::cout << renderer.renderPipelineBanner(entryName, phases, debugMode);
        std::string aotCmd = kinet::core::platform::quoteShellArg(tmpExe.string());
        for (const auto& pa : programArgs) {
            aotCmd += " ";
            aotCmd += kinet::core::platform::quoteShellArg(pa);
        }
        const int rc = std::system(aotCmd.c_str());
        std::error_code ec;
        std::filesystem::remove(tmpExe, ec);
        return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    const auto tVm = Clock::now();
    VirtualMachine vm;
    VmConfig vmCfg{
        .debugTrace = debugMode,
        .traceOut = &std::cout,
        .stdoutStream = &std::cout,
        .programArgs = programArgs,
        .initialGcThreshold = static_cast<size_t>(std::max(16, sema.props.gcThreshold)),
        .target = forcedTarget.value_or(checker.target())
    };
    const VmResult res = vm.execute(compiled.module, entryName, vmCfg);
    const double vmMs = msSince(tVm);

    phases.push_back(PhaseTiming{
        "VM", vmMs,
        res.ok
            ? (std::to_string(res.instructionsExecuted) + " ops, leaks=" + std::to_string(res.liveOwnedAfterRun))
            : (std::to_string(res.instructionsExecuted) + " ops, runtime error"),
        res.ok
    });

    if (!quietMode) std::cout << renderer.renderPipelineBanner(entryName, phases, debugMode);

    if (!res.ok) {
        const auto [errFile, errSrc] = resolveErrorUnit(res, units, coreUnits, primaryName, primarySrc);
        renderVmError(renderer, res, errFile, errSrc);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

void printCliUsage(std::ostream& out) {
    out << "Kinet CLI v" << KINET_VERSION << "\n"
        << "Usage:\n"
        << "  kn <command> [arguments] [options]\n"
        << "  kn help <command>\n"
        << "  kn <command> --help | -h\n\n"
        << "Project & Execution:\n"
        << "  init       Scaffold a new Kinet project (props.kn, src/main.kn, AGENTS.md, .gitignore)\n"
        << "  run        Run .kn source files, a .kbc bytecode file, or a .kar archive\n"
        << "  build      Compile to .kbc bytecode, LLVM IR (.ll), or native AOT executable\n"
        << "  check      Type-check and analyze Kinet source files without running\n"
        << "  clean      Remove build artifacts (and optional .kinet cache)\n\n"
        << "Packages & Toolchains:\n"
        << "  install    Fetch and cache Git dependencies declared in props.kn\n"
        << "  pack       Bundle a project (or stdlib) into a portable .kar archive\n"
        << "  targets    List supported cross-compilation targets\n"
        << "  target     Inspect, check, or set up a cross-compilation target\n\n"
        << "FFI & Developer Tools:\n"
        << "  bind       Generate C++/Kinet bindings from a C/C++ header file\n"
        << "  cpp        Build a C++ native library and generate Kinet bindings\n"
        << "  doc        Inspect stdlib API documentation for a module or symbol\n"
        << "  lsp        Start the built-in Language Server Protocol server (stdio)\n"
        << "  keywords   Print lexer keywords and primitive type names\n\n"
        << "General:\n"
        << "  version    Show Kinet version and backend information\n"
        << "  help       Show general or per-command help (e.g. kn help run)\n"
        << "  --explain  Explain a compiler diagnostic code (e.g. kn --explain E1001)\n\n"
        << "Global Options:\n"
        << "  --no-color   Disable ANSI colors in CLI output and diagnostics\n"
        << "  -h, --help   Show help for the CLI or a specific command\n";
}

bool printCommandHelp(std::ostream& out, std::string_view topic) {
    if (topic == "init") {
        out << "kn init — Scaffold a new Kinet project\n\n"
            << "Usage:\n"
            << "  kn init [dir] [options]\n\n"
            << "Arguments:\n"
            << "  [dir]         Target directory to initialize (default: current directory)\n\n"
            << "Options:\n"
            << "  --force, -f   Overwrite existing scaffold files if present\n"
            << "  --no-color    Disable colored output\n\n"
            << "Creates:\n"
            << "  props.kn, src/main.kn, AGENTS.md, .gitignore\n\n"
            << "Examples:\n"
            << "  kn init\n"
            << "  kn init my-app\n"
            << "  kn init my-app --force\n";
        return true;
    }
    if (topic == "run") {
        out << "kn run — Compile (with cache) and execute a Kinet program\n\n"
            << "Usage:\n"
            << "  kn run <file1.kn|app.kbc|app.kar> [file2.kn ...] [options]\n\n"
            << "Arguments:\n"
            << "  <files...>        One or more .kn source files, a .kbc bytecode file, or a .kar archive\n\n"
            << "Execution Backend:\n"
            << "  --vm              Execute on the Kinet bytecode VM (default)\n"
            << "  --jit             Execute using the native x86-64 JIT engine\n"
            << "  --aot             Compile via LLVM IR to a native executable and run it\n"
            << "  --emit-llvm       Emit LLVM IR (.ll) without running\n"
            << "  --target <T>      Cross-compilation target triple/short name (see `kn targets`)\n"
            << "  --sysroot <P>     Custom sysroot path for cross-compilation\n\n"
            << "Options:\n"
            << "  --entry <C::m>    Explicit entry point (default: auto-detect main)\n"
            << "  --clean, --no-cache  Bypass and rebuild the cached .kbc bytecode\n"
            << "  --update, -u      Force-update cached remote Git dependencies before running\n"
            << "  --diag=compact|normal|learn  Select diagnostic formatting style\n"
            << "  --debug           Print debug information during compilation/execution\n"
            << "  --disasm          Print compiled bytecode disassembly\n"
            << "  -q, --quiet       Suppress informational messages\n"
            << "  --no-color        Disable colored output\n\n"
            << "Examples:\n"
            << "  kn run src/main.kn\n"
            << "  kn run src/main.kn --jit\n"
            << "  kn run src/main.kn --aot --entry App::main\n"
            << "  kn run src/main.kn --clean --debug\n";
        return true;
    }
    if (topic == "build") {
        out << "kn build — Compile Kinet sources to bytecode, LLVM IR, or native binary\n\n"
            << "Usage:\n"
            << "  kn build <file1.kn> [file2.kn ...] [options]\n\n"
            << "Arguments:\n"
            << "  <files...>        One or more .kn source files to compile\n\n"
            << "Options:\n"
            << "  --vm              Emit .kbc bytecode (default)\n"
            << "  --jit             Use JIT compilation target mode\n"
            << "  --aot             Compile via LLVM IR to a standalone native executable\n"
            << "  --emit-llvm       Write LLVM IR (.ll) text output instead of linking\n"
            << "  --target <T>      Target platform (e.g. linux-x64, windows-x64; see `kn targets`)\n"
            << "  --sysroot <P>     Custom sysroot path for cross-compilation\n"
            << "  -o, --out <path>  Output file path\n"
            << "  --entry <C::m>    Explicit entry point (default: auto-detect main)\n"
            << "  --update, -u      Force-update cached remote Git dependencies before building\n"
            << "  --diag=compact|normal|learn  Select diagnostic formatting style\n"
            << "  --debug           Print debug compilation details\n"
            << "  --disasm          Print compiled bytecode disassembly\n"
            << "  -q, --quiet       Suppress informational messages\n"
            << "  --no-color        Disable colored output\n\n"
            << "Examples:\n"
            << "  kn build src/main.kn -o build/app.kbc\n"
            << "  kn build src/main.kn --aot -o build/app\n"
            << "  kn build src/main.kn --emit-llvm -o build/app.ll\n";
        return true;
    }
    if (topic == "check") {
        out << "kn check — Parse and type-check Kinet files without executing\n\n"
            << "Usage:\n"
            << "  kn check <file1.kn> [file2.kn ...] [options]\n\n"
            << "Options:\n"
            << "  --diag=compact|normal|learn  Diagnostic verbosity style\n"
            << "  --update, -u      Force-update cached remote Git dependencies before checking\n"
            << "  --debug           Print extra semantic analysis details\n"
            << "  -q, --quiet       Suppress informational messages\n"
            << "  --no-color        Disable colored output\n\n"
            << "Examples:\n"
            << "  kn check src/main.kn\n"
            << "  kn check src/main.kn --diag=learn\n";
        return true;
    }
    if (topic == "install") {
        out << "kn install — Fetch and cache Git dependencies declared in props.kn\n\n"
            << "Usage:\n"
            << "  kn install [props.kn|dir] [options]\n\n"
            << "Arguments:\n"
            << "  [props.kn|dir]    Project directory or path to props.kn (default: current directory)\n\n"
            << "Options:\n"
            << "  --update, -u      Force-update already-cached remote Git repositories\n"
            << "  -q, --quiet       Suppress progress messages\n"
            << "  --no-color        Disable colored output\n\n"
            << "Notes:\n"
            << "  - Reads plugins, depends, shade, compileOnly, runtimeOnly, and testDepends.\n"
            << "  - Caches packages under ~/.kinet/repo/ (override with KINET_REPO_DIR).\n"
            << "  - Trusted prefixes (ProGiple/* and trusted.txt) resolve without prop repositories.\n"
            << "  - Other remote Git repos must be listed in `prop repositories` in props.kn.\n"
            << "  - Set KINET_OFFLINE=1 to skip refreshing trusted.txt over the network.\n\n"
            << "Examples:\n"
            << "  kn install\n"
            << "  kn install ./my-app --update\n";
        return true;
    }
    if (topic == "pack") {
        out << "kn pack — Bundle a Kinet project (or stdlib) into a portable .kar archive\n\n"
            << "Usage:\n"
            << "  kn pack [props.kn|dir] [options]\n\n"
            << "Arguments:\n"
            << "  [props.kn|dir]    Project directory or path to props.kn (default: current directory)\n\n"
            << "Options:\n"
            << "  -o, --out <path>  Output .kar archive path\n"
            << "  --install         Also install the built .kar into ~/.kinet/repo/<name>/<ver>/\n"
            << "  --stdlib          Pack the Kinet standard library into ~/.kinet/lib/kinet-std.kar\n"
            << "  -q, --quiet       Suppress progress messages\n"
            << "  --no-color        Disable colored output\n\n"
            << "Examples:\n"
            << "  kn pack\n"
            << "  kn pack --install\n"
            << "  kn pack -o dist/my-lib-1.0.0.kar\n"
            << "  kn pack --stdlib\n";
        return true;
    }
    if (topic == "targets" || topic == "target") {
        out << "kn target(s) — List, check, or set up cross-compilation targets\n\n"
            << "Usage:\n"
            << "  kn targets\n"
            << "  kn target list\n"
            << "  kn target check <target> [--sysroot P]\n"
            << "  kn target setup <target> [--sysroot P] [--force|-f]\n\n"
            << "Subcommands:\n"
            << "  list              Show all built-in targets and toolchain/runtime status\n"
            << "  check <target>    Verify whether a target's compiler and runtime are ready\n"
            << "  setup <target>    Build/install the runtime support for a target\n\n"
            << "Options:\n"
            << "  --sysroot <P>     Custom sysroot path for the target\n"
            << "  --force, -f       Rebuild/reinstall target runtime even if already present\n\n"
            << "Examples:\n"
            << "  kn targets\n"
            << "  kn target check linux-arm64\n"
            << "  kn target setup windows-x64 --force\n";
        return true;
    }
    if (topic == "clean") {
        out << "kn clean — Remove build artifacts and cached bytecode\n\n"
            << "Usage:\n"
            << "  kn clean [dir] [options]\n\n"
            << "Arguments:\n"
            << "  [dir]        Project directory (default: current directory)\n\n"
            << "Options:\n"
            << "  --all, -a    Also remove local .kinet cache inside the project directory\n"
            << "  --no-color   Disable colored output\n\n"
            << "Examples:\n"
            << "  kn clean\n"
            << "  kn clean --all\n";
        return true;
    }
    if (topic == "doc") {
        out << "kn doc — Show stdlib API documentation\n\n"
            << "Usage:\n"
            << "  kn doc [symbol_or_module]\n\n"
            << "Arguments:\n"
            << "  [symbol_or_module]  Module name, class, or symbol (e.g. Console, Math, File)\n\n"
            << "Examples:\n"
            << "  kn doc\n"
            << "  kn doc Console\n"
            << "  kn doc kinet.util.Math\n";
        return true;
    }
    if (topic == "bind") {
        out << "kn bind — Generate Kinet bindings for a C/C++ header\n\n"
            << "Usage:\n"
            << "  kn bind <header.hpp> [options]\n\n"
            << "Arguments:\n"
            << "  <header.hpp>      Path to the C or C++ header file\n\n"
            << "Options:\n"
            << "  --lib <name>      Shared library name to bind against (e.g. libfoo.so)\n"
            << "  --out-dir <dir>   Output directory for generated binding files\n\n"
            << "Examples:\n"
            << "  kn bind include/mylib.hpp --lib libmylib.so --out-dir bindings\n";
        return true;
    }
    if (topic == "cpp") {
        out << "kn cpp — Compile a C++ library and generate Kinet bindings\n\n"
            << "Usage:\n"
            << "  kn cpp <dir|header> [options]\n\n"
            << "Arguments:\n"
            << "  <dir|header>      Source directory or header file\n\n"
            << "Options:\n"
            << "  --out-dir <dir>   Output directory for build and generated bindings\n"
            << "  --name <lib>      Output shared library base name\n"
            << "  --ns <ns>         Target Kinet namespace for generated bindings\n"
            << "  --std <std>       C++ standard version (default: c++20)\n"
            << "  --no-build        Generate bindings without compiling the C++ library\n\n"
            << "Examples:\n"
            << "  kn cpp native/ --name mylib --ns app.native --std c++20\n"
            << "  kn cpp native/api.hpp --no-build --out-dir src/gen\n";
        return true;
    }
    if (topic == "lsp") {
        out << "kn lsp — Start the built-in Kinet Language Server Protocol server\n\n"
            << "Usage:\n"
            << "  kn lsp\n\n"
            << "Communicates over stdio using JSON-RPC 2.0 (used by VS Code and editors).\n";
        return true;
    }
    if (topic == "keywords") {
        out << "kn keywords — Print all Kinet lexer keywords and primitive types\n\n"
            << "Usage:\n"
            << "  kn keywords\n";
        return true;
    }
    if (topic == "version") {
        out << "kn version — Show Kinet CLI version and enabled backends\n\n"
            << "Usage:\n"
            << "  kn version\n"
            << "  kn --version | -v\n";
        return true;
    }
    if (topic == "explain" || topic == "--explain") {
        out << "kn --explain — Explain a compiler diagnostic code\n\n"
            << "Usage:\n"
            << "  kn --explain <code>\n\n"
            << "Examples:\n"
            << "  kn --explain E1001\n";
        return true;
    }
    if (topic == "help") {
        out << "kn help — Display help for Kinet CLI commands\n\n"
            << "Usage:\n"
            << "  kn help\n"
            << "  kn help <command>\n"
            << "  kn <command> --help\n";
        return true;
    }
    return false;
}

} // namespace

static std::string lspJsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

static std::optional<std::string> lspExtractJsonString(std::string_view json, std::string_view key, size_t startPos = 0) {
    const std::string needle = "\"" + std::string(key) + "\"";
    size_t pos = json.find(needle, startPos);
    if (pos == std::string_view::npos) return std::nullopt;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return std::nullopt;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return std::nullopt;
    ++pos;
    std::string res;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') return res;
        if (c == '\\' && pos < json.size()) {
            char e = json[pos++];
            switch (e) {
                case '"':  res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                case '/':  res.push_back('/'); break;
                case 'b':  res.push_back('\b'); break;
                case 'f':  res.push_back('\f'); break;
                case 'n':  res.push_back('\n'); break;
                case 'r':  res.push_back('\r'); break;
                case 't':  res.push_back('\t'); break;
                case 'u':
                    if (pos + 4 <= json.size()) {
                        unsigned code = 0;
                        std::string_view hex = json.substr(pos, 4);
                        for (char hc : hex) {
                            code <<= 4;
                            if (hc >= '0' && hc <= '9') code |= static_cast<unsigned>(hc - '0');
                            else if (hc >= 'a' && hc <= 'f') code |= static_cast<unsigned>(10 + hc - 'a');
                            else if (hc >= 'A' && hc <= 'F') code |= static_cast<unsigned>(10 + hc - 'A');
                        }
                        pos += 4;
                        if (code < 0x80) res.push_back(static_cast<char>(code));
                        else res.push_back('?');
                    }
                    break;
                default: res.push_back(e); break;
            }
        } else {
            res.push_back(c);
        }
    }
    return std::nullopt;
}

static std::string lspExtractJsonId(std::string_view json) {
    size_t pos = json.find("\"id\"");
    if (pos == std::string_view::npos) return {};
    pos = json.find(':', pos + 4);
    if (pos == std::string_view::npos) return {};
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size()) return {};
    if (json[pos] == '"') {
        size_t end = pos + 1;
        while (end < json.size() && json[end] != '"') {
            if (json[end] == '\\') ++end;
            ++end;
        }
        return std::string(json.substr(pos, (end < json.size() ? end - pos + 1 : json.size() - pos)));
    }
    size_t end = pos;
    while (end < json.size() && (std::isdigit(static_cast<unsigned char>(json[end])) || json[end] == '-')) ++end;
    return std::string(json.substr(pos, end - pos));
}

static void lspSendMessage(const std::string& payload) {
    std::cout << "Content-Length: " << payload.size() << "\r\n\r\n" << payload << std::flush;
}

static std::string lspUriToPath(std::string_view uri) {
    std::string p(uri);
    if (p.rfind("file://", 0) == 0) p = p.substr(7);
    std::string out;
    out.reserve(p.size());
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '%' && i + 2 < p.size()) {
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + c - 'a';
                if (c >= 'A' && c <= 'F') return 10 + c - 'A';
                return -1;
            };
            int hi = hexVal(p[i + 1]), lo = hexVal(p[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(p[i]);
    }
    return out;
}

static void lspPublishDiagnostics(const std::string& uri,
                                  const std::string& text,
                                  const std::vector<LoadedUnit>& coreUnits) {
    const std::string filename = lspUriToPath(uri);
    std::string diagsJson;
    int totalLines = 1;
    for (char ch : text) {
        if (ch == '\n') ++totalLines;
    }

    auto appendDiag = [&](int line, int col, int len, int severity, std::string_view code, std::string_view msg) {
        if (!diagsJson.empty()) diagsJson += ",";
        const int clampedLine = std::clamp(line, 1, totalLines);
        const int l0 = clampedLine - 1;
        const int c0 = std::max(0, col - 1);
        const int c1 = c0 + std::max(1, len);
        diagsJson += "{\"range\":{\"start\":{\"line\":" + std::to_string(l0) +
                     ",\"character\":" + std::to_string(c0) +
                     "},\"end\":{\"line\":" + std::to_string(l0) +
                     ",\"character\":" + std::to_string(c1) +
                     "}},\"severity\":" + std::to_string(severity) +
                     ",\"code\":\"" + lspJsonEscape(code) +
                     "\",\"source\":\"kinet\",\"message\":\"" + lspJsonEscape(msg) + "\"}";
    };

    Lexer lexer(text, 0);
    LexResult lexRes = lexer.tokenize();
    for (const auto& d : lexRes.errors) {
        appendDiag(static_cast<int>(d.span.line), static_cast<int>(d.span.column),
                   static_cast<int>(d.span.length), 1, "E0001", d.message);
    }

    Parser parser(lexRes.tokens, text);
    Program prog = parser.parseProgram();
    for (const auto& d : parser.errors()) {
        appendDiag(static_cast<int>(d.span.line), static_cast<int>(d.span.column),
                   static_cast<int>(d.span.length), 1, "E1001", d.message);
    }

    if (lexRes.errors.empty() && parser.errors().empty()) {
        auto normalizeTail = [](std::string p) {
            for (char& ch : p) if (ch == '\\') ch = '/';
            return p;
        };
        const std::string normFile = normalizeTail(filename);
        std::unordered_set<std::string_view> editedDecls;
        std::vector<std::pair<std::string, Span>> declSpans;
        for (const auto& d : prog.declarations) {
            if (d) {
                if (const auto* cd = std::get_if<ClassDecl>(&d->node)) {
                    if (!cd->name.empty()) {
                        editedDecls.insert(cd->name);
                        declSpans.emplace_back(std::string(cd->name), d->span);
                    }
                }
            }
        }

        // Load sibling project `.kn` files so user classes/contracts/frames across files are visible
        std::vector<LoadedUnit> peerUnits;
        std::unordered_set<std::string> seenCanon;
        std::error_code ec;
        std::filesystem::path filePath(filename);
        if (!filename.empty() && std::filesystem::exists(filePath, ec)) {
            const auto selfCanon = std::filesystem::weakly_canonical(filePath, ec);
            if (!ec) seenCanon.insert(normalizeTail(selfCanon.string()));
        }
        if (!filename.empty() && filePath.has_parent_path()) {
            std::filesystem::path root = filePath.parent_path();
            std::filesystem::path cur = root;
            for (int depth = 0; depth < 5 && !cur.empty(); ++depth) {
                std::error_code rec;
                if (std::filesystem::exists(cur / "props.kn", rec) ||
                    std::filesystem::is_directory(cur / "src", rec)) {
                    root = cur;
                    break;
                }
                const auto parent = cur.parent_path();
                if (parent == cur) break;
                cur = parent;
            }
            const bool isInStdlib = (normFile.find("/stdlib/") != std::string::npos);
            if (!isInStdlib) {
                std::error_code rec;
                const std::filesystem::path scanRoot = std::filesystem::is_directory(root / "src", rec)
                    ? (root / "src") : root;
                if (std::filesystem::is_directory(scanRoot, rec)) {
                    uint16_t nextFileId = 1;
                    std::filesystem::recursive_directory_iterator it(
                        scanRoot, std::filesystem::directory_options::skip_permission_denied, rec);
                    std::filesystem::recursive_directory_iterator endIt;
                    for (; !rec && it != endIt; it.increment(rec)) {
                        const auto& entry = *it;
                        const auto name = entry.path().filename().string();
                        if (entry.is_directory(rec)) {
                            if (name == ".git" || name == ".gradle" || name == ".idea" ||
                                name == ".kinet" || name == ".intellijPlatform" ||
                                name == "build" || name == "build-release" ||
                                name.rfind("cmake-build-", 0) == 0) {
                                it.disable_recursion_pending();
                            }
                            continue;
                        }
                        if (!entry.is_regular_file(rec)) continue;
                        if (entry.path().extension() != ".kn" || name == "props.kn") continue;
                        const auto canon = std::filesystem::weakly_canonical(entry.path(), rec);
                        if (rec) { rec.clear(); continue; }
                        const std::string canonStr = normalizeTail(canon.string());
                        if (!seenCanon.insert(canonStr).second) continue;

                        std::ifstream in(entry.path(), std::ios::binary);
                        if (!in) continue;
                        std::ostringstream ss;
                        ss << in.rdbuf();
                        LoadedUnit peer;
                        peer.filename = entry.path().string();
                        peer.source = ss.str();
                        Lexer pLex(peer.source, nextFileId++);
                        LexResult pLexRes = pLex.tokenize();
                        if (!pLexRes.errors.empty()) continue;
                        Parser pParser(pLexRes.tokens, peer.source);
                        peer.program = pParser.parseProgram();
                        if (!pParser.errors().empty()) continue;
                        peerUnits.push_back(std::move(peer));
                    }
                }
            }
        }

        std::vector<const Program*> allProgs;
        allProgs.reserve(coreUnits.size() + peerUnits.size() + 1);
        for (const auto& cu : coreUnits) {
            const std::string normCore = normalizeTail(cu.filename);
            // Avoid duplicate declaration errors when editing a stdlib file directly
            bool isSameFile = false;
            if (!normCore.empty() && !normFile.empty()) {
                if (normCore == normFile ||
                    (normFile.size() > normCore.size() && normFile.ends_with("/" + normCore)) ||
                    (normCore.size() > normFile.size() && normCore.ends_with("/" + normFile))) {
                    isSameFile = true;
                }
                const size_t stdPos = normFile.find("/stdlib/");
                const size_t corePos = normCore.find("/stdlib/");
                if (stdPos != std::string::npos && corePos != std::string::npos &&
                    normFile.substr(stdPos) == normCore.substr(corePos)) {
                    isSameFile = true;
                }
            }
            if (!isSameFile && !editedDecls.empty() && cu.program.namespacePath == prog.namespacePath) {
                for (const auto& d : cu.program.declarations) {
                    if (d) {
                        if (const auto* cd = std::get_if<ClassDecl>(&d->node)) {
                            if (editedDecls.contains(cd->name)) {
                                isSameFile = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (isSameFile) continue;
            allProgs.push_back(&cu.program);
        }
        for (const auto& pu : peerUnits) {
            allProgs.push_back(&pu.program);
        }
        allProgs.push_back(&prog);
        TypeChecker checker;
        checker.marks().setStrictUnknownMarks(true);
        attachNativeMarkProcessors(checker);
        SemaContext sema = checker.analyze(allProgs);
        for (const auto& d : sema.diagnostics) {
            if (d.span.fileId != 0) continue;
            int diagLine = static_cast<int>(d.span.line);
            int diagCol = static_cast<int>(d.span.column);
            int diagLen = (d.span.length > 0 && d.span.length <= 80) ? static_cast<int>(d.span.length) : 1;
            if (diagLine <= 0 || (d.span.offset == 0 && d.span.length == 0 && d.span.line == 1 && d.span.column == 1)) {
                bool resolved = false;
                for (const auto& [clsName, clsSpan] : declSpans) {
                    if (clsSpan.line > 0 && d.message.find("'" + clsName + "'") != std::string::npos) {
                        diagLine = static_cast<int>(clsSpan.line);
                        diagCol = std::max(1, static_cast<int>(clsSpan.column));
                        diagLen = static_cast<int>(clsName.size());
                        resolved = true;
                        break;
                    }
                }
                if (!resolved && !declSpans.empty() && declSpans.front().second.line > 0) {
                    diagLine = static_cast<int>(declSpans.front().second.line);
                    diagCol = std::max(1, static_cast<int>(declSpans.front().second.column));
                    diagLen = static_cast<int>(declSpans.front().first.size());
                } else if (!resolved) {
                    diagLine = 1;
                    diagCol = 1;
                }
            }
            appendDiag(diagLine, diagCol, diagLen, d.isWarning ? 2 : 1,
                       d.isWarning ? "W2001" : "E2001", d.message);
        }

        // Build compiler-verified semantic symbol table for IDE highlighting, inlay hints & completion
        auto colorToStr = [](MemoryColor c, bool isLock) -> const char* {
            if (isLock) return "lock";
            switch (c) {
                case MemoryColor::Scoped:     return "scoped";
                case MemoryColor::Manual:     return "manual";
                case MemoryColor::BorrowLink: return "link";
                case MemoryColor::Arena:      return "arena";
                case MemoryColor::Value:      return "value";
                default:                      return "safe";
            }
        };
        auto findIdentPos = [&](const kinet::core::Span& sp, std::string_view name, int& outLine, int& outCol) -> bool {
            if (name.empty()) return false;
            outLine = std::max(0, static_cast<int>(sp.line) - 1);
            outCol = std::max(0, static_cast<int>(sp.column) - 1);
            if (sp.offset < text.size()) {
                const size_t limit = std::min(text.size(), static_cast<size_t>(sp.offset) + 256);
                size_t p = text.find(name, sp.offset);
                while (p != std::string::npos && p < limit) {
                    const bool leftOk = (p == 0) || !(std::isalnum(static_cast<unsigned char>(text[p - 1])) || text[p - 1] == '_');
                    const size_t end = p + name.size();
                    const bool rightOk = (end >= text.size()) || !(std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_');
                    if (leftOk && rightOk) {
                        int ln = 0;
                        int col = 0;
                        for (size_t i = 0; i < p; ++i) {
                            if (text[i] == '\n') { ++ln; col = 0; }
                            else { ++col; }
                        }
                        outLine = ln;
                        outCol = col;
                        return true;
                    }
                    p = text.find(name, p + 1);
                }
            }
            return sp.line > 0;
        };

        std::string semJson;
        auto appendSem = [&](int l, int c, int n, std::string_view name, std::string_view typeName,
                             std::string_view color, std::string_view kind, bool isExplicit) {
            if (l < 0 || c < 0 || n <= 0) return;
            if (!semJson.empty()) semJson += ",";
            semJson += "{\"l\":" + std::to_string(l) +
                       ",\"c\":" + std::to_string(c) +
                       ",\"n\":" + std::to_string(n) +
                       ",\"name\":\"" + lspJsonEscape(name) +
                       "\",\"type\":\"" + lspJsonEscape(typeName) +
                       "\",\"color\":\"" + lspJsonEscape(color) +
                       "\",\"kind\":\"" + lspJsonEscape(kind) +
                       "\",\"explicit\":" + (isExplicit ? "true" : "false") + "}";
        };

        struct SemVar { std::string typeName; std::string color; };
        std::vector<std::unordered_map<std::string, SemVar>> scopes;
        auto pushScope = [&]() { scopes.emplace_back(); };
        auto popScope = [&]() { if (!scopes.empty()) scopes.pop_back(); };
        auto lookupVar = [&](std::string_view nm) -> const SemVar* {
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                auto f = it->find(std::string(nm));
                if (f != it->end()) return &f->second;
            }
            return nullptr;
        };

        struct LspOverloadedTag {};
        auto visitOverloaded = []<class... Ts>(Ts&&... ts) {
            struct O : Ts... { using Ts::operator()...; };
            return O{std::forward<Ts>(ts)...};
        };
        (void)LspOverloadedTag{};
        std::function<void(const kinet::frontend::Expr*)> walkExpr;
        std::function<void(const kinet::frontend::Stmt*)> walkStmt;
        std::function<void(const kinet::frontend::Decl*)> walkDecl;

        walkExpr = [&](const kinet::frontend::Expr* e) {
            if (!e) return;
            std::visit(visitOverloaded(
                [&](const kinet::frontend::IdentExpr& id) {
                    if (const SemVar* sv = lookupVar(id.name)) {
                        appendSem(std::max(0, static_cast<int>(e->span.line) - 1),
                                  std::max(0, static_cast<int>(e->span.column) - 1),
                                  static_cast<int>(id.name.size()),
                                  id.name, sv->typeName, sv->color, "varRef", false);
                    }
                },
                [&](const kinet::frontend::MemberExpr& m) { walkExpr(m.object.get()); },
                [&](const kinet::frontend::BinaryExpr& b) { walkExpr(b.left.get()); walkExpr(b.right.get()); },
                [&](const kinet::frontend::UnaryExpr& u) { walkExpr(u.operand.get()); },
                [&](const kinet::frontend::CallExpr& c) {
                    walkExpr(c.callee.get());
                    for (const auto& a : c.args) walkExpr(a.value.get());
                },
                [&](const kinet::frontend::CascadeExpr& cas) {
                    walkExpr(cas.target.get());
                    walkExpr(cas.assignRhs.get());
                    for (const auto& a : cas.args) walkExpr(a.value.get());
                },
                [&](const kinet::frontend::IndexExpr& idx) { walkExpr(idx.object.get()); walkExpr(idx.index.get()); },
                [&](const kinet::frontend::GroupingExpr& g) { walkExpr(g.inner.get()); },
                [&](const kinet::frontend::TernaryExpr& t) {
                    walkExpr(t.condition.get()); walkExpr(t.thenExpr.get()); walkExpr(t.elseExpr.get());
                },
                [&](const kinet::frontend::NewExpr& nw) {
                    for (const auto& fi : nw.fieldInits) walkExpr(fi.value.get());
                },
                [&](const kinet::frontend::LambdaExpr& lam) {
                    for (const auto& lm : lam.methods) {
                        pushScope();
                        walkExpr(lm.exprBody.get());
                        walkStmt(lm.body.get());
                        popScope();
                    }
                },
                [&](const kinet::frontend::CastExpr& ce) { walkExpr(ce.expr.get()); },
                [&](const kinet::frontend::ExceptionalWrapExpr& ew) { walkExpr(ew.inner.get()); },
                [&](const kinet::frontend::FunExpr& fe) { walkExpr(fe.target.get()); },
                [&](const kinet::frontend::UnifierExpr& ue) { walkExpr(ue.target.get()); },
                [&](const kinet::frontend::ArrayLiteralExpr& al) { for (const auto& el : al.elements) walkExpr(el.get()); },
                [&](const kinet::frontend::TupleExpr& tp) { for (const auto& el : tp.elements) walkExpr(el.get()); },
                [&](const kinet::frontend::WhenExpr& wh) {
                    walkExpr(wh.subject.get());
                    for (const auto& br : wh.branches) {
                        for (const auto& pt : br.patterns) walkExpr(pt.get());
                        walkStmt(br.body.get());
                    }
                },
                [&](const kinet::frontend::LoopExpr& lp) { walkStmt(lp.loop.get()); },
                [&](const auto&) {}
            ), e->node);
        };

        walkStmt = [&](const kinet::frontend::Stmt* s) {
            if (!s) return;
            std::visit(visitOverloaded(
                [&](const kinet::frontend::BlockStmt& b) {
                    pushScope();
                    for (const auto& st : b.statements) walkStmt(st.get());
                    popScope();
                },
                [&](const kinet::frontend::VarDeclStmt& v) {
                    walkExpr(v.initializer.get());
                    if (auto it = sema.resolvedVars.find(&v); it != sema.resolvedVars.end()) {
                        const auto& rv = it->second;
                        const std::string tName = (rv.type != kErrorType) ? sema.types.get(rv.type).name : "";
                        const std::string cName = colorToStr(rv.color, rv.isLock);
                        int ln = 0, col = 0;
                        if (findIdentPos(s->span, v.name, ln, col)) {
                            appendSem(ln, col, static_cast<int>(v.name.size()), v.name, tName, cName, "varDecl", rv.explicitType);
                        }
                        if (!scopes.empty()) scopes.back()[std::string(v.name)] = SemVar{tName, cName};
                    }
                },
                [&](const kinet::frontend::ExprStmt& es) { walkExpr(es.expr.get()); },
                [&](const kinet::frontend::ReturnStmt& rs) { for (const auto& v : rs.values) walkExpr(v.get()); },
                [&](const kinet::frontend::IfStmt& iff) {
                    for (const auto& br : iff.branches) {
                        walkExpr(br.condition.get());
                        walkStmt(br.body.get());
                    }
                    walkStmt(iff.elseBranch.get());
                    walkStmt(iff.afterBranch.get());
                },
                [&](const kinet::frontend::WhileStmt& w) {
                    walkExpr(w.condition.get());
                    walkStmt(w.body.get());
                    walkStmt(w.elseBranch.get());
                    walkStmt(w.afterBranch.get());
                },
                [&](const kinet::frontend::DoWhileStmt& dw) {
                    walkStmt(dw.body.get());
                    walkExpr(dw.condition.get());
                    walkStmt(dw.afterBranch.get());
                },
                [&](const kinet::frontend::ForCStmt& f) {
                    pushScope();
                    walkStmt(f.init.get());
                    walkExpr(f.condition.get());
                    walkExpr(f.step.get());
                    walkStmt(f.body.get());
                    walkStmt(f.elseBranch.get());
                    walkStmt(f.afterBranch.get());
                    popScope();
                },
                [&](const kinet::frontend::ForInStmt& fi) {
                    walkExpr(fi.startOrIterable.get());
                    walkExpr(fi.rangeEnd.get());
                    walkExpr(fi.step.get());
                    pushScope();
                    walkStmt(fi.body.get());
                    walkStmt(fi.elseBranch.get());
                    walkStmt(fi.afterBranch.get());
                    popScope();
                },
                [&](const kinet::frontend::TryStmt& tr) {
                    walkStmt(tr.body.get());
                    for (const auto& ct : tr.catches) {
                        pushScope();
                        walkExpr(ct.condition.get());
                        walkStmt(ct.body.get());
                        popScope();
                    }
                    walkStmt(tr.elseBranch.get());
                    walkStmt(tr.afterBranch.get());
                },
                [&](const kinet::frontend::WhenStmt& ws) {
                    walkExpr(ws.subject.get());
                    for (const auto& br : ws.branches) {
                        for (const auto& pt : br.patterns) walkExpr(pt.get());
                        walkStmt(br.body.get());
                    }
                },
                [&](const kinet::frontend::DeferStmt& df) { walkStmt(df.body.get()); },
                [&](const kinet::frontend::ArenaStmt& ar) { walkStmt(ar.body.get()); },
                [&](const kinet::frontend::ConstructStmt& cs) { for (const auto& a : cs.args) walkExpr(a.value.get()); },
                [&](const auto&) {}
            ), s->node);
        };

        walkDecl = [&](const kinet::frontend::Decl* d) {
            if (!d) return;
            std::visit(visitOverloaded(
                [&](const kinet::frontend::ClassDecl& cls) {
                    pushScope();
                    for (const auto& f : cls.fields) {
                        walkExpr(f.initializer.get());
                        if (auto it = sema.resolvedFields.find(&f); it != sema.resolvedFields.end()) {
                            const auto& rv = it->second;
                            const std::string tName = (rv.type != kErrorType) ? sema.types.get(rv.type).name : "";
                            const std::string cName = colorToStr(rv.color, rv.isLock);
                            int ln = 0, col = 0;
                            if (findIdentPos(d->span, f.name, ln, col)) {
                                appendSem(ln, col, static_cast<int>(f.name.size()), f.name, tName, cName, "fieldDecl", rv.explicitType);
                            }
                            if (!scopes.empty()) scopes.back()[std::string(f.name)] = SemVar{tName, cName};
                        }
                    }
                    for (const auto& m : cls.methods) {
                        pushScope();
                        for (const auto& p : m.params) {
                            if (auto it = sema.resolvedParams.find(&p); it != sema.resolvedParams.end()) {
                                const auto& rv = it->second;
                                const std::string tName = (rv.type != kErrorType) ? sema.types.get(rv.type).name : "";
                                const std::string cName = colorToStr(rv.color, rv.isLock);
                                int ln = 0, col = 0;
                                if (findIdentPos(p.span, p.name, ln, col)) {
                                    appendSem(ln, col, static_cast<int>(p.name.size()), p.name, tName, cName, "paramDecl", rv.explicitType);
                                }
                                if (!scopes.empty()) scopes.back()[std::string(p.name)] = SemVar{tName, cName};
                            }
                        }
                        walkStmt(m.body.get());
                        popScope();
                    }
                    popScope();
                },
                [&](const kinet::frontend::FieldDecl& f) {
                    walkExpr(f.initializer.get());
                    if (auto it = sema.resolvedFields.find(&f); it != sema.resolvedFields.end()) {
                        const auto& rv = it->second;
                        const std::string tName = (rv.type != kErrorType) ? sema.types.get(rv.type).name : "";
                        const std::string cName = colorToStr(rv.color, rv.isLock);
                        int ln = 0, col = 0;
                        if (findIdentPos(d->span, f.name, ln, col)) {
                            appendSem(ln, col, static_cast<int>(f.name.size()), f.name, tName, cName, "fieldDecl", rv.explicitType);
                        }
                        if (!scopes.empty()) scopes.back()[std::string(f.name)] = SemVar{tName, cName};
                    }
                },
                [&](const kinet::frontend::MethodDecl& m) {
                    pushScope();
                    for (const auto& p : m.params) {
                        if (auto it = sema.resolvedParams.find(&p); it != sema.resolvedParams.end()) {
                            const auto& rv = it->second;
                            const std::string tName = (rv.type != kErrorType) ? sema.types.get(rv.type).name : "";
                            const std::string cName = colorToStr(rv.color, rv.isLock);
                            int ln = 0, col = 0;
                            if (findIdentPos(p.span, p.name, ln, col)) {
                                appendSem(ln, col, static_cast<int>(p.name.size()), p.name, tName, cName, "paramDecl", rv.explicitType);
                            }
                            if (!scopes.empty()) scopes.back()[std::string(p.name)] = SemVar{tName, cName};
                        }
                    }
                    walkStmt(m.body.get());
                    popScope();
                }
            ), d->node);
        };

        for (const auto& decl : prog.declarations) walkDecl(decl.get());
        const std::string semNotif = "{\"jsonrpc\":\"2.0\",\"method\":\"kinet/semanticInfo\",\"params\":{\"uri\":\"" +
                                     lspJsonEscape(uri) + "\",\"symbols\":[" + semJson + "]}}";
        lspSendMessage(semNotif);
    }

    const std::string notif = "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
                              lspJsonEscape(uri) + "\",\"diagnostics\":[" + diagsJson + "]}}";
    lspSendMessage(notif);
    (void)filename;
}

static int runLspServer(const std::vector<LoadedUnit>& coreUnits) {
    bool shutdownRequested = false;
    while (true) {
        size_t contentLength = 0;
        std::string headerLine;
        bool gotHeader = false;
        while (std::getline(std::cin, headerLine)) {
            if (!headerLine.empty() && headerLine.back() == '\r') headerLine.pop_back();
            if (headerLine.empty()) {
                gotHeader = true;
                break;
            }
            constexpr std::string_view kCL = "Content-Length:";
            if (headerLine.size() >= kCL.size() && headerLine.substr(0, kCL.size()) == kCL) {
                std::string val = headerLine.substr(kCL.size());
                contentLength = static_cast<size_t>(std::strtoull(val.c_str(), nullptr, 10));
            }
        }
        if (!gotHeader || contentLength == 0) break;
        std::string body(contentLength, '\0');
        std::cin.read(body.data(), static_cast<std::streamsize>(contentLength));
        if (static_cast<size_t>(std::cin.gcount()) < contentLength) break;

        const auto methodOpt = lspExtractJsonString(body, "method");
        const std::string idStr = lspExtractJsonId(body);
        if (!methodOpt) continue;
        const std::string& method = *methodOpt;

        if (method == "initialize") {
            const std::string resp = "{\"jsonrpc\":\"2.0\",\"id\":" + (idStr.empty() ? "null" : idStr) +
                ",\"result\":{\"capabilities\":{\"textDocumentSync\":1},"
                "\"serverInfo\":{\"name\":\"kinet-lsp\",\"version\":\"1.7.1\"}}}";
            lspSendMessage(resp);
        } else if (method == "shutdown") {
            shutdownRequested = true;
            const std::string resp = "{\"jsonrpc\":\"2.0\",\"id\":" + (idStr.empty() ? "null" : idStr) + ",\"result\":null}";
            lspSendMessage(resp);
        } else if (method == "exit") {
            return shutdownRequested ? 0 : 1;
        } else if (method == "textDocument/didOpen") {
            const auto uri = lspExtractJsonString(body, "uri");
            const auto text = lspExtractJsonString(body, "text");
            if (uri && text) lspPublishDiagnostics(*uri, *text, coreUnits);
        } else if (method == "textDocument/didChange") {
            const auto uri = lspExtractJsonString(body, "uri");
            const size_t ccPos = body.find("\"contentChanges\"");
            const auto text = (ccPos != std::string::npos) ? lspExtractJsonString(body, "text", ccPos) : std::nullopt;
            if (uri && text) lspPublishDiagnostics(*uri, *text, coreUnits);
        } else if (method == "textDocument/didSave") {
            const auto uri = lspExtractJsonString(body, "uri");
            if (uri) {
                const std::string path = lspUriToPath(*uri);
                std::ifstream f(path, std::ios::binary);
                if (f) {
                    std::ostringstream ss;
                    ss << f.rdbuf();
                    lspPublishDiagnostics(*uri, ss.str(), coreUnits);
                }
            }
        } else if (method == "textDocument/didClose") {
            const auto uri = lspExtractJsonString(body, "uri");
            if (uri) {
                lspSendMessage("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
                               lspJsonEscape(*uri) + "\",\"diagnostics\":[]}}");
            }
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    bool useColor = true;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--no-color") useColor = false;
    }

    if (argc >= 2) {
        const std::string_view firstArg = argv[1];
        if (firstArg == "help" || firstArg == "--help" || firstArg == "-h") {
            if (argc >= 3 && firstArg == "help") {
                if (!printCommandHelp(std::cout, argv[2])) {
                    std::cerr << "Unknown help topic: '" << argv[2] << "'\n\n";
                    printCliUsage(std::cerr);
                    return EXIT_FAILURE;
                }
                return EXIT_SUCCESS;
            }
            printCliUsage(std::cout);
            return EXIT_SUCCESS;
        }
        // Support `kn <command> --help` / `-h` for every subcommand
        for (int i = 2; i < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--help" || a == "-h") {
                if (printCommandHelp(std::cout, firstArg)) {
                    return EXIT_SUCCESS;
                }
                printCliUsage(std::cout);
                return EXIT_SUCCESS;
            }
        }
    }

    if (argc >= 3 && std::string_view(argv[1]) == "--explain") {
        std::cout << DiagnosticRenderer::explainCode(argv[2]) << "\n";
        return EXIT_SUCCESS;
    }

    if (argc >= 3 && std::string_view(argv[1]) == "cpp") {
        std::error_code ec;
        const std::filesystem::path inputPath = std::filesystem::weakly_canonical(argv[2], ec);
        if (inputPath.empty() || !std::filesystem::exists(inputPath, ec)) {
            std::cerr << "kn cpp error: path not found: " << argv[2] << '\n';
            return EXIT_FAILURE;
        }
        const bool isDir = std::filesystem::is_directory(inputPath, ec);
        const std::filesystem::path rootDir = isDir
            ? inputPath
            : (inputPath.has_parent_path() ? inputPath.parent_path() : std::filesystem::current_path());

        std::filesystem::path outDir = isDir ? (rootDir / "kinet_cpp") : rootDir;
        std::string libBaseName = inputPath.stem().string();
        if (libBaseName.empty() || libBaseName == ".") libBaseName = "native_cpp";
        std::string nsName;
        std::string cppStd = "c++20";
        bool noBuild = false;

        for (int i = 3; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--out-dir" && i + 1 < argc) outDir = argv[++i];
            else if (arg == "--name" && i + 1 < argc) libBaseName = argv[++i];
            else if (arg == "--ns" && i + 1 < argc) nsName = argv[++i];
            else if (arg == "--std" && i + 1 < argc) cppStd = argv[++i];
            else if (arg == "--no-build") noBuild = true;
        }

#ifdef _WIN32
        const std::string libFileName = libBaseName + ".dll";
#elif defined(__APPLE__)
        const std::string libFileName = "lib" + libBaseName + ".dylib";
#else
        const std::string libFileName = "lib" + libBaseName + ".so";
#endif
        std::filesystem::create_directories(outDir, ec);
        const std::filesystem::path outDirCanon = std::filesystem::weakly_canonical(outDir, ec);
        const std::filesystem::path libOutPath = outDirCanon / libFileName;
        std::string libRefPath = libOutPath.string();
        {
            std::error_code relEc;
            const auto relToCwd = std::filesystem::relative(libOutPath, std::filesystem::current_path(relEc), relEc);
            if (!relEc && !relToCwd.empty() && !relToCwd.string().starts_with("..")) {
                libRefPath = relToCwd.generic_string();
            }
        }

        auto isHeaderExt = [](const std::filesystem::path& p) {
            const auto ext = p.extension().string();
            return ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".hxx";
        };
        auto isSourceExt = [](const std::filesystem::path& p) {
            const auto ext = p.extension().string();
            return ext == ".c" || ext == ".cpp" || ext == ".cc" || ext == ".cxx";
        };
        auto isIgnoredDir = [&](const std::filesystem::path& p) {
            const auto name = p.filename().string();
            return name == ".git" || name == ".kinet" || name == "build" ||
                   name.starts_with("cmake-build") || p == outDirCanon;
        };

        std::vector<std::filesystem::path> headers;
        std::vector<std::filesystem::path> sources;
        std::vector<std::filesystem::path> includeDirs{rootDir};
        if (std::filesystem::is_directory(rootDir / "include", ec)) includeDirs.push_back(rootDir / "include");
        if (std::filesystem::is_directory(rootDir / "src", ec)) includeDirs.push_back(rootDir / "src");

        if (isDir) {
            for (auto it = std::filesystem::recursive_directory_iterator(rootDir, ec);
                 it != std::filesystem::recursive_directory_iterator();
                 ++it) {
                if (it->is_directory(ec) && isIgnoredDir(it->path())) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_regular_file(ec)) continue;
                const auto& p = it->path();
                if (isHeaderExt(p)) {
                    headers.push_back(p);
                    const auto parent = p.parent_path();
                    if (std::find(includeDirs.begin(), includeDirs.end(), parent) == includeDirs.end()) {
                        includeDirs.push_back(parent);
                    }
                } else if (isSourceExt(p)) {
                    const auto fname = p.filename().string();
                    if (!fname.ends_with("_bridge.cpp")) {
                        sources.push_back(p);
                    }
                }
            }
        } else {
            if (isHeaderExt(inputPath)) {
                headers.push_back(inputPath);
                for (const char* ext : {".cpp", ".cc", ".cxx", ".c"}) {
                    auto cand = inputPath;
                    cand.replace_extension(ext);
                    if (std::filesystem::exists(cand, ec)) sources.push_back(cand);
                }
            } else if (isSourceExt(inputPath)) {
                sources.push_back(inputPath);
            }
        }

        std::vector<std::filesystem::path> generatedBridges;
        std::vector<std::filesystem::path> generatedKn;
        for (const auto& hdr : headers) {
            std::error_code relEc;
            const auto relHdr = std::filesystem::relative(hdr, rootDir, relEc);
            const std::string hdrInc = (!relEc && !relHdr.empty()) ? relHdr.generic_string() : hdr.filename().string();
            const auto beforeCpp = outDirCanon / (hdr.stem().string() + "_bridge.cpp");
            const auto beforeKn = outDirCanon / (hdr.stem().string() + "_bridge.kn");
            std::string err;
            if (!kinet::frontend::CppBridgeGen::writeBridgeFiles(hdr, outDirCanon, libRefPath, err, nsName, hdrInc)) {
                std::cerr << "kn cpp error: " << err << '\n';
                return EXIT_FAILURE;
            }
            if (std::filesystem::exists(beforeCpp, ec)) generatedBridges.push_back(beforeCpp);
            if (std::filesystem::exists(beforeKn, ec)) generatedKn.push_back(beforeKn);
        }

        if (!noBuild) {
            std::vector<std::filesystem::path> allCompileUnits = sources;
            allCompileUnits.insert(allCompileUnits.end(), generatedBridges.begin(), generatedBridges.end());
            if (allCompileUnits.empty()) {
                std::cerr << "kn cpp error: no C/C++ source files found to build " << libFileName << '\n';
                return EXIT_FAILURE;
            }
            static const char* kAllowedStds[] = {
                "c++11", "c++14", "c++17", "c++20", "c++23",
                "gnu++11", "gnu++14", "gnu++17", "gnu++20", "gnu++23"
            };
            bool stdAllowed = false;
            for (const char* s : kAllowedStds) {
                if (cppStd == s) { stdAllowed = true; break; }
            }
            if (!stdAllowed) {
                std::cerr << "kn cpp error: unsupported --std '" << cppStd << "'\n";
                return EXIT_FAILURE;
            }
            std::vector<std::string> cxxArgs = {
                "g++", "-shared", "-fPIC", "-std=" + cppStd, "-O2"
            };
            for (const auto& inc : includeDirs) {
                cxxArgs.push_back("-I" + inc.string());
            }
            for (const auto& src : allCompileUnits) {
                cxxArgs.push_back(src.string());
            }
            cxxArgs.push_back("-o");
            cxxArgs.push_back(libOutPath.string());
            if (!kinet::core::runProcessNoShell(cxxArgs)) {
                std::cerr << "kn cpp error: C++ compilation failed\n";
                return EXIT_FAILURE;
            }
        }

        std::cout << "[kn cpp] Generated " << generatedKn.size() << " Kinet bridge(s) in " << outDirCanon.string() << "\n";
        if (!noBuild) {
            std::cout << "[kn cpp] Built shared library -> " << libOutPath.string() << "\n";
        }
        for (const auto& knFile : generatedKn) {
            std::cout << "  - " << knFile.filename().string();
            if (!nsName.empty()) {
                std::cout << "  (import " << nsName << "." << knFile.stem().string() << ";)";
            }
            std::cout << "\n";
        }
        return EXIT_SUCCESS;
    }

    if (argc >= 3 && std::string_view(argv[1]) == "bind") {
        std::filesystem::path hppPath = argv[2];
        std::filesystem::path outDir = hppPath.has_parent_path() ? hppPath.parent_path() : std::filesystem::current_path();
        std::string libName;
        for (int i = 3; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--lib" && i + 1 < argc) libName = argv[++i];
            else if (std::string_view(argv[i]) == "--out-dir" && i + 1 < argc) outDir = argv[++i];
        }
        std::string err;
        if (!kinet::frontend::CppBridgeGen::writeBridgeFiles(hppPath, outDir, libName, err)) {
            std::cerr << "kn bind error: " << err << '\n';
            return EXIT_FAILURE;
        }
        std::cout << "Generated " << (outDir / (hppPath.stem().string() + "_bridge.cpp")).string()
                  << " and " << (outDir / (hppPath.stem().string() + "_bridge.kn")).string() << '\n';
        return EXIT_SUCCESS;
    }

    const std::filesystem::path stdlibDir = resolveStdlibDir(argc > 0 ? argv[0] : nullptr, KINET_STDLIB_DIR);

    if (argc >= 2) {
        const std::string cmd = argv[1];
        if (cmd == "help" || cmd == "--help" || cmd == "-h") {
            printCliUsage(std::cout);
            return EXIT_SUCCESS;
        }
        if (cmd == "targets" || cmd == "target") {
            auto printTargetTable = [&]() {
                const TargetSpec hostSpec = TargetSpec::host();
                std::cout << "Supported Kinet targets (host: " << hostSpec.shortName() << "):\n";
                for (const TargetSpec& ts : TargetSpec::allBuiltinTargets()) {
                    const bool rtOk = CrossToolchain::isTargetRuntimeInstalled(ts);
                    const ResolvedToolchain tc = CrossToolchain::resolveToolchain(ts);
                    std::cout << "  " << ts.shortName();
                    for (size_t sp = ts.shortName().size(); sp < 16; ++sp) std::cout << ' ';
                    std::cout << ts.llvmTriple();
                    for (size_t sp = ts.llvmTriple().size(); sp < 30; ++sp) std::cout << ' ';
                    std::cout << (rtOk ? "[rt:ok]  " : "[rt:--]  ");
                    if (tc.available) {
                        std::cout << "[cxx: " << std::filesystem::path(tc.cxx).filename().string() << "]";
                    } else {
                        std::cout << "[missing: " << tc.installHint << "]";
                    }
                    if (ts == hostSpec) std::cout << "  (host)";
                    std::cout << '\n';
                }
            };
            if (cmd == "targets" || argc < 3 || std::string_view(argv[2]) == "list") {
                printTargetTable();
                return EXIT_SUCCESS;
            }
            const std::string sub = argv[2];
            if (sub == "add" || sub == "remove") {
                if (argc < 4) {
                    std::cerr << "Usage: kn target " << sub << " <target> [--sysroot P] [--force]\n";
                    return EXIT_FAILURE;
                }
                const auto parsed = TargetSpec::parse(argv[3]);
                if (!parsed) {
                    std::cerr << "Unknown target '" << argv[3] << "'. Run `kn target list` to see valid targets.\n";
                    return EXIT_FAILURE;
                }
                std::filesystem::path sr;
                bool force = false;
                for (int i = 4; i < argc; ++i) {
                    const std::string_view a = argv[i];
                    if (a == "--force" || a == "-f") force = true;
                    else if (a == "--sysroot" && i + 1 < argc) sr = argv[++i];
                }
                std::string err;
                if (sub == "add") {
                    std::cout << "Preparing Kinet runtime for '" << parsed->shortName() << "'...\n";
                    if (!CrossToolchain::buildTargetRuntime(*parsed, sr, force, err, &std::cout)) {
                        std::cerr << "Error: " << err << '\n';
                        return EXIT_FAILURE;
                    }
                    std::cout << "Installed target runtime at: " << CrossToolchain::targetLibDir(*parsed).string() << '\n';
                    return EXIT_SUCCESS;
                } else {
                    if (!CrossToolchain::removeTargetRuntime(*parsed, err)) {
                        std::cerr << "Error: " << err << '\n';
                        return EXIT_FAILURE;
                    }
                    std::cout << "Removed target runtime for '" << parsed->shortName() << "'.\n";
                    return EXIT_SUCCESS;
                }
            }
            std::cerr << "Unknown subcommand 'kn target " << sub << "'. Use: list | add | remove\n";
            return EXIT_FAILURE;
        }
        if (cmd == "version" || cmd == "--version" || cmd == "-v") {
            std::cout << "Kinet CLI v" << KINET_VERSION << "\n"
                      << "Backends: VM, JIT, LLVM AOT\n"
                      << "Stdlib:   " << stdlibDir.string() << "\n";
            return EXIT_SUCCESS;
        }
        if (cmd == "init") {
            bool force = false;
            std::filesystem::path targetDir = std::filesystem::current_path();
            for (int i = 2; i < argc; ++i) {
                const std::string_view a = argv[i];
                if (a == "--force" || a == "-f") force = true;
                else if (a != "--no-color") targetDir = a;
            }
            std::error_code ec;
            std::filesystem::create_directories(targetDir / "src", ec);
            if (ec) {
                std::cerr << "kn init error: failed to create " << targetDir.string() << ": " << ec.message() << "\n";
                return EXIT_FAILURE;
            }
            auto writeTemplate = [&](const std::filesystem::path& p, std::string_view body) {
                if (std::filesystem::exists(p, ec) && !force) {
                    std::cout << "  [skip]   " << p.string() << " (already exists)\n";
                    return;
                }
                std::ofstream out(p, std::ios::binary);
                if (!out) {
                    std::cerr << "  [error]  failed to write " << p.string() << "\n";
                    return;
                }
                out.write(body.data(), static_cast<std::streamsize>(body.size()));
                std::cout << "  [create] " << p.string() << "\n";
            };
            std::cout << "Initializing Kinet project in " << targetDir.string() << "\n";
            writeTemplate(targetDir / "props.kn", kDefaultPropsKn);
            writeTemplate(targetDir / "src" / "main.kn", kDefaultMainKn);
            writeTemplate(targetDir / "AGENTS.md", kDefaultAgentsMd);
            writeTemplate(targetDir / ".gitignore", kDefaultGitignore);
            std::cout << "\nNext steps:\n"
                      << "  kn check " << (targetDir / "src" / "main.kn").string() << "\n"
                      << "  kn run   " << (targetDir / "src" / "main.kn").string() << "\n";
            return EXIT_SUCCESS;
        }
        if (cmd == "clean") {
            bool cleanAll = false;
            std::filesystem::path targetDir = std::filesystem::current_path();
            for (int i = 2; i < argc; ++i) {
                const std::string_view a = argv[i];
                if (a == "--all" || a == "-a") cleanAll = true;
                else if (a != "--no-color") targetDir = a;
            }
            std::error_code ec;
            size_t removed = 0;
            const auto removePath = [&](const std::filesystem::path& p) {
                if (std::filesystem::exists(p, ec)) {
                    std::filesystem::remove_all(p, ec);
                    if (!ec) {
                        std::cout << "Removed " << p.string() << "\n";
                        ++removed;
                    }
                }
            };
            removePath(targetDir / "build");
            if (cleanAll) {
                removePath(targetDir / ".kinet");
            } else {
                removePath(targetDir / ".kinet" / "cache");
            }
            if (removed == 0) {
                std::cout << "Nothing to clean in " << targetDir.string() << "\n";
            }
            return EXIT_SUCCESS;
        }
        if (cmd == "doc") {
            std::string query;
            for (int i = 2; i < argc; ++i) {
                const std::string_view a = argv[i];
                if (a != "--no-color") {
                    query = std::string(a);
                    break;
                }
            }
            auto toLower = [](std::string s) {
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                return s;
            };
            const std::string lowerQ = toLower(query);
            std::vector<std::filesystem::path> stdFiles;
            std::error_code ec;
            for (const auto& ent : std::filesystem::recursive_directory_iterator(stdlibDir, ec)) {
                if (ent.is_regular_file(ec) && ent.path().extension() == ".kn") {
                    stdFiles.push_back(ent.path());
                }
            }
            std::sort(stdFiles.begin(), stdFiles.end());

            if (lowerQ.empty()) {
                std::cout << "Kinet Standard Library (" << stdlibDir.string() << "):\n\n";
                for (const auto& f : stdFiles) {
                    std::ifstream in(f);
                    std::string line, ns;
                    std::vector<std::string> decls;
                    while (std::getline(in, line)) {
                        std::string_view sv(line);
                        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
                        if (sv.starts_with("namespace ")) {
                            ns = std::string(sv.substr(10));
                            while (!ns.empty() && (ns.back() == ';' || ns.back() == '\r' || ns.back() == ' ')) ns.pop_back();
                        } else if (sv.starts_with("class ") || sv.starts_with("contract ") ||
                                   sv.starts_with("enum ") || sv.starts_with("mark ") ||
                                   sv.starts_with("mark-processor ")) {
                            size_t end = sv.find_first_of(" {\r\n(");
                            decls.emplace_back(sv.substr(0, end));
                        }
                    }
                    std::cout << "  " << (ns.empty() ? f.stem().string() : ns)
                              << " (" << f.filename().string() << "): ";
                    for (size_t i = 0; i < decls.size(); ++i) {
                        if (i > 0) std::cout << ", ";
                        std::cout << decls[i];
                    }
                    std::cout << "\n";
                }
                std::cout << "\nRun `kn doc <Name>` (e.g. `kn doc Console` or `kn doc ArrayList`) for details.\n";
                return EXIT_SUCCESS;
            }

            size_t hits = 0;
            for (const auto& f : stdFiles) {
                std::ifstream in(f);
                std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (toLower(content).find(lowerQ) == std::string::npos &&
                    toLower(f.stem().string()).find(lowerQ) == std::string::npos) {
                    continue;
                }
                std::istringstream iss(content);
                std::string line;
                std::vector<std::string> pendingDocs;
                bool matchedFile = toLower(f.stem().string()).find(lowerQ) != std::string::npos;
                bool printedHeader = false;
                while (std::getline(iss, line)) {
                    std::string_view sv(line);
                    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
                    while (!sv.empty() && (sv.back() == '\r' || sv.back() == ' ')) sv.remove_suffix(1);
                    if (sv.starts_with("///")) {
                        sv.remove_prefix(3);
                        if (!sv.empty() && sv.front() == ' ') sv.remove_prefix(1);
                        pendingDocs.emplace_back(sv);
                        continue;
                    }
                    if (sv.starts_with("*")) continue;
                    const bool isTopDecl = sv.starts_with("class ") || sv.starts_with("contract ") ||
                                           sv.starts_with("enum ") || sv.starts_with("mark ") ||
                                           sv.starts_with("mark-processor ");
                    const bool isMemberDecl = sv.starts_with("public ") || sv.starts_with("static ");
                    if ((isTopDecl && (matchedFile || toLower(std::string(sv)).find(lowerQ) != std::string::npos)) ||
                        (isMemberDecl && (matchedFile || printedHeader))) {
                        if (!printedHeader) {
                            std::cout << "=== " << f.filename().string() << " ===\n";
                            printedHeader = true;
                        }
                        if (isMemberDecl) std::cout << "  ";
                        for (const auto& d : pendingDocs) {
                            std::cout << (isMemberDecl ? "  /// " : "/// ") << d << "\n";
                        }
                        std::string sig(sv);
                        if (sig.size() > 1 && sig.back() == '{') {
                            sig.pop_back();
                            while (!sig.empty() && sig.back() == ' ') sig.pop_back();
                        }
                        std::cout << sig << "\n";
                        ++hits;
                    }
                    pendingDocs.clear();
                }
                if (printedHeader) std::cout << "\n";
            }
            if (hits == 0) {
                std::cout << "No stdlib documentation found matching '" << query << "'.\n";
            }
            return EXIT_SUCCESS;
        }
        if ((cmd == "run" && argc >= 3 && std::string_view(argv[2]).ends_with(".kbc")) ||
            cmd.ends_with(".kbc")) {
            std::vector<std::string> rest;
            for (int i = (cmd == "run" ? 2 : 1); i < argc; ++i) rest.emplace_back(argv[i]);
            return runCliCommand({}, stdlibDir, "run", rest);
        }
        if (cmd == "install") {
            bool forceUpdate = false;
            bool quiet = false;
            std::filesystem::path targetPath = std::filesystem::current_path();
            for (int i = 2; i < argc; ++i) {
                const std::string_view a = argv[i];
                if (a == "--update" || a == "-u") forceUpdate = true;
                else if (a == "--quiet" || a == "-q") quiet = true;
                else if (a != "--no-color") targetPath = a;
            }
            std::error_code ec;
            std::filesystem::path propsFile = std::filesystem::is_directory(targetPath, ec)
                ? (targetPath / "props.kn")
                : targetPath;
            if (!std::filesystem::exists(propsFile, ec)) {
                std::cerr << "kn install: props.kn not found at " << propsFile.string() << "\n";
                return EXIT_FAILURE;
            }
            propsFile = std::filesystem::weakly_canonical(propsFile, ec);
            const std::filesystem::path propsDir = propsFile.parent_path();

            DiagnosticRenderer renderer(useColor);
            LoadedUnit pu = loadFile(propsFile, 0);
            if (!pu.ok) {
                for (const auto& d : pu.diagnostics) std::cerr << renderer.render(d, pu.source);
                return EXIT_FAILURE;
            }

            std::set<std::string> visited;
            size_t fetchedCount = 0;
            size_t localCount = 0;
            auto syncProps = [&](auto& self,
                                 const ProjectProps& pr,
                                 const std::filesystem::path& baseDir) -> bool {
                auto handleEntry = [&](const std::string& raw) -> bool {
                    if (raw.empty()) return true;
                    const std::string key = baseDir.string() + "::" + raw;
                    if (!visited.insert(key).second) return true;
                    const PackageSpec spec = parsePackageSpec(raw, baseDir, pr.repositories);
                    if (!spec.isRemote) {
                        ++localCount;
                        return true;
                    }
                    std::filesystem::path resolved;
                    std::string err;
                    if (!fetchRemotePackage(spec, propsDir, forceUpdate, quiet, resolved, err)) {
                        std::cerr << "kn install error: " << err << "\n";
                        return false;
                    }
                    ++fetchedCount;
                    const auto subPropsPath = resolved / "props.kn";
                    if (std::filesystem::is_regular_file(subPropsPath, ec)) {
                        LoadedUnit subUnit = loadFile(subPropsPath, 0);
                        if (subUnit.ok) {
                            const ProjectProps subProps = TypeChecker::parseProps({&subUnit.program});
                            if (!self(self, subProps, resolved)) return false;
                        }
                    }
                    return true;
                };
                for (const auto& plug : pr.plugins) {
                    if (!handleEntry(plug)) return false;
                }
                for (const auto& dep : pr.depends) {
                    if (!handleEntry(dep)) return false;
                }
                for (const auto& sh : pr.shade) {
                    if (!handleEntry(sh)) return false;
                }
                for (const auto& co : pr.compileOnly) {
                    if (!handleEntry(co)) return false;
                }
                for (const auto& ro : pr.runtimeOnly) {
                    if (!handleEntry(ro)) return false;
                }
                for (const auto& td : pr.testDepends) {
                    if (!handleEntry(td)) return false;
                }
                return true;
            };

            ProjectProps rootProps = TypeChecker::parseProps({&pu.program});
            {
                std::vector<LoadedUnit> coreUnits;
                std::vector<const Program*> coreProgs;
                if (loadAllStdlib(stdlibDir, renderer, coreUnits, coreProgs)) {
                    std::string propsErr;
                    if (!executeProps(coreProgs, {&pu.program}, rootProps, &propsErr)) {
                        std::cerr << "kn install error: " << propsErr << "\n";
                        return EXIT_FAILURE;
                    }
                }
            }
            if (!syncProps(syncProps, rootProps, propsDir)) return EXIT_FAILURE;
            if (!quiet) {
                std::cout << "[kinet] install complete: " << fetchedCount
                          << " remote package(s) ready, " << localCount << " local path(s).\n";
            }
            return EXIT_SUCCESS;
        }
        if (cmd == "pack") {
            std::filesystem::path targetPath = ".";
            std::filesystem::path outPath;
            bool installToRepo = false;
            bool packStdlib = false;
            bool quiet = false;
            for (int i = 2; i < argc; ++i) {
                const std::string_view a = argv[i];
                if ((a == "-o" || a == "--out") && i + 1 < argc) outPath = argv[++i];
                else if (a == "--install") installToRepo = true;
                else if (a == "--stdlib") packStdlib = true;
                else if (a == "-q" || a == "--quiet") quiet = true;
                else if (a != "--no-color") targetPath = a;
            }
            std::error_code ec;
            auto readBinary = [](const std::filesystem::path& fp) -> std::vector<uint8_t> {
                std::ifstream in(fp, std::ios::binary | std::ios::ate);
                if (!in) return {};
                const auto sz = in.tellg();
                if (sz <= 0) return {};
                std::vector<uint8_t> buf(static_cast<size_t>(sz));
                in.seekg(0);
                in.read(reinterpret_cast<char*>(buf.data()), sz);
                return buf;
            };

            if (packStdlib) {
                const std::filesystem::path srcStd = (targetPath != "." && std::filesystem::is_directory(targetPath, ec))
                    ? targetPath
                    : stdlibDir;
                if (outPath.empty()) {
                    outPath = getKinetHomeDir() / "lib" / "kinet-std.kar";
                }
                KarArchive arch;
                const std::string manifest =
                    std::string("{\n  \"name\": \"kinet-std\",\n  \"version\": \"") + KINET_VERSION +
                    "\",\n  \"kind\": \"stdlib\"\n}\n";
                arch.addTextEntry("META-INF/manifest.json", manifest);
                size_t count = 0;
                for (auto it = std::filesystem::recursive_directory_iterator(srcStd, ec);
                     it != std::filesystem::recursive_directory_iterator(); ++it) {
                    if (it->is_regular_file(ec) && it->path().extension() == ".kn") {
                        const auto rel = std::filesystem::relative(it->path(), srcStd, ec);
                        std::string relStr = rel.generic_string();
                        arch.addEntry("sources/" + relStr, readBinary(it->path()));
                        ++count;
                    }
                }
                std::string wErr;
                if (!arch.writeToFile(outPath, &wErr)) {
                    std::cerr << "kn pack --stdlib error: " << wErr << "\n";
                    return EXIT_FAILURE;
                }
                if (!quiet) {
                    std::cout << "[kinet] packed stdlib (" << count << " files) -> " << outPath.string() << "\n";
                }
                return EXIT_SUCCESS;
            }

            std::filesystem::path propsFile = std::filesystem::is_directory(targetPath, ec)
                ? (targetPath / "props.kn")
                : targetPath;
            std::filesystem::path projRoot = std::filesystem::is_directory(targetPath, ec)
                ? targetPath
                : propsFile.parent_path();
            if (projRoot.empty()) projRoot = std::filesystem::current_path();
            projRoot = std::filesystem::weakly_canonical(projRoot, ec);

            ProjectProps pr;
            DiagnosticRenderer renderer(useColor);
            if (std::filesystem::exists(propsFile, ec)) {
                LoadedUnit pu = loadFile(propsFile, 0);
                if (!pu.ok) {
                    for (const auto& d : pu.diagnostics) std::cerr << renderer.render(d, pu.source);
                    return EXIT_FAILURE;
                }
                pr = TypeChecker::parseProps({&pu.program});
            }
            const std::string pkgName = pr.name.empty() ? projRoot.filename().string() : pr.name;
            const std::string pkgVer = pr.version.empty() ? "0.1.0" : pr.version;
            if (outPath.empty()) {
                outPath = projRoot / "build" / (pkgName + "-" + pkgVer + ".kar");
            }

            std::vector<LoadedUnit> coreUnits;
            std::vector<const Program*> coreProgs;
            if (!loadAllStdlib(stdlibDir, renderer, coreUnits, coreProgs)) return EXIT_FAILURE;

            if (std::filesystem::exists(propsFile, ec)) {
                LoadedUnit pu = loadFile(propsFile, 0);
                if (pu.ok) {
                    std::string propsErr;
                    if (!executeProps(coreProgs, {&pu.program}, pr, &propsErr)) {
                        std::cerr << "kn pack error: " << propsErr << "\n";
                        return EXIT_FAILURE;
                    }
                }
            }

            std::vector<LoadedUnit> projUnits;
            std::vector<std::filesystem::path> projFiles;
            auto isIgnoredDir = [](const std::filesystem::path& p) {
                const std::string fn = p.filename().string();
                return fn == ".git" || fn == "build" || fn == ".kinet" ||
                       fn == "tests" || fn == "test" ||
                       fn == "examples" || fn == "example" || fn.starts_with("cmake-build-");
            };
            for (auto it = std::filesystem::recursive_directory_iterator(projRoot, ec);
                 it != std::filesystem::recursive_directory_iterator(); ++it) {
                if (it->is_directory(ec) && isIgnoredDir(it->path())) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (it->is_regular_file(ec) && it->path().extension() == ".kn" && it->path().filename() != "props.kn") {
                    projFiles.push_back(it->path());
                }
            }
            std::sort(projFiles.begin(), projFiles.end());

            KarArchive arch;
            for (const auto& pf : projFiles) {
                const auto rel = std::filesystem::relative(pf, projRoot, ec);
                arch.addEntry("sources/" + rel.generic_string(), readBinary(pf));
                LoadedUnit u = loadFile(pf, static_cast<uint16_t>(projUnits.size()));
                if (!u.ok) {
                    for (const auto& d : u.diagnostics) std::cerr << renderer.render(d, u.source);
                    return EXIT_FAILURE;
                }
                projUnits.push_back(std::move(u));
            }
            for (const auto& r : pr.resources) {
                std::filesystem::path rp = std::filesystem::path(r);
                if (rp.is_relative()) rp = projRoot / rp;
                if (std::filesystem::is_regular_file(rp, ec)) {
                    arch.addEntry("resources/" + std::filesystem::relative(rp, projRoot, ec).generic_string(), readBinary(rp));
                } else if (std::filesystem::is_directory(rp, ec)) {
                    for (auto it = std::filesystem::recursive_directory_iterator(rp, ec);
                         it != std::filesystem::recursive_directory_iterator(); ++it) {
                        if (it->is_regular_file(ec)) {
                            arch.addEntry("resources/" + std::filesystem::relative(it->path(), projRoot, ec).generic_string(), readBinary(it->path()));
                        }
                    }
                }
            }
            for (const auto& nl : pr.nativeLibs) {
                std::filesystem::path np(nl);
                if (np.is_relative()) np = projRoot / np;
                if (std::filesystem::is_regular_file(np, ec)) {
                    const std::string plat = TargetSpec::host().karPlatformId();
                    arch.addEntry("native/" + plat + "/" + np.filename().string(), readBinary(np));
                }
            }

            std::vector<LoadedUnit> depUnits;
            std::set<std::filesystem::path> packLoadedFiles;
            for (const auto& pf : projFiles) {
                const auto cf = std::filesystem::weakly_canonical(pf, ec);
                if (!cf.empty()) packLoadedFiles.insert(cf);
            }
            std::set<std::string> packVisited;
            auto isPackIgnored = [](const std::filesystem::path& p) {
                const std::string fn = p.filename().string();
                return fn == ".git" || fn == "build" || fn == ".kinet" ||
                       fn == "tests" || fn == "test" ||
                       fn == "examples" || fn == "example" || fn.starts_with("cmake-build-");
            };
            auto loadPackDep = [&](auto& self,
                                   const std::string& rawPath,
                                   const std::filesystem::path& baseDir,
                                   const std::vector<std::string>& repos,
                                   bool embedShaded) -> bool {
                if (rawPath.empty()) return true;
                const std::string key = baseDir.string() + "::" + rawPath + (embedShaded ? "::shade" : "");
                if (!packVisited.insert(key).second) return true;

                std::error_code dec;
                std::filesystem::path p;
                const PackageSpec spec = parsePackageSpec(rawPath, baseDir, repos);
                if (spec.isRemote) {
                    std::string fetchErr;
                    if (!fetchRemotePackage(spec, projRoot, false, quiet, p, fetchErr)) {
                        std::cerr << "kn pack dependency error: " << fetchErr << "\n";
                        return false;
                    }
                } else {
                    p = std::filesystem::path(rawPath);
                    if (p.is_relative() && !baseDir.empty()) p = baseDir / p;
                }
                p = std::filesystem::weakly_canonical(p, dec);
                if (p.empty() || !std::filesystem::exists(p, dec)) return true;

                auto addDepFile = [&](const std::filesystem::path& fp, const std::string& shadePrefix) {
                    const auto cf = std::filesystem::weakly_canonical(fp, dec);
                    if (cf.empty() || !packLoadedFiles.insert(cf).second) return true;
                    LoadedUnit du = loadFile(cf, static_cast<uint16_t>(projUnits.size() + depUnits.size()));
                    if (!du.ok) {
                        for (const auto& d : du.diagnostics) std::cerr << renderer.render(d, du.source);
                        return false;
                    }
                    if (embedShaded && !shadePrefix.empty()) {
                        arch.addEntry("sources/shaded/" + shadePrefix + "/" + cf.filename().string(), readBinary(cf));
                    }
                    depUnits.push_back(std::move(du));
                    return true;
                };

                if (std::filesystem::is_regular_file(p, dec) && p.extension() == ".kar") {
                    std::string kerr;
                    const auto depArch = KarArchive::readFromFile(p, &kerr);
                    if (depArch) {
                        for (const KarEntry* e : depArch->entriesWithPrefix("sources/")) {
                            if (!e->path.ends_with(".kn")) continue;
                            std::string src(e->data.begin(), e->data.end());
                            LoadedUnit du = loadSource(std::filesystem::path(e->path).filename().string(),
                                                       src,
                                                       static_cast<uint16_t>(projUnits.size() + depUnits.size()));
                            if (du.ok) {
                                if (embedShaded) {
                                    arch.addTextEntry("sources/shaded/" + p.stem().string() + "/" +
                                                      std::filesystem::path(e->path).filename().string(), src);
                                }
                                depUnits.push_back(std::move(du));
                            }
                        }
                    }
                } else if (std::filesystem::is_regular_file(p, dec) && p.extension() == ".kn") {
                    if (!addDepFile(p, embedShaded ? p.stem().string() : "")) return false;
                } else if (std::filesystem::is_directory(p, dec)) {
                    const std::string depName = p.filename().string();
                    const auto subPropsPath = p / "props.kn";
                    if (std::filesystem::is_regular_file(subPropsPath, dec)) {
                        LoadedUnit subUnit = loadFile(subPropsPath, 0);
                        if (subUnit.ok) {
                            const ProjectProps subProps = TypeChecker::parseProps({&subUnit.program});
                            for (const auto& plug : subProps.plugins) {
                                if (!self(self, plug, p, subProps.repositories, embedShaded)) return false;
                            }
                            for (const auto& dep : subProps.depends) {
                                if (!self(self, dep, p, subProps.repositories, embedShaded)) return false;
                            }
                            for (const auto& sh : subProps.shade) {
                                if (!self(self, sh, p, subProps.repositories, true)) return false;
                            }
                            if (embedShaded) {
                                const std::string plat = TargetSpec::host().karPlatformId();
                                for (const auto& nl : subProps.nativeLibs) {
                                    std::filesystem::path np(nl);
                                    if (np.is_relative()) np = p / np;
                                    if (std::filesystem::is_regular_file(np, dec)) {
                                        arch.addEntry("native/" + plat + "/" + np.filename().string(), readBinary(np));
                                    }
                                }
                            }
                        }
                    }
                    std::vector<std::filesystem::path> depFiles;
                    for (auto it = std::filesystem::recursive_directory_iterator(p, dec);
                         it != std::filesystem::recursive_directory_iterator(); ++it) {
                        if (it->is_directory(dec) && isPackIgnored(it->path())) {
                            it.disable_recursion_pending();
                            continue;
                        }
                        if (it->is_regular_file(dec) && it->path().extension() == ".kn" &&
                            it->path().filename() != "props.kn") {
                            depFiles.push_back(it->path());
                        }
                    }
                    std::sort(depFiles.begin(), depFiles.end());
                    for (const auto& df : depFiles) {
                        if (!addDepFile(df, embedShaded ? depName : "")) return false;
                    }
                }
                return true;
            };

            for (const auto& plug : pr.plugins) {
                if (!loadPackDep(loadPackDep, plug, projRoot, pr.repositories, false)) return EXIT_FAILURE;
            }
            for (const auto& dep : pr.depends) {
                if (!loadPackDep(loadPackDep, dep, projRoot, pr.repositories, false)) return EXIT_FAILURE;
            }
            for (const auto& co : pr.compileOnly) {
                if (!loadPackDep(loadPackDep, co, projRoot, pr.repositories, false)) return EXIT_FAILURE;
            }
            for (const auto& sh : pr.shade) {
                if (!loadPackDep(loadPackDep, sh, projRoot, pr.repositories, true)) return EXIT_FAILURE;
            }

            std::vector<const Program*> allProgs;
            allProgs.reserve(depUnits.size() + projUnits.size() + coreProgs.size());
            for (const auto& du : depUnits) allProgs.push_back(&du.program);
            for (const auto& u : projUnits) allProgs.push_back(&u.program);
            for (const auto* cp : coreProgs) allProgs.push_back(cp);
            TypeChecker tc;
            attachNativeMarkProcessors(tc);
            const SemaContext sema = tc.analyze(allProgs);
            if (sema.hasErrors()) {
                for (const auto& d : sema.diagnostics) {
                    if (!d.isWarning) {
                        const std::string fname = d.span.fileId < projUnits.size() ? projUnits[d.span.fileId].filename : "";
                        const std::string_view src = d.span.fileId < projUnits.size() ? std::string_view(projUnits[d.span.fileId].source) : std::string_view{};
                        std::cerr << renderer.render(Diagnostic{
                            .severity = DiagSeverity::Error,
                            .code = "E2001",
                            .message = d.message,
                            .filename = fname,
                            .span = d.span
                        }, src);
                    }
                }
                return EXIT_FAILURE;
            }
            Compiler comp;
            const CompileResult cres = comp.compile(allProgs, sema);
            if (!cres.ok()) {
                for (const auto& e : cres.errors) std::cerr << "Compile error: " << e.message << "\n";
                return EXIT_FAILURE;
            }
            std::string resolvedEntry = pr.entry;
            if (resolvedEntry.empty()) resolvedEntry = resolveEntryPoint(cres.module, "", false);
            arch.addEntry("classes.kbc", KbcSerializer::serialize(cres.module));

            const std::string kindStr = (pr.kind == ProjectKind::Library) ? "library"
                                      : (pr.kind == ProjectKind::Plugin) ? "plugin" : "app";
            std::string depsJson = "[";
            for (size_t di = 0; di < pr.depends.size(); ++di) {
                if (di > 0) depsJson += ", ";
                depsJson += "\"" + KarArchive::jsonEscape(pr.depends[di]) + "\"";
            }
            depsJson += "]";
            std::string manifest = "{\n"
                "  \"name\": \"" + KarArchive::jsonEscape(pkgName) + "\",\n"
                "  \"version\": \"" + KarArchive::jsonEscape(pkgVer) + "\",\n"
                "  \"kind\": \"" + kindStr + "\",\n"
                "  \"entry\": \"" + KarArchive::jsonEscape(resolvedEntry) + "\",\n"
                "  \"kinetVersion\": \"" + KarArchive::jsonEscape(pr.kinetVersion.empty() ? KINET_VERSION : pr.kinetVersion) + "\",\n"
                "  \"depends\": " + depsJson + "\n"
                "}\n";
            arch.addTextEntry("META-INF/manifest.json", manifest);

            std::string wErr;
            if (!arch.writeToFile(outPath, &wErr)) {
                std::cerr << "kn pack error: " << wErr << "\n";
                return EXIT_FAILURE;
            }
            if (!quiet) {
                std::cout << "[kinet] packed " << pkgName << "@" << pkgVer << " (" << kindStr << ") -> " << outPath.string() << "\n";
            }
            if (installToRepo) {
                const std::filesystem::path repoDest = getLocalRepoDir() / pkgName / pkgVer / (pkgName + "-" + pkgVer + ".kar");
                if (!arch.writeToFile(repoDest, &wErr)) {
                    std::cerr << "kn pack --install error: " << wErr << "\n";
                    return EXIT_FAILURE;
                }
                if (!quiet) {
                    std::cout << "[kinet] installed -> " << repoDest.string() << "\n";
                }
            }
            return EXIT_SUCCESS;
        }
        if (cmd == "keywords") {
            for (const auto& [kw, kind] : Lexer::allKeywords()) {
                const bool isType = (kind == TokenKind::KwInt || kind == TokenKind::KwLong ||
                    kind == TokenKind::KwShort || kind == TokenKind::KwByte ||
                    kind == TokenKind::KwUint || kind == TokenKind::KwUlong ||
                    kind == TokenKind::KwUshort || kind == TokenKind::KwUbyte ||
                    kind == TokenKind::KwFloat || kind == TokenKind::KwDouble ||
                    kind == TokenKind::KwBool || kind == TokenKind::KwBit ||
                    kind == TokenKind::KwSbit || kind == TokenKind::KwNone ||
                    kind == TokenKind::KwAny);
                std::cout << (isType ? "type:" : "kw:") << kw << "\n";
            }
            return EXIT_SUCCESS;
        }
        if (cmd == "lsp") {
            DiagnosticRenderer renderer(false);
            std::vector<LoadedUnit> coreUnits;
            std::vector<const Program*> coreProgs;
            const bool explicitStdDir = (std::getenv("KINET_STDLIB_DIR") != nullptr);
            const std::filesystem::path stdKar = explicitStdDir ? std::filesystem::path{} : resolveStdlibKar(argv[0]);
            if (!stdKar.empty() && loadAllStdlibFromKar(stdKar, renderer, coreUnits, coreProgs)) {
                // Loaded immutable stdlib from kinet-std.kar
            } else {
                coreUnits.clear();
                coreProgs.clear();
                if (!loadAllStdlib(stdlibDir, renderer, coreUnits, coreProgs)) {
                    return EXIT_FAILURE;
                }
            }
            return runLspServer(coreUnits);
        }
        if (cmd == "run" || cmd == "check" || cmd == "build") {
            DiagnosticRenderer renderer(useColor);
            std::vector<LoadedUnit> coreUnits;
            std::vector<const Program*> coreProgs;
            const bool explicitStdDir = (std::getenv("KINET_STDLIB_DIR") != nullptr);
            const std::filesystem::path stdKar = explicitStdDir ? std::filesystem::path{} : resolveStdlibKar(argv[0]);
            if (!stdKar.empty() && loadAllStdlibFromKar(stdKar, renderer, coreUnits, coreProgs)) {
                // Loaded immutable stdlib from kinet-std.kar
            } else {
                coreUnits.clear();
                coreProgs.clear();
                if (!loadAllStdlib(stdlibDir, renderer, coreUnits, coreProgs)) {
                    return EXIT_FAILURE;
                }
            }
            std::vector<std::string> rest;
            for (int i = 2; i < argc; ++i) rest.emplace_back(argv[i]);
            return runCliCommand(coreUnits, stdlibDir, cmd, rest);
        }
        if (cmd.ends_with(".kn") || cmd.ends_with(".kbc") || cmd.ends_with(".kar")) {
            DiagnosticRenderer renderer(useColor);
            std::vector<LoadedUnit> coreUnits;
            std::vector<const Program*> coreProgs;
            const bool explicitStdDir = (std::getenv("KINET_STDLIB_DIR") != nullptr);
            const std::filesystem::path stdKar = explicitStdDir ? std::filesystem::path{} : resolveStdlibKar(argv[0]);
            if (!stdKar.empty() && loadAllStdlibFromKar(stdKar, renderer, coreUnits, coreProgs)) {
                // Loaded immutable stdlib from kinet-std.kar
            } else {
                coreUnits.clear();
                coreProgs.clear();
                if (!loadAllStdlib(stdlibDir, renderer, coreUnits, coreProgs)) {
                    return EXIT_FAILURE;
                }
            }
            std::vector<std::string> rest;
            for (int i = 1; i < argc; ++i) rest.emplace_back(argv[i]);
            return runCliCommand(coreUnits, stdlibDir, "run", rest);
        }
    }

    printCliUsage(std::cerr);
    return EXIT_FAILURE;
}
