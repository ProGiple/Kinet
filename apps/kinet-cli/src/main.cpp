#include "kinet/core/Diagnostics.hpp"
#include "kinet/core/StdlibLoader.hpp"
#include "kinet/frontend/CppBridgeGen.hpp"
#include "kinet/ir/Compiler.hpp"
#include "kinet/ir/Serializer.hpp"
#include "kinet/sema/TypeChecker.hpp"
#include "kinet/vm/MarkProcessorBridge.hpp"
#include "kinet/vm/Vm.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kinet::core;
using namespace kinet::frontend;
using namespace kinet::sema;
using namespace kinet::ir;
using namespace kinet::vm;

using Clock = std::chrono::steady_clock;

std::string findDefaultEntry(const BytecodeModule& mod) {
    for (const auto& fn : mod.functions) {
        if (fn.name.ends_with("::main") || fn.name.ends_with("::startProgram")) {
            return fn.name;
        }
    }
    return {};
}

int runCliCommand(const std::vector<const Program*>& coreProgs,
                  const std::string& command,
                  const std::vector<std::string>& args) {
    bool useColor = true;
    bool debugMode = false;
    bool disasmMode = false;
    DiagMode diagMode = DiagMode::Normal;
    std::string entryName;
    std::vector<std::filesystem::path> files;

    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--no-color") {
            useColor = false;
        } else if (args[i] == "--debug") {
            debugMode = true;
        } else if (args[i] == "--disasm") {
            disasmMode = true;
        } else if (args[i] == "--diag=compact") {
            diagMode = DiagMode::Compact;
        } else if (args[i] == "--diag=normal") {
            diagMode = DiagMode::Normal;
        } else if (args[i] == "--diag=learn") {
            diagMode = DiagMode::Learn;
        } else if (args[i] == "--entry" && i + 1 < args.size()) {
            entryName = args[++i];
        } else {
            files.emplace_back(args[i]);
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
        if (entryName.empty()) entryName = findDefaultEntry(*modOpt);
        VirtualMachine vm;
        VmConfig vmCfg{.debugTrace = debugMode, .traceOut = &std::cout};
        const VmResult res = vm.execute(*modOpt, entryName, vmCfg);
        for (const auto& line : res.output) std::cout << line << '\n';
        return res.ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    std::vector<LoadedUnit> units;
    units.reserve(files.size());
    double totalLexMs = 0.0;
    double totalParseMs = 0.0;
    size_t totalTokens = 0;
    size_t totalDecls = 0;

    for (const auto& f : files) {
        LoadedUnit u = loadFile(f);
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

    std::vector<const Program*> allProgs;
    allProgs.reserve(coreProgs.size() + units.size());
    for (const Program* cp : coreProgs) allProgs.push_back(cp);
    for (const auto& u : units) allProgs.push_back(&u.program);

    const auto tSema = Clock::now();
    TypeChecker checker;
    checker.marks().setStrictUnknownMarks(true);
    attachNativeMarkProcessors(checker);
    const SemaContext sema = checker.analyze(allProgs);
    const double semaMs = msSince(tSema);

    const std::string_view primarySrc = units.back().source;
    const std::string& primaryName = units.back().filename;

    for (const auto& d : sema.diagnostics) {
        Diagnostic diag{
            .severity = d.isWarning ? DiagSeverity::Warning : DiagSeverity::Error,
            .code = d.isWarning ? "W2001" : "E2001",
            .message = d.message,
            .hint = DiagnosticRenderer::inferHint(d.message),
            .contextLabel = d.contextLabel,
            .filename = primaryName,
            .span = d.span,
            .secondarySpan = d.secondarySpan,
            .secondaryLabel = d.secondaryLabel
        };
        std::cerr << renderer.render(diag, primarySrc);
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
        std::cout << renderer.renderPipelineBanner(primaryName, phases, debugMode);
        return EXIT_SUCCESS;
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
        const std::string outPath = files.back().stem().string() + ".kbc";
        if (!KbcSerializer::saveToFile(outPath, compiled.module)) {
            std::cerr << "Failed to write " << outPath << '\n';
            return EXIT_FAILURE;
        }
        phases.push_back(PhaseTiming{"BUILD", irMs, "wrote " + outPath, true});
        std::cout << renderer.renderPipelineBanner(outPath, phases, debugMode);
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

    if (entryName.empty()) {
        entryName = findDefaultEntry(compiled.module);
    }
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

    const auto tVm = Clock::now();
    VirtualMachine vm;
    VmConfig vmCfg{.debugTrace = debugMode, .traceOut = &std::cout};
    const VmResult res = vm.execute(compiled.module, entryName, vmCfg);
    const double vmMs = msSince(tVm);

    phases.push_back(PhaseTiming{
        "VM", vmMs,
        std::to_string(res.instructionsExecuted) + " ops, leaks=" + std::to_string(res.liveOwnedAfterRun),
        res.ok
    });

    std::cout << renderer.renderPipelineBanner(entryName, phases, debugMode);

    for (const auto& line : res.output) {
        std::cout << line << '\n';
    }

    if (!res.ok) {
        std::cerr << renderer.render(Diagnostic{
            .severity = DiagSeverity::Error,
            .code = "E4001",
            .message = res.error,
            .hint = DiagnosticRenderer::inferHint(res.error),
            .filename = primaryName,
            .span = {},
            .stackTrace = res.stackTrace
        }, {});
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}


} // namespace

int main(int argc, char** argv) {
    bool useColor = true;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--no-color") useColor = false;
    }

    if (argc >= 3 && std::string_view(argv[1]) == "--explain") {
        std::cout << DiagnosticRenderer::explainCode(argv[2]) << "\n";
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

    if (argc >= 2) {
        const std::string cmd = argv[1];
        if (cmd == "run" || cmd == "check" || cmd == "build") {
            DiagnosticRenderer renderer(useColor);
            std::vector<LoadedUnit> coreUnits;
            std::vector<const Program*> coreProgs;
            if (!loadAllStdlib(std::filesystem::path(KINET_STDLIB_DIR), renderer, coreUnits, coreProgs)) {
                return EXIT_FAILURE;
            }
            std::vector<std::string> rest;
            for (int i = 2; i < argc; ++i) rest.emplace_back(argv[i]);
            return runCliCommand(coreProgs, cmd, rest);
        }
    }

    std::cerr << "Kinet CLI v0.6.3\n"
              << "Commands:\n"
              << "  kn run   <files...> [--entry C::m] [--debug] [--disasm] Compile and execute\n"
              << "  kn build <files...> [--out file.kbc]                    Compile to .kbc bytecode\n"
              << "  kn check <files...> [--no-color]                        Type-check only\n"
              << "  kn bind  <header.hpp> [--lib lib.so] [--out-dir dir]   Generate C++ FFI bridge\n";
    return EXIT_FAILURE;
}
