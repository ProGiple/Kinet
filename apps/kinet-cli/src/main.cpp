#include "kinet/core/Diagnostics.hpp"
#include "kinet/frontend/Lexer.hpp"
#include "kinet/frontend/Parser.hpp"
#include "kinet/frontend/CppBridgeGen.hpp"
#include "kinet/ir/Compiler.hpp"
#include "kinet/ir/Optimizer.hpp"
#include "kinet/ir/Serializer.hpp"
#include "kinet/sema/TypeChecker.hpp"
#include "kinet/vm/MarkProcessorBridge.hpp"
#include "kinet/vm/Vm.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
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

double msSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct LoadedUnit {
    std::string filename;
    std::string source;
    Program program;
    std::vector<Diagnostic> diagnostics;
    bool ok = false;
    double lexMs = 0.0;
    double parseMs = 0.0;
    size_t tokenCount = 0;
};

LoadedUnit loadSource(std::string filename, std::string source) {
    LoadedUnit unit;
    unit.filename = std::move(filename);
    unit.source = std::move(source);

    const auto tLex = Clock::now();
    Lexer lex(unit.source);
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

    const auto tParse = Clock::now();
    Parser parser(lexRes.tokens, unit.source);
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

LoadedUnit loadFile(const std::filesystem::path& path) {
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

std::vector<LoadedUnit> loadCoreStdlib(const std::filesystem::path& coreDir) {
    std::vector<std::filesystem::path> files;
    if (std::filesystem::exists(coreDir) && std::filesystem::is_directory(coreDir)) {
        for (const auto& entry : std::filesystem::directory_iterator(coreDir)) {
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

class TestSuite {
public:
    explicit TestSuite(std::vector<const Program*> coreProgs, bool useColor = true) noexcept
        : coreProgs_(std::move(coreProgs)), ansi_(useColor) {}

    void expectBool(std::string_view name, bool cond, std::string_view detail = {}) {
        ++total_;
        if (cond) pass(name, detail);
        else fail(name, detail.empty() ? "condition was false" : std::string(detail));
    }

    void expectParseError(std::string_view name, std::string_view src) {
        ++total_;
        Lexer lex(src);
        const auto lr = lex.tokenize();
        if (!lr.errors.empty()) {
            fail(name, "unexpected lex error: " + lr.errors.front().message);
            return;
        }
        Parser parser(lr.tokens, src);
        (void)parser.parseProgram();
        if (!parser.hasErrors()) {
            fail(name, "expected parse error, got clean parse");
            return;
        }
        pass(name, parser.errors().front().message);
    }

    void expectSema(std::string_view name,
                    std::string_view src,
                    bool expectErr,
                    bool strictMarks = true) {
        expectSemaMulti(name, {src}, expectErr, strictMarks);
    }

    void expectSemaMulti(std::string_view name,
                         const std::vector<std::string_view>& sources,
                         bool expectErr,
                         bool strictMarks = true) {
        ++total_;
        std::vector<Program> progs;
        progs.reserve(sources.size());
        for (const auto src : sources) {
            Lexer lex(src);
            const auto lr = lex.tokenize();
            if (!lr.errors.empty()) {
                fail(name, "lex error: " + lr.errors.front().message);
                return;
            }
            Parser parser(lr.tokens, src);
            Program prog = parser.parseProgram();
            if (parser.hasErrors()) {
                fail(name, "parse error: " + parser.errors().front().message);
                return;
            }
            progs.push_back(std::move(prog));
        }

        std::vector<const Program*> allProgs;
        allProgs.reserve(coreProgs_.size() + progs.size());
        for (const Program* cp : coreProgs_) allProgs.push_back(cp);
        for (const auto& p : progs) allProgs.push_back(&p);

        TypeChecker checker;
        checker.marks().setStrictUnknownMarks(strictMarks);
        attachNativeMarkProcessors(checker);

        const SemaContext sema = checker.analyze(allProgs);
        if (sema.hasErrors() != expectErr) {
            std::ostringstream details;
            details << "expected " << (expectErr ? "sema error" : "clean sema");
            for (const auto& d : sema.diagnostics) {
                details << "\n  " << (d.isWarning ? "[WARN] " : "[ERR]  ")
                        << d.span.line << ':' << d.span.column << ' ' << d.message;
            }
            fail(name, details.str());
            return;
        }
        std::string firstErr;
        for (const auto& d : sema.diagnostics) {
            if (!d.isWarning) { firstErr = d.message; break; }
        }
        pass(name, firstErr);
    }

    void expectVmOutput(std::string_view name,
                        std::string_view src,
                        std::string_view entry,
                        const std::vector<std::string>& expected) {
        expectVmOutputMulti(name, {src}, entry, expected);
    }

    void expectVmOutputMulti(std::string_view name,
                             const std::vector<std::string_view>& sources,
                             std::string_view entry,
                             const std::vector<std::string>& expected) {
        ++total_;
        const VmResult res = compileAndRunMulti(sources, entry);
        if (!res.ok) {
            fail(name, res.error);
            return;
        }
        if (res.liveOwnedAfterRun != 0) {
            fail(name, "memory leak: " + std::to_string(res.liveOwnedAfterRun) + " owned object(s) not freed");
            return;
        }
        if (res.output != expected) {
            std::ostringstream details;
            details << "output mismatch\n  expected:";
            for (const auto& s : expected) details << " [" << s << ']';
            details << "\n  actual:  ";
            for (const auto& s : res.output) details << " [" << s << ']';
            fail(name, details.str());
            return;
        }
        pass(name);
    }

    void expectVmCheck(std::string_view name,
                       std::string_view src,
                       std::string_view entry,
                       const std::vector<std::string>& expectedOutput,
                       std::function<bool(const VmResult&, std::string&)> predicate) {
        ++total_;
        const VmResult res = compileAndRunMulti({src}, entry);
        if (!res.ok) {
            fail(name, res.error);
            return;
        }
        if (res.liveOwnedAfterRun != 0) {
            fail(name, "memory leak: " + std::to_string(res.liveOwnedAfterRun) + " owned object(s) not freed");
            return;
        }
        if (res.output != expectedOutput) {
            fail(name, "output mismatch");
            return;
        }
        std::string note;
        if (!predicate(res, note)) {
            fail(name, note.empty() ? "VM predicate failed" : note);
            return;
        }
        pass(name, note);
    }

    void expectKbcRoundTrip(std::string_view name,
                            std::string_view src,
                            std::string_view entry,
                            const std::vector<std::string>& expected) {
        ++total_;
        Lexer lex(src);
        const auto lr = lex.tokenize();
        if (!lr.errors.empty()) { fail(name, lr.errors.front().message); return; }
        Parser parser(lr.tokens, src);
        Program prog = parser.parseProgram();
        if (parser.hasErrors()) { fail(name, parser.errors().front().message); return; }
        std::vector<const Program*> all = coreProgs_;
        all.push_back(&prog);
        TypeChecker tc;
        tc.marks().setStrictUnknownMarks(true);
        attachNativeMarkProcessors(tc);
        const SemaContext sema = tc.analyze(all);
        if (sema.hasErrors()) { fail(name, sema.diagnostics.front().message); return; }
        Compiler comp;
        const CompileResult cr = comp.compile(prog, sema);
        if (!cr.ok()) { fail(name, cr.errors.front().message); return; }
        const auto bytes = KbcSerializer::serialize(cr.module);
        std::string err;
        const auto loaded = KbcSerializer::deserialize(bytes, &err);
        if (!loaded) { fail(name, "deserialize failed: " + err); return; }
        VirtualMachine vm;
        const VmResult res = vm.execute(*loaded, entry);
        if (!res.ok || res.output != expected || res.liveOwnedAfterRun != 0) {
            std::string msg = res.ok ? ("output/leak mismatch (leaks=" + std::to_string(res.liveOwnedAfterRun) + "): ") : res.error;
            if (res.ok) {
                for (const auto& line : res.output) msg += "[" + line + "] ";
            }
            fail(name, msg);
            return;
        }
        pass(name, std::to_string(bytes.size()) + " bytes");
    }

    void expectVmError(std::string_view name,
                       std::string_view src,
                       std::string_view entry,
                       std::string_view expectedSubstr) {
        ++total_;
        const VmResult res = compileAndRunMulti({src}, entry);
        if (res.ok || res.error.find(expectedSubstr) == std::string::npos) {
            fail(name, "expected runtime error containing '" + std::string(expectedSubstr) +
                       "', got: " + (res.ok ? std::string("OK") : res.error));
            return;
        }
        pass(name, res.error);
    }

    int summary() const {
        std::cout << "\n" << ansi_.magenta() << "========================================" << ansi_.reset() << "\n"
                  << ansi_.bold() << (passed_ == total_ ? ansi_.green() : ansi_.red())
                  << "Total: " << passed_ << " / " << total_ << " passed" << ansi_.reset() << "\n"
                  << ansi_.magenta() << "========================================" << ansi_.reset() << "\n";
        return (passed_ == total_) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

private:
    VmResult compileAndRunMulti(const std::vector<std::string_view>& sources,
                                std::string_view entry) {
        VmResult err;
        err.ok = false;

        std::vector<Program> progs;
        progs.reserve(sources.size());
        for (const auto src : sources) {
            Lexer lex(src);
            const auto lr = lex.tokenize();
            if (!lr.errors.empty()) {
                err.error = "lex error: " + lr.errors.front().message;
                return err;
            }
            Parser parser(lr.tokens, src);
            Program prog = parser.parseProgram();
            if (parser.hasErrors()) {
                err.error = "parse error: " + parser.errors().front().message;
                return err;
            }
            progs.push_back(std::move(prog));
        }

        std::vector<const Program*> allProgs;
        allProgs.reserve(coreProgs_.size() + progs.size());
        for (const Program* cp : coreProgs_) allProgs.push_back(cp);
        for (const auto& p : progs) allProgs.push_back(&p);

        TypeChecker checker;
        checker.marks().setStrictUnknownMarks(true);
        attachNativeMarkProcessors(checker);
        const SemaContext sema = checker.analyze(allProgs);
        if (sema.hasErrors()) {
            for (const auto& d : sema.diagnostics) {
                if (!d.isWarning) { err.error = "sema error: " + d.message; return err; }
            }
        }

        std::vector<const Program*> userProgs;
        userProgs.reserve(progs.size());
        for (const auto& p : progs) userProgs.push_back(&p);

        Compiler compiler;
        const CompileResult compiled = compiler.compile(userProgs, sema);
        if (!compiled.ok()) {
            err.error = "ir error: " + compiled.errors.front().message;
            return err;
        }

        VirtualMachine vm;
        return vm.execute(compiled.module, entry);
    }

    void pass(std::string_view name, std::string_view note = {}) {
        ++passed_;
        std::cout << ansi_.green() << "[PASS]" << ansi_.reset() << " " << name;
        if (!note.empty()) std::cout << ansi_.gray() << " -> " << note << ansi_.reset();
        std::cout << '\n';
    }

    void fail(std::string_view name, const std::string& reason) {
        std::cout << ansi_.red() << "[FAIL]" << ansi_.reset() << " " << name << "\n  " << reason << '\n';
    }

    std::vector<const Program*> coreProgs_;
    Ansi ansi_;
    int total_ = 0;
    int passed_ = 0;
};

int runTestSuite(const std::vector<const Program*>& coreProgs, bool useColor) {
    TestSuite t(coreProgs, useColor);

    t.expectVmOutput("01. VM: recursive Fibonacci", R"kn(
*no-gc
class Math {
    fib (int) {
        -arg n: int;
        if n <= 1 {
            return n;
        }
        return (fib <- n - 1) + (fib <- n - 2);
    }

    main {
        Console.log <- fib <- 10;
    }
}
)kn", "Math::main", {"55"});

    t.expectVmOutput("02. VM: loops (.., ..<, step, for-reverse, loop^0.break, else, after)", R"kn(
*no-gc
class Loops {
    main {
        sum: int = 0;
        for i in 0..<10 step 2 {
            sum += i;
        }
        Console.log <- sum;

        rev: string = "";
        for-reverse k in 1..4 {
            rev += k;
        }
        Console.log <- rev;

        hits: int = 0;
        for a in 1..5 {
            for b in 1..5 {
                hits++;
                if a == 2 && b == 3 {
                    loop^0.break;
                }
            }
        }
        Console.log <- hits;

        for x in 10..5 {
            Console.log <- x;
        }
        else {
            Console.log <- "empty-range";
        }
        after {
            Console.log <- "after-loop";
        }
    }
}
)kn", "Loops::main", {"20", "4321", "8", "empty-range", "after-loop"});

    t.expectVmOutput("03. VM: 24B StringFrame (SSO + Static .rodata + Heap >23B) + auto concat + as", R"kn(
*no-gc
class Strings {
    main {
        a: int = 7;
        b: double = 2.5;
        shortStr: string = "val=" + (a as double + b);
        longStr: string = "This string is definitely longer than twenty-three bytes: " + (2 ** 10);
        Console.log <- shortStr;
        Console.log <- shortStr.len;
        Console.log <- longStr;
        Console.log <- longStr.len;
    }
}
)kn", "Strings::main", {
        "val=9.5",
        "7",
        "This string is definitely longer than twenty-three bytes: 1024",
        "62"
    });

    t.expectVmOutput("04. VM: if-after before return + named/default args + loop expressions", R"kn(
*no-gc
class Flow {
    calc (int) {
        -arg x: int;
        -arg mult: int = 10;
        if x > 0 {
            return x * mult;
        }
        after {
            Console.log <- "after-before-return";
        }
        return 0;
    }

    main {
        Console.log <- calc <- 3;
        Console.log <- calc <- 3, mult: 5;

        ran: bool = for i in 1..3 { }
        cnt: int = for i in 1..4 { }
        Console.log <- ran;
        Console.log <- cnt;
    }
}
)kn", "Flow::main", {"after-before-return", "30", "after-before-return", "15", "true", "4"});

    t.expectVmError("05. VM: require prologue traps at runtime", R"kn(
class Guard {
    check {
        -arg n: int;
        require n > 0;
        Console.log <- n;
    }
    main {
        check <- -5;
    }
}
)kn", "Guard::main", "RequireMaskThrownException");

    t.expectVmError("06. VM: negative exponent in integer power traps at runtime", R"kn(
class BadPow {
    powTest (int) {
        -arg a: int;
        -arg b: int;
        return a ** b;
    }
    main {
        Console.log <- powTest <- 2, -3;
    }
}
)kn", "BadPow::main", "Negative exponent");

    t.expectSema("07. Mark: NotNull -> *not-null, *repeatable, vararg fields, contextual vars", R"kn(
*applicate <- Application.FIELD, Application.VAR
*repeatable
public mark NotNull {
    field message: string = "required";
    field tags: string[] = [];
}

class Model {
    *not-null <- "id required", "db", "api"
    *not-null <- message: "second check"
    field id: int = 1;

    test {
        phase = 1;
        shared = 2;
        from = 3;
        *not-null
        total: int = phase + shared + from;
        Console.log <- total;
    }
}
)kn", false);

    t.expectSema("08. Mark: duplicate non-repeatable mark rejected", R"kn(
*applicate <- Application.FIELD
public mark Unique {
    field label: string = "u";
}
class Bad {
    *unique
    *unique
    field x: int = 1;
}
)kn", true);

    t.expectSema("09. Mark: nested mark field inside mark rejected", R"kn(
public mark Inner {}
public mark Outer {
    field sub: Inner;
}
)kn", true);

    t.expectSema("10. Mark: wrong target rejected by *applicate", R"kn(
*applicate <- Application.FIELD
public mark FieldOnly {}
*field-only
class WrongTarget {}
)kn", true);

    t.expectSema("11. Mark: unknown mark rejected in strict mode", R"kn(
*non-existent-mark
class Ghost {}
)kn", true);

    t.expectSema("12. Mark: native Kinet mark-processor mutates local var to lock", R"kn(
*applicate <- Application.VAR, Application.PARAM
public mark ReadOnly {}

public mark-processor ReadOnlyProcessor {
    compileExecute {
        -arg m: ReadOnly;
        -arg target: CompileTarget;
        if target as CompileVar v {
            v.setLock <- true;
        }
        else-if target as CompileParam p {
            p.setLock <- true;
        }
    }
}

class ProcDemo {
    test {
        *read-only
        x: int = 10;
        x = 20;
    }
}
)kn", true);

    t.expectParseError("13. Parse: ban () on method calls", R"kn(
class BadCall {
    foo { Console.log("nope"); }
}
)kn");

    t.expectParseError("14. Parse: do-while else branch rejected", R"kn(
class BadDo {
    test {
        j: int = 0;
        do { j++; } while j < 5 else { }
    }
}
)kn");

    t.expectSema("15. Sema: scoped -> *no-gc param allowed (via native Prelude NoGcProcessor)", R"kn(
class Box {}
class GoodMem {
    *no-gc
    inspect { -arg b: Box; }
    caller {
        scoped box: Box = new Box;
        inspect <- box;
    }
}
)kn", false);

    t.expectSema("16. Sema: scoped -> safe param rejected", R"kn(
class Box {}
class BadMem {
    store { -arg b: Box; }
    caller {
        scoped box: Box = new Box;
        store <- box;
    }
}
)kn", true);

    t.expectSema("17. Sema: exact type 'lock Base' rejects child class", R"kn(
class Base {}
class Child {
    parent this public Base;
}
class ExactTest {
    take { -arg b: lock Base; }
    caller { take <- new Child; }
}
)kn", true);

    t.expectSema("18. Sema: as intersection smart-cast + lock bool + early return", R"kn(
contract IList {
    embody size (int);
}
class MyBox {
    tag (string) { return "box"; }
}
class SmartCastDemo {
    test {
        -arg box: MyBox;
        if box as IList {
            Console.log <- box.tag;
            Console.log <- box.size;
        }
        lock isList: bool = box as IList;
        if isList {
            Console.log <- box.tag;
            Console.log <- box.size;
        }
        if !(box as IList) {
            return;
        }
        Console.log <- box.size;
    }
}
)kn", false);

    t.expectSema("19. Sema: strict numeric vars reject int + double", R"kn(
class StrictMath {
    test {
        a: int = 5;
        b: double = 2.0;
        c = a + b;
    }
}
)kn", true);

    t.expectSema("20. Sema: obvious infinite loop rejected", R"kn(
class InfLoop {
    test {
        for i: int = 0, i < 10 { }
    }
}
)kn", true);

    t.expectVmOutput("21. VM: class fields, default init, constructor, this & methods", R"kn(
*no-gc
class Player {
    field hp: int = 100;
    field name: string = "Hero";

    constructor {
        -arg n: string;
        name = n;
    }

    damage {
        -arg dmg: int;
        hp -= dmg;
    }

    summary (string) {
        return name + ":" + hp;
    }

    main {
        p: Player = new Player <- "Vlad";
        p.damage <- 25;
        Console.log <- p.summary;
    }
}
)kn", "Player::main", {"Vlad:75"});

    t.expectVmOutput("22. VM: inheritance fields & base methods", R"kn(
*no-gc
class Entity {
    field id: int = 7;
    getId (int) { return id; }
}
class Boss {
    parent this public Entity;
    field power: int = 50;

    main {
        b: Boss = new Boss;
        b.power += 10;
        Console.log <- b.getId;
        Console.log <- b.power;
    }
}
)kn", "Boss::main", {"7", "60"});

    t.expectVmOutput("23. VM: arrays ([...], index read/write, .len, for-in, for-reverse)", R"kn(
*no-gc
class ArrDemo {
    main {
        nums: int[] = [10, 20, 30, 40];
        nums[1] = 25;
        Console.log <- nums.len;

        sum: int = 0;
        for x in nums {
            sum += x;
        }
        Console.log <- sum;

        rev: string = "";
        for-reverse x in nums {
            rev += x + ",";
        }
        Console.log <- rev;
    }
}
)kn", "ArrDemo::main", {"4", "105", "40,30,25,10,"});

    t.expectVmOutput("24. VM: string[] array with heap strings (>23B) and zero leaks", R"kn(
*no-gc
class StrArrDemo {
    main {
        words: string[] = ["hi", "a very long heap-allocated string over 23 bytes"];
        words[0] = "another long string replacing the sso element";
        for w in words {
            Console.log <- w.len;
        }
    }
}
)kn", "StrArrDemo::main", {"45", "47"});

    t.expectVmError("25. VM: array IndexOutOfBoundsException", R"kn(
*no-gc
class BadIdx {
    main {
        arr: int[] = [1, 2, 3];
        Console.log <- arr[5];
    }
}
)kn", "BadIdx::main", "IndexOutOfBoundsException");

    t.expectVmOutput("26. VM: manual alloc + explicit delete + scoped return move (0 leaks)", R"kn(
*no-gc
class Box {
    field val: int = 0;
    constructor {
        -arg v: int;
        val = v;
    }
    make (Box) {
        b: Box = new Box <- 42;
        return b;
    }
    main {
        manual m: Box = new Box <- 99;
        Console.log <- m.val;
        delete m;

        moved: Box = make;
        Console.log <- moved.val;
    }
}
)kn", "Box::main", {"99", "42"});

    t.expectVmOutput("27. VM: Java-like enum with fields, ctor unifier, methods, ordinal & name", R"kn(
*no-gc
enum Color {
    RED <- 1;
    GREEN^"boost" <- 2;
    BLUE <- 3;

    field code: int = 0;
    constructor {
        -arg c: int;
        code = c;
    }
    constructor^"boost" {
        -arg c: int;
        code = c * 10;
    }
    label (string) {
        return name + "#" + ordinal + "=" + code;
    }
}
*no-gc
class EnumRunner {
    main {
        Console.log <- Color.RED.label;
        Console.log <- Color.GREEN.label;
        Console.log <- Color.BLUE.label;
    }
}
)kn", "EnumRunner::main", {"RED#0=1", "GREEN#1=20", "BLUE#2=3"});

    t.expectSema("28. Sema: cannot instantiate enum with new", R"kn(
enum Kind { A; B; }
class BadEnum {
    test { x = new Kind; }
}
)kn", true);

    t.expectSema("29. Mark: native Kinet mark-processor inspects target.name & reports error", R"kn(
*applicate <- Application.VAR
public mark NoTmp {}

public mark-processor NoTmpProcessor {
    compileExecute {
        -arg m: NoTmp;
        -arg target: CompileTarget;
        if target.name == "tmp" {
            target.reportError <- "Variable cannot be named 'tmp'";
        }
    }
}

class LintDemo {
    test {
        *no-tmp
        tmp: int = 1;
        Console.log <- tmp;
    }
}
)kn", true);

    t.expectSema("30. Mark: *async-thread on -arg via native Prelude AsyncThreadProcessor", R"kn(
class Worker {}
class AsyncDemo {
    async save {
        *async-thread
        -arg w: Worker;
        Console.log <- 1;
    }
}
)kn", false);

    t.expectSema("31. Mark: *check-require on RuntimeException class forces try/T~ on throw", R"kn(
*check-require
class CriticalBugException {
    parent this public RuntimeException;
}

class UnhandledThrow {
    boom {
        ex: CriticalBugException = new CriticalBugException;
        ex.throw;
    }
}
)kn", true);

    t.expectSema("32. Mark: *check-require on RuntimeException passes inside try or T~ return", R"kn(
*check-require
class CriticalBugException {
    parent this public RuntimeException;
}

class HandledThrow {
    inTry {
        err: Exception? = null;
        try err {
            ex: CriticalBugException = new CriticalBugException;
            ex.throw;
        }
        else {
            Console.log <- "caught";
        }
    }
    asExceptional (int~) {
        ex: CriticalBugException = new CriticalBugException;
        ex.throw;
        return 1;
    }
}
)kn", false);

    t.expectSema("33. Mark: *check-require on local exception var rejects unchecked var", R"kn(
class UncheckedVar {
    test {
        *check-require
        ex: RuntimeException? = null;
        Console.log <- 1;
    }
}
)kn", true);

    t.expectSema("34. Mark: *check-require on local exception var passes when checked in if", R"kn(
class CheckedVar {
    test {
        *check-require
        ex: RuntimeException? = null;
        if ex != null {
            Console.log <- "error";
        }
    }
}
)kn", false);

    t.expectSema("35. Sema: CheckedException throw outside try/T~ rejected by default", R"kn(
class MyIOException {
    parent this public CheckedException;
}
class BadIO {
    read {
        ex: MyIOException = new MyIOException;
        ex.throw;
    }
}
)kn", true);

    t.expectSemaMulti("36. Imports: explicit FQN, file#Structure, and pkg.*", {
        R"kn(
namespace app.models;
public class User { field id: int = 1; }
public class Role { field rank: int = 2; }
)kn",
        R"kn(
namespace app.util;
public class Helper { class-manage ping (int) { return 7; } }
)kn",
        R"kn(
namespace app.main;
import app.models.User;
import app.models.Models#Role;
import app.util.*;

class Runner {
    test {
        u: User = new User;
        r: Role = new Role;
        Console.log <- u.id + r.rank + Helper.ping;
    }
}
)kn"
    }, false);

    t.expectSemaMulti("37. Imports: ambiguous wildcard a.b.* vs a.c.* rejected", {
        R"kn(
namespace app.a;
public class Item {}
)kn",
        R"kn(
namespace app.b;
public class Item {}
)kn",
        R"kn(
namespace app.main;
import app.a.*;
import app.b.*;

class Bad {
    test { x: Item = new Item; Console.log <- 1; }
}
)kn"
    }, true);

    t.expectVmOutputMulti("38. VM Multi-file: explicit # overrides wildcard & runs across modules", {
        R"kn(
namespace app.a;
*no-gc
public class Item { field v: int = 10; }
)kn",
        R"kn(
namespace app.b;
*no-gc
public class Item { field v: int = 99; }
*no-gc
public class Extra { field e: int = 32; }
)kn",
        R"kn(
namespace app.main;
import *;
import app.a.Items#Item;

*no-gc
class App {
    main {
        x: Item = new Item;
        y: Extra = new Extra;
        Console.log <- x.v + y.e;
    }
}
)kn"
    }, "App::main", {"42"});


    t.expectSema("39. Mark: *repeatable batch processor (Tag[]) + CompileClass metadata", R"kn(
namespace demo.meta;

*applicate <- Application.CLASS
*repeatable
public mark Tag {
    field label: string = "";
}

public mark-processor TagBatchProcessor {
    compileExecute {
        -arg marks: Tag[];
        -arg target: CompileTarget;
        if target as CompileClass cls {
            if target.markCount == 3 && cls.fieldCount == 2 && (cls.hasField <- "secret") {
                cls.setLock <- true;
                target.reportError <- "batch-ok:" + cls.fqn + ":" + target.markCount;
            }
        }
    }
}

*tag <- "a"
*tag <- "b"
*tag <- "c"
class TaggedEntity {
    field id: int = 1;
    field secret: string = "x";
}
)kn", true);

    t.expectSema("40. Mark: *repeatable per-occurrence processor + CompileField (markIndex/markCount/setLock)", R"kn(
*applicate <- Application.FIELD
*repeatable
public mark Audit {
    field tag: string = "";
}

public mark-processor AuditProcessor {
    compileExecute {
        -arg m: Audit;
        -arg target: CompileField;
        if target.markCount == 2 && target.markIndex == 1 && target.typeName == "int" && target.hasInitializer {
            target.setLock <- true;
        }
    }
}

class Audited {
    *audit <- "first"
    *audit <- "second"
    field counter: int = 10;

    mutate {
        counter = 20;
    }
}
)kn", true);

    t.expectSema("41. Sema: abstract CompileTarget cannot be instantiated with new", R"kn(
class BadTargetNew {
    test {
        t = new CompileTarget;
    }
}
)kn", true);

    t.expectSema("42. Mark: CompileMethod rich metadata via `if target as CompileMethod m`", R"kn(
*applicate <- Application.METHOD
public mark RequireParams {}

public mark-processor RequireParamsProcessor {
    compileExecute {
        -arg m: RequireParams;
        -arg target: CompileTarget;
        if target as CompileMethod method {
            if method.paramCount == 0 && method.returnTypeName == "int" && method.ownerClass.name == "Service" {
                target.reportError <- "Method " + method.ownerClass.name + "::" + method.name + " needs params";
            }
        }
    }
}

class Service {
    *require-params
    compute (int) {
        return 42;
    }
}
)kn", true);

    t.expectSema("43. Mark: CompileParam rich metadata + setLock via `as`", R"kn(
*applicate <- Application.PARAM
public mark ImmutableDefault {}

public mark-processor ImmutableDefaultProcessor {
    compileExecute {
        -arg m: ImmutableDefault;
        -arg target: CompileTarget;
        if target as CompileParam p {
            if p.hasDefault && p.typeName == "int" && p.ownerMethod == "run" {
                p.setLock <- true;
            }
        }
    }
}

class ParamTest {
    run {
        *immutable-default
        -arg limit: int = 5;
        limit = 10;
    }
}
)kn", true);

    t.expectSema("44. Mark: *order controls deterministic processor execution order", R"kn(
*applicate <- Application.CLASS
*order <- 1
public mark FirstMark {}

*applicate <- Application.CLASS
*order <- 2
public mark SecondMark {}

public mark-processor FirstProcessor {
    compileExecute {
        -arg m: FirstMark;
        -arg target: CompileClass;
        target.setLock <- true;
    }
}

public mark-processor SecondProcessor {
    compileExecute {
        -arg m: SecondMark;
        -arg target: CompileClass;
        if target.isLock {
            target.reportError <- "SecondProcessor observed lock set by FirstProcessor";
        }
    }
}

*second-mark
*first-mark
class OrderedDemo {}
)kn", true);

    t.expectSema("45. Mark: `if target as CompileClass` without alias (intersection smart-cast)", R"kn(
*applicate <- Application.CLASS
public mark AutoNoGc {}

public mark-processor AutoNoGcProcessor {
    compileExecute {
        -arg m: AutoNoGc;
        -arg target: CompileTarget;
        if target as CompileClass {
            target.setNoGc <- true;
        }
    }
}

class Box {}

*auto-no-gc
class FastRunner {
    inspect { -arg b: Box; }
    caller {
        scoped b: Box = new Box;
        inspect <- b;
    }
}
)kn", false);


    t.expectVmOutput("46. VM 5A: scoped class + scoped field composition destructors in reverse order (0 leaks)", R"kn(
*no-gc
scoped class Handle {
    field tag: string = "";
    constructor {
        -arg t: string;
        tag = t;
        Console.log <- "open:" + tag;
    }
    destructor {
        Console.log <- "close:" + tag;
    }
}

*no-gc
scoped class Pipeline {
    scoped field first: Handle = new Handle <- "A";
    scoped field second: Handle = new Handle <- "B";
    destructor {
        Console.log <- "destroy:Pipeline";
    }
}

*no-gc
class ScopedDemo {
    main {
        p: Pipeline = new Pipeline;
        Console.log <- "running";
    }
}
)kn", "ScopedDemo::main", {"open:A", "open:B", "running", "destroy:Pipeline", "close:B", "close:A"});

    t.expectSema("47. Sema 5A: scoped class cannot be assigned to safe variable or safe field", R"kn(
scoped class Socket {}
class BadSafe {
    safe field s: Socket = new Socket;
    test {
        safe x: Socket = new Socket;
        Console.log <- 1;
    }
}
)kn", true);

    t.expectVmOutput("48. VM 5A: when statement & expression (=>, that, ranges, multi-pattern, guard, other)", R"kn(
*no-gc
class WhenDemo {
    classify (string) {
        -arg n: int;
        res: string = when n {
            0 => "zero";
            1, 2, 3 => "small";
            4..10 if n % 2 == 0 {
                that "even-mid";
            };
            4..10 => "odd-mid";
            other => "big";
        }
        return res;
    }

    main {
        Console.log <- classify <- 0;
        Console.log <- classify <- 2;
        Console.log <- classify <- 6;
        Console.log <- classify <- 7;
        Console.log <- classify <- 99;
    }
}
)kn", "WhenDemo::main", {"zero", "small", "even-mid", "odd-mid", "big"});

    t.expectVmOutput("49. VM 5A: when on sealed hierarchy with runtime IsInstance (`as Sub alias`)", R"kn(
*no-gc
sealed class Shape {}

*no-gc
class Circle {
    parent this public Shape;
    field r: int = 5;
}

*no-gc
class Rect {
    parent this public Shape;
    field w: int = 3;
    field h: int = 4;
}

*no-gc
class SealedWhenDemo {
    area (int) {
        -arg s: Shape;
        return when s {
            as Circle c => c.r * c.r;
            as Rect rc => rc.w * rc.h;
        };
    }

    main {
        c: Shape = new Circle;
        r: Shape = new Rect;
        Console.log <- area <- c;
        Console.log <- area <- r;
    }
}
)kn", "SealedWhenDemo::main", {"25", "12"});

    t.expectSema("50. Sema 5A: non-exhaustive when on sealed hierarchy rejected", R"kn(
sealed class Event {}
class Click { parent this public Event; }
class Key { parent this public Event; }

class BadSealed {
    handle {
        -arg e: Event;
        when e {
            as Click c { Console.log <- 1; };
        };
    }
}
)kn", true);

    t.expectSema("51. Sema 5A: non-exhaustive when on enum rejected", R"kn(
enum Dir { NORTH; SOUTH; EAST; }
class BadEnumWhen {
    handle {
        -arg d: Dir;
        when d {
            Dir.NORTH { Console.log <- 1; };
            Dir.SOUTH { Console.log <- 2; };
        };
    }
}
)kn", true);

    t.expectSema("52. Sema 5A: unreachable when branch after other or duplicate literal rejected", R"kn(
class UnreachableWhen {
    test {
        -arg x: int;
        when x {
            1 => Console.log <- "a";
            1 => Console.log <- "dup";
            other => Console.log <- "rest";
            2 => Console.log <- "after-other";
        };
    }
}
)kn", true);

    t.expectVmOutput("53. VM 5A: defer always & defer return execute in LIFO order", R"kn(
*no-gc
class DeferDemo {
    work (int) {
        -arg early: bool;
        defer always Console.log <- "always-1";
        defer return {
            Console.log <- "return-2";
        }
        defer always {
            Console.log <- "always-3";
        }
        if early {
            Console.log <- "early-exit";
            return 1;
        }
        Console.log <- "normal-end";
        return 2;
    }

    main {
        Console.log <- work <- true;
        Console.log <- work <- false;
    }
}
)kn", "DeferDemo::main", {
        "early-exit", "always-3", "return-2", "always-1", "1",
        "normal-end", "always-3", "return-2", "always-1", "2"
    });

    t.expectSema("54. Sema 5A: defer cannot reference variable declared after it", R"kn(
class BadDefer {
    test {
        defer always {
            Console.log <- laterVar;
        }
        laterVar: int = 10;
        Console.log <- laterVar;
    }
}
)kn", true);

    t.expectVmOutput("55. VM 5A: Frame Algebra (frame UserDTO = UserEntity - password - email + RoleInfo)", R"kn(
*no-gc
frame UserEntity {
    field id: int = 7;
    field username: string = "ProGiple";
    field email: string = "secret@mail";
    field password: string = "12345";
}

*no-gc
frame RoleInfo {
    field role: string = "admin";
    field id: int = 7;
}

*no-gc
frame UserDTO = UserEntity - password - email + RoleInfo {
    field active: bool = true;
}

*no-gc
class FrameAlgebraDemo {
    main {
        dto: UserDTO = new UserDTO;
        Console.log <- dto.id;
        Console.log <- dto.username;
        Console.log <- dto.role;
        Console.log <- dto.active;
    }
}
)kn", "FrameAlgebraDemo::main", {"7", "ProGiple", "admin", "true"});

    t.expectSema("56. Sema 5A: Frame Algebra field type conflict rejected", R"kn(
frame A { field id: int = 1; }
frame B { field id: string = "1"; }
frame BadSum = A + B {}
)kn", true);

    t.expectVmOutput("57. VM 5A: String interpolation ($[var] & $[expr]) with zero leaks", R"kn(
*no-gc
class InterpDemo {
    main {
        name: string = "Kinet";
        ver: int = 5;
        msg: string = "Lang=$[name], stage=$[ver]A, calc=$[ver * 10 + 2]!";
        Console.log <- msg;
    }
}
)kn", "InterpDemo::main", {"Lang=Kinet, stage=5A, calc=52!"});

    t.expectSema("58. Sema 5A: Levenshtein 'did you mean' suggestion on undefined identifier", R"kn(
class TypoDemo {
    test {
        counter: int = 10;
        Console.log <- countre;
    }
}
)kn", true);


    t.expectVmOutput("59. VM 5A: manual field explicit delete in destructor & via member (0 leaks)", R"kn(
*no-gc
class Buffer {
    field id: int = 0;
    constructor {
        -arg i: int;
        id = i;
        Console.log <- "alloc:" + id;
    }
    destructor {
        Console.log <- "free:" + id;
    }
}

*no-gc
scoped class Pool {
    manual field primary: Buffer = new Buffer <- 1;
    manual field secondary: Buffer? = null;

    initSecondary {
        secondary = new Buffer <- 2;
    }

    destructor {
        delete primary;
    }
}

*no-gc
class ManualFieldDemo {
    main {
        p: Pool = new Pool;
        p.initSecondary;
        delete p.secondary;
        Console.log <- "after-secondary";
    }
}
)kn", "ManualFieldDemo::main", {"alloc:1", "alloc:2", "free:2", "after-secondary", "free:1"});

    t.expectSema("60. Sema 5A: cannot delete safe field (bare or via member)", R"kn(
class Item {}
class Holder {
    safe field item: Item = new Item;
    badBare {
        delete item;
    }
    badMember {
        h: Holder = new Holder;
        delete h.item;
    }
}
)kn", true);

    t.expectVmOutput("61. VM 5A: manual class defaults to manual alloc & requires explicit delete (0 leaks)", R"kn(
*no-gc
manual class RawHandle {
    field fd: int = 7;
    destructor {
        Console.log <- "closed-fd:" + fd;
    }
}

*no-gc
class ManualClassDemo {
    main {
        h: RawHandle = new RawHandle;
        Console.log <- h.fd;
        delete h;
    }
}
)kn", "ManualClassDemo::main", {"7", "closed-fd:7"});

    t.expectSema("62. Sema 5A: manual class cannot be placed in safe variable or safe field", R"kn(
manual class RawHandle {}
class BadManualSafe {
    safe field h: RawHandle = new RawHandle;
    test {
        safe x: RawHandle = new RawHandle;
        Console.log <- 1;
    }
}
)kn", true);


    // ==================== Stage 5B & Technical Debt Fixes ====================

    t.expectSema("63. Debt: mark-processor reads materialized mark fields (m.prefix & m.minLen)", R"kn(
*applicate <- Application.VAR
public mark NamedRule {
    field prefix: string = "";
    field minLen: int = 3;
}

public mark-processor NamedRuleProcessor {
    compileExecute {
        -arg m: NamedRule;
        -arg target: CompileVar;
        if target.name.len < m.minLen {
            target.reportError <- "Name '" + target.name + "' shorter than " + m.minLen + " (" + m.prefix + ")";
        }
    }
}

class MarkFieldDemo {
    test {
        *named-rule <- "usr_", minLen: 5
        ab: int = 1;
        Console.log <- ab;
    }
}
)kn", true);

    t.expectSema("64. Debt: *repeatable batch processor reads marks[i].label & marks.len", R"kn(
*applicate <- Application.CLASS
*repeatable
public mark Route {
    field path: string = "/";
}

public mark-processor RouteProcessor {
    compileExecute {
        -arg marks: Route[];
        -arg target: CompileClass;
        if marks.len == 2 && marks[0].path == "/a" && marks[1].path == "/b" {
            target.reportError <- "routes-verified:" + marks[0].path + "+" + marks[1].path;
        }
    }
}

*route <- "/a"
*route <- "/b"
class ApiController {}
)kn", true);

    t.expectVmOutput("65. Debt: `copy expr` deep-clones object across memory colors (0 leaks)", R"kn(
class Item {
    field tag: string = "orig";
    field n: int = 10;
    constructor {
        -arg t: string;
        -arg v: int;
        tag = t;
        n = v;
    }
}

class CopyDemo {
    storeSafe {
        -arg it: Item;
        Console.log <- it.tag + ":" + it.n;
    }
    main {
        scoped a: Item = new Item <- "this is a long heap string over 23 bytes", 42;
        scoped b: Item = copy a;
        b.n = 99;
        Console.log <- a.n;
        Console.log <- b.n;
        storeSafe <- copy a;
    }
}
)kn", "CopyDemo::main", {"42", "99", "this is a long heap string over 23 bytes:42"});

    t.expectVmOutput("66. Debt: null-coalescing ??, ?= and null-safe obj?member", R"kn(
*no-gc
class Node {
    field val: int = 77;
    getVal (int) { return val; }
}

*no-gc
class NullOpsDemo {
    main {
        n: Node? = null;
        x: int = n?val ?? 5;
        Console.log <- x;

        n ?= new Node;
        y: int = n?getVal ?? 0;
        Console.log <- y;
    }
}
)kn", "NullOpsDemo::main", {"5", "77"});

    t.expectVmOutput("67. Debt: overwriting scoped field destroys old object before storing new (0 leaks)", R"kn(
*no-gc
scoped class Res {
    field id: int = 0;
    constructor {
        -arg i: int;
        id = i;
        Console.log <- "new:" + id;
    }
    destructor {
        Console.log <- "del:" + id;
    }
}

*no-gc
scoped class Holder {
    scoped field r: Res = new Res <- 1;
    replace {
        r = new Res <- 2;
    }
}

*no-gc
class ScopedOverwriteDemo {
    main {
        h: Holder = new Holder;
        h.replace;
        Console.log <- "done";
    }
}
)kn", "ScopedOverwriteDemo::main", {"new:1", "new:2", "del:1", "done", "del:2"});

    t.expectVmOutput("68. Debt: tuple unpacking (full & partial sub-tuple) + tuple[idx]", R"kn(
*no-gc
class TupleDemo {
    triple (int, int, int) {
        return 10, 20, 30;
    }
    main {
        *full-split
        a, b, c = triple;
        Console.log <- a + b + c;

        head, tail = triple;
        Console.log <- head;
        Console.log <- tail[0];
        Console.log <- tail[1];
    }
}
)kn", "TupleDemo::main", {"60", "10", "20", "30"});

    t.expectSema("69. Debt: *full-split rejects partial tuple unpacking", R"kn(
class BadSplit {
    triple (int, int, int) { return 1, 2, 3; }
    test {
        *full-split
        a, b = triple;
        Console.log <- a;
    }
}
)kn", true);

    t.expectVmOutput("70. VM 5B: Family Tree extending (2 independent bases + secondary base offset specialization)", R"kn(
*no-gc
class Mover {
    field speed: int = 10;
    boost (int) {
        speed += 5;
        return speed;
    }
}

*no-gc
class Fighter {
    field dmg: int = 20;
    strike (int) {
        return dmg * 2;
    }
}

*no-gc
class Hero {
    extend this public Mover, Fighter;
    field hp: int = 100;

    main {
        h: Hero = new Hero;
        Console.log <- h.boost;
        Console.log <- h.strike;

        link f: Fighter = h;
        Console.log <- f.strike;
        Console.log <- h.hp;
    }
}
)kn", "Hero::main", {"15", "40", "40", "100"});

    t.expectSema("71. Sema 5B: Family Tree bans diamond class inheritance (B and C both inherit A)", R"kn(
class A { field x: int = 1; }
class B { parent this public A; }
class C { parent this public A; }
class D {
    extend this public B, C;
}
)kn", true);

    t.expectSema("72. Sema 5B: Family Tree allows diamond via shared contract", R"kn(
contract Identifiable {
    embody id (int);
}
class Left {
    contract this public Identifiable;
    override id (int) { return 1; }
}
class Right {
    contract this public Identifiable;
    override id (int) { return 2; }
}
class Both {
    extend this public Left, Right;
    override id (int) { return 3; }
}
)kn", false);

    t.expectSema("73. Sema 5B: Ambiguous inherited method without explicit override rejected", R"kn(
class I1 { onUse {} }
class I2 { onUse {} }
class BadMerge {
    extend this public I1, I2;
}
)kn", true);

    t.expectVmOutput("74. VM 5B: override Base.method + qualified call val.Base.method", R"kn(
*no-gc
class I1 {
    onUse (string) { return "I1-base"; }
}

*no-gc
class I2 {
    onUse (string) { return "I2-base"; }
}

*no-gc
class Merged {
    extend this public I1, I2;

    override I1.onUse (string) { return "I1-over"; }
    override I2.onUse (string) { return "I2-over"; }
    override onUse (string) { return "Merged-main"; }

    main {
        m: Merged = new Merged;
        Console.log <- m.onUse;
        Console.log <- m.I1.onUse;
        Console.log <- m.I2.onUse;
    }
}
)kn", "Merged::main", {"Merged-main", "I1-over", "I2-over"});

    t.expectVmOutput("75. VM 5B: construct Base <- args in Family Tree constructor", R"kn(
*no-gc
class BaseA {
    field a: int = 0;
    constructor {
        -arg x: int;
        a = x;
    }
}

*no-gc
class BaseB {
    field b: int = 0;
    constructor {
        -arg y: int;
        b = y * 10;
    }
}

*no-gc
class ChildAB {
    extend this public BaseA, BaseB;

    constructor {
        -arg x: int;
        -arg y: int;
        construct BaseA <- x;
        construct BaseB <- y;
    }

    main {
        c: ChildAB = new ChildAB <- 3, 4;
        Console.log <- c.a;
        Console.log <- c.b;
    }
}
)kn", "ChildAB::main", {"3", "40"});

    t.expectVmOutput("76. VM 5B: chain field aliases secondary base slot with zero extra storage", R"kn(
*no-gc
class First {
    field code: int = 11;
}

*no-gc
class Second {
    field code: int = 22;
}

*no-gc
class Combined {
    extend this public First, Second;
    chain field primaryCode = Second.code;

    main {
        c: Combined = new Combined;
        Console.log <- c.primaryCode;
        c.primaryCode = 99;
        Console.log <- c.Second.code;
        Console.log <- c.First.code;
    }
}
)kn", "Combined::main", {"22", "99", "11"});

    t.expectVmOutput("77. VM 5B: virtual dispatch through base class & contract (CallVirtual)", R"kn(
*no-gc
contract Greeter {
    embody greet (string);
}

*no-gc
class RuGreeter {
    contract this public Greeter;
    override greet (string) { return "Privet"; }
}

*no-gc
class EnGreeter {
    contract this public Greeter;
    override greet (string) { return "Hello"; }
}

*no-gc
class PolyDemo {
    say {
        -arg g: Greeter;
        Console.log <- g.greet;
    }
    main {
        r: RuGreeter = new RuGreeter;
        e: EnGreeter = new EnGreeter;
        say <- r;
        say <- e;
    }
}
)kn", "PolyDemo::main", {"Privet", "Hello"});

    t.expectVmOutput("78. VM 5B: lambda-contract (single & multi-method lambdas)", R"kn(
*no-gc
lambda-contract IntMapper {
    embody apply (int) {
        -arg x: int;
    }
}

*no-gc
lock lambda-contract DualAction {
    embody check (bool) {
        -arg x: int;
    }
    embody run (int) {
        -arg x: int;
    }
}

*no-gc
class LambdaDemo {
    mapVal (int) {
        -arg v: int;
        -arg fn: IntMapper;
        return fn.apply <- v;
    }

    runDual (int) {
        -arg v: int;
        -arg d: DualAction;
        if d.check <- v {
            return d.run <- v;
        }
        return -1;
    }

    main {
        Console.log <- mapVal <- 7, ([x] => x * 3);
        Console.log <- runDual <- 10, (
            check: [x] => x > 5,
            run: [x] => {
                return x + 100;
            }
        );
    }
}
)kn", "LambdaDemo::main", {"21", "110"});

    t.expectSema("79. Sema 5B: lock lambda-contract cannot be implemented by a class", R"kn(
lock lambda-contract OnlyLambda {
    embody fire;
}
class BadImpl {
    contract this public OnlyLambda;
    fire {}
}
)kn", true);

    t.expectVmOutput("80. VM 5B: template (Go-style duck typing) dispatches across unrelated classes", R"kn(
*no-gc
template Printable {
    embody label (string);
}

*no-gc
class Cat {
    label (string) { return "Meow"; }
}

*no-gc
class Robot {
    label (string) { return "Beep"; }
}

*no-gc
class TemplateDemo {
    show {
        -arg p: Printable;
        Console.log <- p.label;
    }
    main {
        c: Cat = new Cat;
        r: Robot = new Robot;
        show <- c;
        show <- r;
    }
}
)kn", "TemplateDemo::main", {"Meow", "Beep"});


    // ==================== Stage 5C.1: Tri-Color Incremental GC + Chunked Arena ====================

    t.expectVmCheck("81. VM 5C.1: Tri-color Mark-and-Sweep GC collects unreachable cycles & preserves live roots", R"kn(
class Node {
    field id: int = 0;
    field next: Node? = null;
    constructor {
        -arg i: int;
        id = i;
    }
}

class GcCycleDemo {
    makeGarbage {
        a: Node = new Node <- 1;
        b: Node = new Node <- 2;
        a.next = b;
        b.next = a;
    }

    main {
        root: Node = new Node <- 100;
        child: Node = new Node <- 200;
        root.next = child;

        for i in 1..40 {
            makeGarbage;
        }
        Kinet.gc;

        Console.log <- root.id;
        Console.log <- root.next?id ?? -1;
    }
}
)kn", "GcCycleDemo::main", {"100", "200"}, [](const VmResult& r, std::string& note) {
        note = "collected=" + std::to_string(r.gcObjectsCollected) +
               ", liveGc=" + std::to_string(r.liveGcAfterRun) +
               ", cycles=" + std::to_string(r.gcCycles);
        return r.gcObjectsCollected >= 80 && r.liveGcAfterRun == 2 && r.gcCycles >= 1;
    });

    t.expectVmCheck("82. VM 5C.1: Incremental GC auto-triggers on high allocation volume & traces ref arrays", R"kn(
class Box {
    field v: int = 0;
    constructor {
        -arg x: int;
        v = x;
    }
}

class GcAutoDemo {
    main {
        kept: Box[] = [(new Box <- 11), (new Box <- 22), (new Box <- 33)];
        for i in 1..300 {
            tmp: Box = new Box <- i;
            if tmp.v < 0 { Console.log <- tmp.v; }
        }
        Kinet.gc;
        Console.log <- kept[0].v + kept[1].v + kept[2].v;
    }
}
)kn", "GcAutoDemo::main", {"66"}, [](const VmResult& r, std::string& note) {
        note = "cycles=" + std::to_string(r.gcCycles) + ", collected=" + std::to_string(r.gcObjectsCollected);
        return r.gcCycles >= 1 && r.gcObjectsCollected >= 250 && r.liveGcAfterRun == 4;
    });

    t.expectVmCheck("83. VM 5C.1: Chunked arena with dynamic size & chunk overflow (zero pointer invalidation)", R"kn(
*no-gc
class Item {
    field x: int = 0;
    field tag: string = "";
    constructor {
        -arg v: int;
        -arg t: string;
        x = v;
        tag = t;
    }
}

*no-gc
class ArenaDemo {
    main {
        dynSize: int = 64;
        arena dynSize {
            a: Item = new Item <- 10, "first-heap-string-over-twenty-three-bytes";
            b: Item = new Item <- 20, "second-heap-string-over-twenty-three-bytes";
            c: Item = new Item <- 30, "third-heap-string-over-twenty-three-bytes";
            Console.log <- a.x + b.x + c.x;
            Console.log <- a.tag.len;
        }
    }
}
)kn", "ArenaDemo::main", {"60", "41"}, [](const VmResult& r, std::string& note) {
        note = "arenaAllocs=" + std::to_string(r.totalArenaAllocs) +
               ", chunks=" + std::to_string(r.arenaChunksAllocated);
        return r.totalArenaAllocs == 3 && r.arenaChunksAllocated >= 2 && r.liveOwnedAfterRun == 0;
    });

    t.expectVmOutput("84. VM 5C.1: Arena escape via copy (to outer safe) & move (to outer scoped, 0 leaks)", R"kn(
class Packet {
    field code: int = 0;
    field payload: string = "";
    constructor {
        -arg c: int;
        -arg p: string;
        code = c;
        payload = p;
    }
}

class ArenaEscapeDemo {
    main {
        safeOut: Packet? = null;
        scoped scopedOut: Packet? = null;
        arena 128 {
            p1: Packet = new Packet <- 7, "copied-out-of-arena-long-string-value";
            p2: Packet = new Packet <- 9, "moved-out-of-arena-long-string-value";
            safeOut = copy p1;
            scopedOut = p2;
        }
        Console.log <- safeOut?code ?? 0;
        Console.log <- scopedOut?code ?? 0;
        Console.log <- scopedOut?payload ?? "";
    }
}
)kn", "ArenaEscapeDemo::main", {"7", "9", "moved-out-of-arena-long-string-value"});

    t.expectSema("85. Sema 5C.1: Arena escape into outer safe variable without copy rejected", R"kn(
class Item {}
class BadArenaSafe {
    test {
        outer: Item? = null;
        arena 128 {
            inner: Item = new Item;
            outer = inner;
        }
        Console.log <- 1;
    }
}
)kn", true);

    t.expectSema("86. Sema 5C.1: Use-after-move of arena variable moved to outer scoped rejected", R"kn(
class Item { field x: int = 1; }
class BadArenaMove {
    test {
        scoped outer: Item? = null;
        arena 128 {
            inner: Item = new Item;
            outer = inner;
            Console.log <- inner.x;
        }
    }
}
)kn", true);


    // ==================== Stage 5C.2: Real Exceptions, Stack Unwinding, defer exception, T~ ====================

    t.expectVmOutput("87. VM 5C.2: throw / try with multi-frame stack unwinding, typed catch (as), and after", R"kn(
*no-gc
class AppError {
    parent this public RuntimeException;
    constructor {
        -arg m: string;
        construct RuntimeException <- m;
    }
}

*no-gc
class UnwindDemo {
    deepFail {
        ex: AppError = new AppError <- "boom-deep";
        ex.throw;
    }

    middle {
        deepFail;
        Console.log <- "unreachable";
    }

    main {
        err: Exception? = null;
        try err {
            middle;
        }
        else-if err as NullPointerException {
            Console.log <- "wrong-npe";
        }
        else-if err as AppError ae {
            Console.log <- "caught:" + ae.message;
        }
        else {
            Console.log <- "fallback";
        }
        after {
            Console.log <- "try-after";
        }
    }
}
)kn", "UnwindDemo::main", {"caught:boom-deep", "try-after"});

    t.expectVmOutput("88. VM 5C.2: defer exception & defer always run in LIFO on unwind (unreached defer skipped, 0 leaks)", R"kn(
*no-gc
class DeferExDemo {
    risky {
        -arg shouldFail: bool;
        defer always Console.log <- "always-1";
        defer exception Console.log <- "ex-2";
        defer return Console.log <- "ret-only";

        if shouldFail {
            ex: IllegalStateException = new IllegalStateException <- "bad-state";
            ex.throw;
        }

        defer exception Console.log <- "unreached-ex-3";
        Console.log <- "ok-body";
    }

    main {
        err: Exception? = null;
        try err {
            risky <- true;
        }
        else {
            Console.log <- "caught:" + (err?message ?? "");
        }
        risky <- false;
    }
}
)kn", "DeferExDemo::main", {
        "ex-2", "always-1", "caught:bad-state",
        "ok-body", "ret-only", "always-1"
    });

    t.expectVmOutput("89. VM 5C.2: Zero-allocation Exceptional<T> (T~) return, .hasException, .exception, .suppress, reassign", R"kn(
*no-gc
class ExceptionalDemo {
    parse (string~) {
        -arg fail: bool;
        if fail {
            ex: IllegalStateException = new IllegalStateException <- "parse-failed";
            ex.throw;
        }
        return "valid-payload";
    }

    main {
        okRes: string~ = parse <- false;
        Console.log <- okRes.hasException;
        Console.log <- okRes.len;

        badRes: string~ = parse <- true;
        if badRes.exception {
            ex: Exception? = badRes.exception;
            Console.log <- ex?message ?? "none";
            badRes = "recovered";
        }
        Console.log <- badRes.hasException;
        Console.log <- badRes.len;
    }
}
)kn", "ExceptionalDemo::main", {"false", "13", "parse-failed", "false", "9"});

    t.expectVmOutput("90. VM 5C.2: Call-site exceptional wrapping `defMethod~` catches thrown exception into T~", R"kn(
*no-gc
class WrapCallDemo {
    divCheck (int) {
        -arg d: int;
        if d == 0 {
            ex: IllegalStateException = new IllegalStateException <- "div-zero";
            ex.throw;
        }
        return 100 / d;
    }

    main {
        a: int~ = divCheck~ <- 4;
        b: int~ = divCheck~ <- 0;
        Console.log <- a.hasException;
        v: int = a;
        Console.log <- v;
        Console.log <- b.hasException;
        b.suppress;
        Console.log <- b.hasException;
    }
}
)kn", "WrapCallDemo::main", {"false", "25", "true", "false"});

    t.expectVmOutput("91. VM 5C.2: Unwrapping Exceptional<T> holding an exception traps and is caught by enclosing try", R"kn(
*no-gc
class TrapExDemo {
    failVal (int~) {
        ex: NullPointerException = new NullPointerException <- "missing-val";
        ex.throw;
        return 0;
    }

    main {
        err: Exception? = null;
        try err {
            res: int~ = failVal;
            raw: int = res;
            Console.log <- raw;
        }
        else-if err as NullPointerException npe {
            Console.log <- "trapped:" + npe.message;
        }
    }
}
)kn", "TrapExDemo::main", {"trapped:missing-val"});

    t.expectVmError("92. VM 5C.2: Unhandled exception produces runtime error with stack trace", R"kn(
*no-gc
class UncaughtDemo {
    boom {
        ex: IllegalStateException = new IllegalStateException <- "fatal";
        ex.throw;
    }
    main {
        boom;
    }
}
)kn", "UncaughtDemo::main", "Unhandled exception: IllegalStateException");


    // ==================== Stage 5C.3: Slab/Arena Perf, *packed, Unions, provide/provided ====================

    t.expectVmCheck("93. VM 5C.3: Slab allocator (0 GC overhead in *no-gc) & Arena chunk freelist reuse", R"kn(
*no-gc
class SmallObj {
    field a: int = 1;
    field b: int = 2;
}

*no-gc
class PerfDemo {
    main {
        total: int = 0;
        for i in 1..200 {
            o: SmallObj = new SmallObj;
            total += o.a + o.b;
        }
        for i in 1..10 {
            arena 128 {
                t: SmallObj = new SmallObj;
                total += t.a;
            }
        }
        Console.log <- total;
    }
}
)kn", "PerfDemo::main", {"610"}, [](const VmResult& r, std::string& note) {
        note = "slabAllocs=" + std::to_string(r.slabAllocs) +
               ", gcAllocs=" + std::to_string(r.totalGcAllocs) +
               ", arenaChunks=" + std::to_string(r.arenaChunksAllocated) +
               ", arenaReuses=" + std::to_string(r.arenaChunkReuses);
        return r.slabAllocs == 200 && r.totalGcAllocs == 0 &&
               r.arenaChunksAllocated == 1 && r.arenaChunkReuses == 9 && r.liveOwnedAfterRun == 0;
    });

    t.expectVmOutput("94. VM 5C.3: *packed frame with bit[N], sbit[N], bit[8 << 1], sign extension & sizeOf()", R"kn(
*no-gc
*packed
frame PacketHeader {
    field isEncrypted: bit[1] = true;
    field isCompressed: bit[1] = false;
    field protocolVer: sbit[4] = -5;
    field channelId: bit[8] = 200;
    field counter: bit[8 << 1] = 1024;
}

*no-gc
class PackedDemo {
    main {
        h: PacketHeader = new PacketHeader;
        Console.log <- sizeOf(PacketHeader);
        Console.log <- h.isEncrypted;
        Console.log <- h.isCompressed;
        Console.log <- h.protocolVer;
        Console.log <- h.channelId;
        Console.log <- h.counter;

        h.isCompressed = true;
        h.protocolVer = 7;
        h.counter = 65535;
        Console.log <- h.isCompressed;
        Console.log <- h.protocolVer;
        Console.log <- h.counter;
    }
}
)kn", "PackedDemo::main", {"4", "1", "0", "-5", "200", "1024", "1", "7", "65535"});

    t.expectSema("95. Sema 5C.3: *packed frame rejects string/reference fields", R"kn(
*packed
frame BadPacked {
    field flag: bit[1] = false;
    field text: string = "nope";
}
)kn", true);

    t.expectVmOutput("96. VM 5C.3: Union types (int || string) with zero-alloc tagged value & when narrowing", R"kn(
*no-gc
class UnionValDemo {
    pick (int || string) {
        -arg asNum: bool;
        if asNum {
            return 42;
        }
        return "hello-union";
    }

    describe (string) {
        -arg u: int || string;
        return when u {
            as int n => "num:" + (n * 2);
            as string s => "str:" + s;
        };
    }

    main {
        a: int || string = pick <- true;
        b: int || string = pick <- false;
        Console.log <- describe <- a;
        Console.log <- describe <- b;
    }
}
)kn", "UnionValDemo::main", {"num:84", "str:hello-union"});

    t.expectVmOutput("97. VM 5C.3: Union of classes calls common method directly & specific method after `as`", R"kn(
*no-gc
class Dog {
    speak (string) { return "woof"; }
    fetch (string) { return "ball"; }
}

*no-gc
class Cat {
    speak (string) { return "meow"; }
    climb (string) { return "tree"; }
}

*no-gc
class UnionClassDemo {
    make (Dog || Cat) {
        -arg isDog: bool;
        if isDog { return new Dog; }
        return new Cat;
    }

    main {
        p1: Dog || Cat = make <- true;
        p2: Dog || Cat = make <- false;
        Console.log <- p1.speak;
        Console.log <- p2.speak;
        if p1 as Dog {
            Console.log <- p1.fetch;
        }
        if p2 as Cat {
            Console.log <- p2.climb;
        }
    }
}
)kn", "UnionClassDemo::main", {"woof", "meow", "ball", "tree"});

    t.expectSema("98. Sema 5C.3: Non-exhaustive when on union type rejected", R"kn(
class BadUnionWhen {
    test {
        -arg u: int || string;
        when u {
            as int n { Console.log <- n; };
        };
    }
}
)kn", true);

    t.expectVmOutput("99. VM 5C.3: provide / provided + forwarding + *auto-providing + qualified paths", R"kn(
*no-gc
frame Config {
    field mult: int = 10;
}

*no-gc
frame Prefix {
    field tag: string = "LOG";
}

*no-gc
class ProvideDemo {
    compute (int) {
        -arg x: int;
        provided -arg cfg: Config;
        return x * cfg.mult;
    }

    format (string) {
        provided -arg cfg: Prefix;
        return cfg.tag;
    }

    *auto-providing
    relay (int) {
        -arg v: int;
        return compute <- v + 1;
    }

    main {
        cfg: Config = new Config;
        pref: Prefix = new Prefix;

        provide cfg {
            Console.log <- compute <- 5;
            Console.log <- relay <- 5;
        }

        provide ProvideDemo.compute.cfg <- cfg, ProvideDemo.format.cfg <- pref {
            Console.log <- format + ":" + (compute <- 3);
        }
    }
}
)kn", "ProvideDemo::main", {"50", "60", "LOG:30"});

    t.expectSema("100. Sema 5C.3: Missing provided variable rejected at compile time", R"kn(
frame Ctx {}
class MissingProvide {
    need {
        -arg x: int;
        provided -arg ctx: Ctx;
        Console.log <- x;
    }
    badCaller {
        need <- 10;
    }
}
)kn", true);

    t.expectSema("101. Sema 5C.3: Passing provided parameter manually via <- rejected", R"kn(
frame Ctx {}
class ManualProvideArg {
    need {
        -arg x: int;
        provided -arg ctx: Ctx;
        Console.log <- x;
    }
    badCaller {
        c: Ctx = new Ctx;
        need <- 10, c;
    }
}
)kn", true);


    // ==================== Stage 5C.4a: Memory Safety, Leak & Optimization Audit Regression Tests ====================

    t.expectVmOutput("102. Audit 5C.4a: Move from arena to manual + array move + return from arena + break/throw unwind", R"kn(
*no-gc
class Box {
    field v: int = 0;
    field s: string = "";
    constructor {
        -arg x: int;
        -arg text: string;
        v = x;
        s = text;
    }
    destructor {
        Console.log <- "dtor:" + v;
    }
}

*no-gc
class ArenaEdgeDemo {
    makeFromArena (Box) {
        arena 128 {
            b: Box = new Box <- 77, "returned-from-arena-heap-string-over-23b";
            return b;
        }
    }

    main {
        manual mOut: Box? = null;
        scoped arrOut: int[]? = null;
        arena 128 {
            tmp: Box = new Box <- 11, "moved-to-manual-heap-string-over-23bytes";
            arr: int[] = [5, 6, 7];
            mOut = tmp;
            arrOut = arr;
        }
        Console.log <- mOut?v ?? 0;
        Console.log <- (arrOut?len ?? 0);
        delete mOut;

        for i in 1..3 {
            arena 64 {
                x: Box = new Box <- i, "temp";
                if x.v == 1 { break; }
            }
        }

        err: Exception? = null;
        try err {
            arena 64 {
                ex: IllegalStateException = new IllegalStateException <- "arena-err";
                ex.throw;
            }
        }
        else {
            Console.log <- "caught:" + (err?message ?? "");
        }

        retBox: Box = makeFromArena;
        Console.log <- retBox.v;
    }
}
)kn", "ArenaEdgeDemo::main", {"11", "3", "dtor:11", "caught:arena-err", "77", "dtor:77"});

    t.expectVmOutput("103. Audit 5C.4a: MoveScoped parameter transfers ownership cleanly (no double-free) & ExprStmt runs dtor", R"kn(
*no-gc
scoped class Res {
    field id: int = 0;
    constructor {
        -arg i: int;
        id = i;
    }
    destructor {
        Console.log <- "free:" + id;
    }
}

*no-gc
class MoveParamDemo {
    consume {
        scoped -arg r: Res;
        Console.log <- "used:" + r.id;
    }

    make (Res) {
        return new Res <- 2;
    }

    main {
        r1: Res = new Res <- 1;
        consume <- r1;
        make;
        Console.log <- "done";
    }
}
)kn", "MoveParamDemo::main", {"used:1", "free:1", "free:2", "done"});

    t.expectVmCheck("104. Audit 5C.4a: GC traces live objects inside Union (A || B) and Tuple (A, int) roots", R"kn(
class Tag {
    field code: int = 0;
    constructor {
        -arg c: int;
        code = c;
    }
}

class GcUnionTupleDemo {
    makeTuple (Tag, int) {
        return (new Tag <- 55), 9;
    }

    main {
        u: Tag || int = new Tag <- 44;
        tup: (Tag, int) = makeTuple;
        for i in 1..100 {
            junk: Tag = new Tag <- i;
            if junk.code < 0 { Console.log <- junk.code; }
        }
        Kinet.gc;
        if u as Tag t {
            Console.log <- t.code;
        }
        Console.log <- tup[0].code;
    }
}
)kn", "GcUnionTupleDemo::main", {"44", "55"}, [](const VmResult& r, std::string& note) {
        note = "liveGc=" + std::to_string(r.liveGcAfterRun) + ", collected=" + std::to_string(r.gcObjectsCollected);
        return r.liveGcAfterRun == 2 && r.gcObjectsCollected >= 100;
    });


    // ==================== Stage 5C.4b: Phase State Graphs & Shared Phase ====================

    t.expectVmOutput("105. VM 5C.4b: phase state graph (Opened -> Active -> Committed/RolledBack) + if/else merge + when @Phase", R"kn(
*no-gc
class SqlTransaction {
    phase Opened, Active, Committed, RolledBack;

    phase Opened begin {
        phase = Active;
        Console.log <- "tx:begin";
    }

    phase Active execute {
        -arg sql: string;
        Console.log <- "tx:exec:" + sql;
    }

    phase Active commit {
        phase = Committed;
        Console.log <- "tx:commit";
    }

    phase Opened || Active rollback {
        phase = RolledBack;
        Console.log <- "tx:rollback";
    }
}

*no-gc
class PhaseDemo {
    inspect {
        -arg tx: SqlTransaction@(Opened || Active);
        when tx {
            as @Opened {
                Console.log <- "state:Opened";
                tx.begin;
            };
            as @Active {
                Console.log <- "state:Active";
            };
        };
    }

    main {
        scoped tx: SqlTransaction = new SqlTransaction;
        tx.begin;
        tx.execute <- "INSERT";
        flag: bool = true;
        if flag {
            tx.commit;
        }
        else {
            tx.rollback;
        }

        tx2: SqlTransaction = new SqlTransaction;
        inspect <- tx2;
        tx2.rollback;
    }
}
)kn", "PhaseDemo::main", {"tx:begin", "tx:exec:INSERT", "tx:commit", "state:Opened", "tx:begin", "tx:rollback"});

    t.expectSema("106. Sema 5C.4b: Calling phase-restricted method in wrong phase rejected", R"kn(
class Tx {
    phase Opened, Active, Closed;
    phase Opened open { phase = Active; }
    phase Active query { Console.log <- 1; }
    phase Active close { phase = Closed; }
}
class BadPhaseCall {
    test {
        scoped tx: Tx = new Tx;
        tx.query;
    }
}
)kn", true);

    t.expectSema("107. Sema 5C.4b: Scoped phased object leaving scope in non-terminal phase rejected", R"kn(
class Tx {
    phase Opened, Active, Closed;
    phase Opened open { phase = Active; }
    phase Active close { phase = Closed; }
}
class BadTerminalPhase {
    test {
        scoped tx: Tx = new Tx;
        tx.open;
    }
}
)kn", true);

    t.expectSema("108. Sema 5C.4b: Loop phase invariant violation (irreversible transition inside loop) rejected", R"kn(
class Tx {
    phase Opened, Active, Closed;
    phase Opened open { phase = Active; }
    phase Active close { phase = Closed; }
}
class BadLoopPhase {
    test {
        tx: Tx = new Tx;
        tx.open;
        for i in 1..3 {
            tx.close;
        }
    }
}
)kn", true);

    t.expectVmOutput("109. VM 5C.4b: shared phase atomic 16-bit CAS returns PhaseConflictException in T~ on double transition", R"kn(
*no-gc
class SharedTx {
    shared phase Opened, Committed;

    phase Opened commit (bool~) {
        phase = Committed;
        return true;
    }
}

*no-gc
class SharedPhaseDemo {
    main {
        tx: SharedTx = new SharedTx;
        r1: bool~ = tx.commit;
        Console.log <- r1.hasException;
        ok1: bool = r1;
        Console.log <- ok1;

        txAny: SharedTx = tx;
        r2: bool~ = txAny.commit;
        Console.log <- r2.hasException;
        if r2.exception {
            ex: Exception? = r2.exception;
            isConflict: bool = ex as PhaseConflictException;
            Console.log <- isConflict;
        }
        r2.suppress;
    }
}
)kn", "SharedPhaseDemo::main", {"false", "true", "true", "true"});

    t.expectSema("110. Sema 5C.4b: shared phase method with transition must return T~", R"kn(
class BadSharedTx {
    shared phase Opened, Closed;
    phase Opened close {
        phase = Closed;
    }
}
)kn", true);


    // ==================== Stage 6.1: Core Contracts, Optimizer, .kbc, props.kn, lazy ====================

    t.expectSema("111. Core 6.1: Custom mark-processor uses LockableCompileTarget contract polymorphically across var & field", R"kn(
*applicate <- Application.VAR, Application.FIELD
public mark Freeze {}

public mark-processor FreezeProcessor {
    compileExecute {
        -arg m: Freeze;
        -arg target: CompileTarget;
        if target as LockableCompileTarget lk {
            lk.setLock <- true;
        }
    }
}

class FreezeDemo {
    *freeze
    field f: int = 1;
    test {
        *freeze
        v: int = 2;
        v = 3;
    }
}
)kn", true);

    t.expectVmCheck("112. Opt 6.1: Constant folding (60 * 1000L, 2 ** 10), dead branch elimination & static arena pre-sizing", R"kn(
*no-gc
class BigItem {
    field a: int = 1;
    field b: int = 2;
    field c: int = 3;
    field d: int = 4;
}

*no-gc
class OptDemo {
    main {
        millis: long = 60 * 1000L;
        powVal: int = 2 ** 10;
        if false {
            Console.log <- "dead-branch";
        }
        else {
            Console.log <- millis;
            Console.log <- powVal;
        }

        // Arena requests 1 byte, optimizer statically pre-sizes it for 2 BigItems -> 1 chunk, 0 overflow!
        arena 1 {
            x: BigItem = new BigItem;
            y: BigItem = new BigItem;
            Console.log <- x.a + y.d;
        }
    }
}
)kn", "OptDemo::main", {"60000", "1024", "5"}, [](const VmResult& r, std::string& note) {
        note = "ops=" + std::to_string(r.instructionsExecuted) + ", chunks=" + std::to_string(r.arenaChunksAllocated);
        return r.arenaChunksAllocated == 1 && r.instructionsExecuted < 60;
    });

    t.expectKbcRoundTrip("113. KBC 6.1: Binary .kbc serialize -> deserialize -> execute round-trip", R"kn(
*no-gc
class KbcApp {
    fact (int) {
        -arg n: int;
        if n <= 1 { return 1; }
        return n * (fact <- n - 1);
    }
    main {
        Console.log <- "fact5=" + (fact <- 5);
    }
}
)kn", "KbcApp::main", {"fact5=120"});

    t.expectSemaMulti("114. Props 6.1: props.kn maxStructuresPerFile enforces per-file structure limit", {
        R"kn(
props ProjectProps {
    prop maxStructuresPerFile {
        link -arg limit: int;
        limit = 1;
    }
}
)kn",
        R"kn(
class First {}
class Second {}
)kn"
    }, true);

    t.expectSemaMulti("115. Props 6.1: props.kn disableGC = true enforces project-wide *no-gc", {
        R"kn(
props ProjectProps {
    prop disableGC {
        link -arg value: bool;
        value = true;
    }
}
)kn",
        R"kn(
class Item {}
class BadGcVar {
    test {
        safe x: Item = new Item;
        Console.log <- 1;
    }
}
)kn"
    }, true);

    t.expectSemaMulti("116. Props 6.1: props.kn manageAccess bans PublicAccess on classes", {
        R"kn(
props ProjectProps {
    prop manageAccess {
        link -arg arr: any;
        arr.remove <- classOf(PublicAccess);
    }
}
)kn",
        R"kn(
public class ForbiddenPublic {}
)kn"
    }, true);

    t.expectVmOutput("117. VM 6.1: Method-local `class-manage` & `lazy class-manage` persist across calls (initialized once)", R"kn(
*no-gc
class StaticLocalDemo {
    counter (int) {
        -arg seed: int;
        class-manage hits: int = 0;
        lazy class-manage base: int = seed * 10;
        hits++;
        return base + hits;
    }

    main {
        Console.log <- counter <- 5;
        Console.log <- counter <- 99;
        Console.log <- counter <- 123;
    }
}
)kn", "StaticLocalDemo::main", {"51", "52", "53"});

    t.expectSema("118. Sema 6.1: Non-lazy `class-manage` local variable cannot reference method parameter", R"kn(
class BadStaticLocal {
    test {
        -arg x: int;
        class-manage bad: int = x + 1;
        Console.log <- bad;
    }
}
)kn", true);

    t.expectVmOutput("119. VM 6.1: `lazy` method (Lazy<T>) defers evaluation, caches result & resets on .suppress", R"kn(
*no-gc
class LazyDemo {
    field runs: int = 0;

    lazy compute (int) {
        runs++;
        return runs * 100;
    }

    main {
        d: LazyDemo = new LazyDemo;
        lz = d.compute;
        Console.log <- d.runs;
        a: int = lz.invoke;
        b: int = lz;
        Console.log <- a;
        Console.log <- b;
        Console.log <- d.runs;
        lz.suppress;
        c: int = lz.invoke;
        Console.log <- c;
        Console.log <- d.runs;
    }
}
)kn", "LazyDemo::main", {"0", "100", "100", "1", "200", "2"});


    // ==================== Stage 6.1b: Child CompileTarget Navigation, Handles & ClassManageableCompileTarget ====================

    t.expectVmOutput("120. Core 6.1b: *utility processor traverses cls.fields & cls.methods, sets isClassManage & executes statically", R"kn(
*applicate <- Application.CLASS
public mark Utility {}

public mark-processor UtilityProcessor {
    compileExecute {
        -arg m: Utility;
        -arg cls: CompileClass;
        cls.setLock <- true;
        for f in cls.fields {
            f.setClassManage <- true;
        }
        for method in cls.methods {
            if !method.isConstructor && !method.isDestructor {
                method.setClassManage <- true;
            }
        }
    }
}

*no-gc
*utility
class MathUtil {
    field factor: int = 10;

    scale (int) {
        -arg x: int;
        return x * factor;
    }
}

*no-gc
class UtilityRunner {
    main {
        Console.log <- MathUtil.factor;
        Console.log <- MathUtil.scale <- 7;
        MathUtil.factor = 3;
        Console.log <- MathUtil.scale <- 7;
    }
}
)kn", "UtilityRunner::main", {"10", "70", "21"});

    t.expectSema("121. Core 6.1b: ClassManageableCompileTarget works polymorphically on both field and method targets", R"kn(
*applicate <- Application.FIELD, Application.METHOD
public mark MakeStatic {}

public mark-processor MakeStaticProcessor {
    compileExecute {
        -arg m: MakeStatic;
        -arg target: CompileTarget;
        if target as ClassManageableCompileTarget cm {
            cm.setClassManage <- true;
            if cm.isClassManage {
                target.reportError <- "marked-static:" + target.name;
            }
        }
    }
}

class DemoStatic {
    *make-static
    field counter: int = 0;
}
)kn", true);

    t.expectSema("122. Core 6.1b: Nested navigation cls.methods -> m.params locks all parameters of every method", R"kn(
*applicate <- Application.CLASS
public mark LockAllParams {}

public mark-processor LockAllParamsProcessor {
    compileExecute {
        -arg m: LockAllParams;
        -arg cls: CompileClass;
        for method in cls.methods {
            for p in method.params {
                p.setLock <- true;
            }
        }
    }
}

*lock-all-params
class StrictService {
    work {
        -arg x: int;
        x = 99;
        Console.log <- x;
    }
}
)kn", true);


    // ==================== Stage 6.1c: Lambda-Based Codegen, AOP, Mark Composition & compileFinish ====================

    t.expectVmOutput("123. Meta 6.1c: Typed AST codegen (*setter stdlib + custom *getter via methodBuilder)", R"kn(
*applicate <- Application.CLASS
public mark Getter {}

public mark-processor GetterProcessor {
    compileExecute {
        -arg m: Getter;
        -arg cls: CompileClass;
        for f in cls.fields {
            mb: CompileMethodBuilder = cls.methodBuilder;
            mb.setName <- "get" + f.name.capitalize;
            mb.setReturnType <- f.type;
            mb.setClassManage <- f.isClassManage;
            mb.body <- ([method] => {
                return f.select <- method;
            });
            mb.build.register;
        }
    }
}

*no-gc
*setter
*getter
class Profile {
    field hp: int = 50;
    lock field id: int = 7;
}

*no-gc
class GetterSetterDemo {
    main {
        p: Profile = new Profile;
        Console.log <- p.getHp;
        Console.log <- p.getId;
        p.setHp <- 120;
        Console.log <- p.getHp;
    }
}
)kn", "GetterSetterDemo::main", {"50", "7", "120"});

    t.expectVmOutput("124. Meta 6.1c: Lambda-based cls.fieldBuilder (CodeExpr) & cls.methodBuilder (CodeBlock) with zero code strings", R"kn(
*applicate <- Application.CLASS
public mark WithBonus {}

public mark-processor WithBonusProcessor {
    compileExecute {
        -arg m: WithBonus;
        -arg cls: CompileClass;
        fb: CompileFieldBuilder = cls.fieldBuilder;
        fb.setName <- "bonus";
        fb.setType <- classOf(int);
        fb.setInitializer <- ([] => 23);
        fb.build.register;

        mb: CompileMethodBuilder = cls.methodBuilder;
        mb.setName <- "totalScore";
        mb.setReturnType <- classOf(int);
        mb.body <- ([method] => {
            return base + bonus;
        });
        mb.build.register;
    }
}

*no-gc
*with-bonus
class PlayerScore {
    field base: int = 77;
}

*no-gc
class GenMemberDemo {
    main {
        ps: PlayerScore = new PlayerScore;
        Console.log <- ps.bonus;
        Console.log <- ps.totalScore;
    }
}
)kn", "GenMemberDemo::main", {"23", "100"});

    t.expectVmError("125. Meta 6.1c: Lambda-based method.addRequire ([x] => x > 0) traps on invalid arg", R"kn(
*applicate <- Application.METHOD
public mark PositiveArg {}

public mark-processor PositiveArgProcessor {
    compileExecute {
        -arg m: PositiveArg;
        -arg method: CompileMethod;
        method.addRequire <- ([x] => x > 0);
    }
}

*no-gc
class GuardedMath {
    *positive-arg
    doubleIt (int) {
        -arg x: int;
        return x * 2;
    }

    main {
        Console.log <- doubleIt <- 5;
        Console.log <- doubleIt <- -1;
    }
}
)kn", "GuardedMath::main", "RequireMaskThrownException");

    t.expectVmOutput("126. Meta 6.1c: Compile-time AOP (prependBody, appendBody, addEnsure) runs on normal & early return", R"kn(
*applicate <- Application.METHOD
public mark Traced {}

public mark-processor TracedProcessor {
    compileExecute {
        -arg m: Traced;
        -arg method: CompileMethod;
        method.prependBody <- ([] => {
            Console.log <- ">> enter";
        });
        method.appendBody <- ([] => {
            Console.log <- "<< exit";
        });
        method.addEnsure <- ([] => calls > 0);
    }
}

*no-gc
class AopService {
    field calls: int = 0;

    *traced
    run (int) {
        -arg x: int;
        calls++;
        Console.log <- "body:" + x;
        return x + 1;
    }

    main {
        s: AopService = new AopService;
        Console.log <- s.run <- 9;
    }
}
)kn", "AopService::main", {">> enter", "body:9", "<< exit", "10"});

    t.expectVmOutput("127. Meta 6.1c: Spring-style meta-mark composition (*rest-controller -> *controller + *json-body) & hasMark", R"kn(
*applicate <- Application.CLASS
public mark Controller {}

*applicate <- Application.CLASS
public mark JsonBody {}

*applicate <- Application.CLASS
*controller
*json-body
public mark RestController {}

public mark-processor ControllerAuditProcessor {
    compileExecute {
        -arg m: Controller;
        -arg cls: CompileClass;
        if (cls.hasMark <- "json-body") {
            mb: CompileMethodBuilder = cls.methodBuilder;
            mb.setName <- "contentType";
            mb.setReturnType <- classOf(string);
            mb.body <- ([method] => {
                return "application/json";
            });
            mb.build.register;
        }
    }
}

*no-gc
*rest-controller
class UserApi {}

*no-gc
class MetaMarkDemo {
    main {
        api: UserApi = new UserApi;
        Console.log <- api.contentType;
    }
}
)kn", "MetaMarkDemo::main", {"application/json"});

    t.expectSema("128. Meta 6.1c: compileFinish scans project.classesWithMark across entire project", R"kn(
*applicate <- Application.CLASS
public mark Service {}

public mark-processor ServiceRegistryProcessor {
    compileFinish {
        -arg project: CompileProject;
        svcs = project.classesWithMark <- "service";
        if svcs.len == 2 {
            for s in svcs {
                s.setLock <- true;
            }
            project.reportError <- "registered-services:" + svcs.len;
        }
    }
}

*service
class AuthService {}

*service
class BillingService {}

class PlainHelper {}
)kn", true);

    t.expectSema("129. Meta 6.1c: *setter automatically skips lock fields (setId not generated)", R"kn(
*setter
class LockedModel {
    lock field id: int = 1;
}
class BadSetLock {
    test {
        m: LockedModel = new LockedModel;
        m.setId <- 2;
    }
}
)kn", true);

    // ==================== Phase 1 Audit Regression Tests ====================

    t.expectVmOutput("130. Audit: GC with non-zero primitive class-manage fields & Kinet.gc", R"kn(
class GcGlobalHost {
    class-manage field counter: int = 42;
    class-manage field label: string = "hello-gc-global-long-string-over-23-bytes";

    main {
        Kinet.gc;
        for i in 0..<80 {
            tmp: GcGlobalHost = new GcGlobalHost;
        }
        Kinet.gc;
        Console.log <- GcGlobalHost.counter;
        Console.log <- GcGlobalHost.label;
    }
}
)kn", "GcGlobalHost::main", {"42", "hello-gc-global-long-string-over-23-bytes"});

    t.expectVmError("131. Audit: Unhandled exception preserves trace cleanly without UAF", R"kn(
class Bomb {
    boom {
        ex: RuntimeException = new RuntimeException <- "boom!";
        ex.throw;
    }
    main {
        b: Bomb = new Bomb;
        b.boom;
    }
}
)kn", "Bomb::main", "Unhandled exception: RuntimeException");

    t.expectSema("132. Audit: Cyclic inheritance rejected without stack overflow", R"kn(
class CycleA {
    extend this public CycleB;
}
class CycleB {
    extend this public CycleA;
}
)kn", true);

    t.expectVmError("133. Audit: INT64_MIN / -1 traps cleanly instead of SIGFPE", R"kn(
class DivMin {
    main {
        a: long = -9223372036854775807L - 1L;
        b: long = -1L;
        Console.log <- a / b;
    }
}
)kn", "DivMin::main", "Integer overflow in division");

    t.expectVmOutput("134. Audit: Vtable dispatches distinct overloads with identical arity", R"kn(
contract Formatter {
    embody fmt (string) { -arg x: int; }
    embody fmt (string) { -arg s: string; }
}
class MyFormatter {
    contract this public Formatter;
    override fmt (string) { -arg x: int; return "int:" + x; }
    override fmt (string) { -arg s: string; return "str:" + s; }
    main {
        f: Formatter = new MyFormatter;
        Console.log <- f.fmt <- 7;
        Console.log <- f.fmt <- "ok";
    }
}
)kn", "MyFormatter::main", {"int:7", "str:ok"});

    t.expectVmOutput("135. Audit: Inner-scope scoped destructor runs on throw with 0 leaks", R"kn(
scoped class InnerRes {
    field id: int = 0;
    constructor { -arg i: int; id = i; }
    destructor { Console.log <- "dtor:" + id; }
}
class UnwindInnerDemo {
    failInner {
        if true {
            r: InnerRes = new InnerRes <- 99;
            ex: RuntimeException = new RuntimeException <- "err";
            ex.throw;
        }
    }
    main {
        e: Exception? = null;
        try e {
            u: UnwindInnerDemo = new UnwindInnerDemo;
            u.failInner;
        } else {
            Console.log <- "caught";
        }
    }
}
)kn", "UnwindInnerDemo::main", {"dtor:99", "caught"});

    // 136. Audit: Malformed .kbc with huge count rejected safely without OOM
    {
        std::vector<uint8_t> badKbc = {
            0x4B, 0x42, 0x43, 0x00, // "KBC\0"
            0x07, 0x00, 0x00, 0x00, // version 7
            0xFF, 0xFF, 0xFF, 0x7F  // nInts = 2147483647
        };
        std::string err;
        auto res = KbcSerializer::deserialize(badKbc, &err);
        t.expectBool("136. Audit: Malformed .kbc rejected safely", !res.has_value() && !err.empty(), err);
    }

    // ==================== Stage 6.1d: Unified Reflection Hierarchy & Typed Builders ====================

    t.expectKbcRoundTrip("137. Reflect 6.1d: Runtime classOf(primitives & classes), TypeMeta/FieldMeta/MethodMeta/ParamMeta + getMark + .kbc round-trip", R"kn(
namespace demo.refl;

*runtime
*applicate <- Application.CLASS, Application.FIELD
public mark Info {
    field tag: string = "def";
    field level: int = 1;
}

*no-gc
*info <- "entity", level: 7
class Account {
    *info <- "secret"
    lock field id: int = 10;
    private field balance: double = 0.0;

    deposit (int) {
        -arg amount: int = 5;
        return id + amount;
    }
}

class ReflectApp {
    main {
        ci: Class = classOf(int);
        cs: Class = classOf(string);
        cb: Class = classOf(bool);
        Console.log <- ci.name + ":" + ci.isPrimitive + ":" + ci.sizeOf;
        Console.log <- cs.name + ":" + cs.isPrimitive + ":" + cs.sizeOf;
        Console.log <- cb.name + ":" + cb.isPrimitive + ":" + cb.sizeOf;

        ca: Class = classOf(Account);
        Console.log <- ca.fqn + ":" + ca.isNoGc + ":" + (ca.access == Access.PUBLIC);
        Console.log <- (ca.hasMark <- classOf(Info));

        mk: Mark? = ca.getMark <- classOf(Info);
        if mk as Info inf {
            Console.log <- inf.tag + ":" + inf.level;
        }

        fId: RuntimeField? = ca.getField <- "id";
        if fId as RuntimeField rf {
            Console.log <- rf.name + ":" + rf.type.name + ":" + rf.isLock + ":" + (rf.memoryColor == MemoryColor.VALUE);
        }

        mDep: RuntimeMethod? = ca.getMethod <- "deposit";
        if mDep as RuntimeMethod rm {
            ps: RuntimeParam[] = rm.params;
            Console.log <- rm.returnType.name + ":" + ps.len + ":" + ps[0].name + ":" + ps[0].hasDefault;
        }
    }
}
)kn", "ReflectApp::main", {
        "int:true:4",
        "string:true:24",
        "bool:true:1",
        "demo.refl.Account:true:true",
        "true",
        "entity:7",
        "id:int:true:true",
        "int:1:amount:true"
    });

    t.expectVmOutput("138. Reflect 6.1d: Runtime Class combinators (.nullable, .array, .exceptional, .exact, .or, .atPhase) & Types.tuple/bit/sbit", R"kn(
class Conn {
    phase Closed, Open;
}

class CombinatorApp {
    main {
        ci: Class = classOf(int);
        cNull: Class = ci.nullable;
        cArr: Class = ci.array;
        cExc: Class = ci.exceptional;
        cEx: Class = classOf(Conn).exact;
        cUnion: Class = ci.or <- classOf(string);
        cPh: Class = classOf(Conn).atPhase <- ["Open"];
        cTup: Class = Types.tuple <- ci, classOf(bool);
        cBit: Class = Types.bit <- 5;
        cSbit: Class = Types.sbit <- 12;

        Console.log <- cNull.isNullable + ":" + (cNull.innerType?equals <- ci ?? false);
        Console.log <- cArr.isArray + ":" + cExc.isExceptional + ":" + cEx.isExact;
        Console.log <- cUnion.isUnion + ":" + cUnion.elementTypes.len;
        Console.log <- cPh.isPhased + ":" + cTup.isTuple + ":" + cTup.elementTypes.len;
        Console.log <- cBit.name + ":" + cBit.sizeOf + ":" + cSbit.name + ":" + cSbit.sizeOf;
        Console.log <- (ci.nullable.equals <- cNull);
    }
}
)kn", "CombinatorApp::main", {
        "true:true",
        "true:true:true",
        "true:2",
        "true:true:2",
        "bit[5]:1:sbit[12]:2",
        "true"
    });

    t.expectVmOutput("139. Builder 6.1d: CompileArgument (auto-naming with collision avoidance, defaultValue, lock, select) + methodBuilder return-type auto-inference + ensure", R"kn(
*applicate <- Application.CLASS
public mark AutoMethods {}

public mark-processor AutoMethodsProcessor {
    compileExecute {
        -arg m: AutoMethods;
        -arg cls: CompileClass;

        // Collision avoidance: class has field `arg0`, so auto-named args become `arg1` and `arg2`
        a1: CompileArgument = ((CompileArgument.of <- classOf(int)).setLock <- true).build;
        a2: CompileArgument = ((CompileArgument.of <- classOf(int)).setDefaultValue <- ([] => 40)).build;

        mb1: CompileMethodBuilder = cls.methodBuilder;
        mb1.setName <- "calc";
        mb1.appendArguments <- a1, a2;
        mb1.addRequire <- ([method] => (a1.select <- method) >= 0);
        mb1.body <- ([method] => {
            s = (a1.select <- method) + (a2.select <- method);
            ensure s >= 40;
            return s;
        });
        mb1.build.register;

        // Multi-branch return inference -> int || string
        flagArg: CompileArgument = (CompileArgument.of <- classOf(bool), "flag").build;
        mb2: CompileMethodBuilder = cls.methodBuilder;
        mb2.setName <- "pick";
        mb2.addArgument <- flagArg;
        mb2.body <- ([method] => {
            if (flagArg.select <- method) {
                return 99;
            }
            return "ok";
        });
        mb2.build.register;

        // Nullable return inference -> string?
        mb3: CompileMethodBuilder = cls.methodBuilder;
        mb3.setName <- "maybeText";
        mb3.addArgument <- flagArg;
        mb3.body <- ([method] => {
            if (flagArg.select <- method) {
                return "yes";
            }
            return null;
        });
        mb3.build.register;

        // Void return inference -> none
        mb4: CompileMethodBuilder = cls.methodBuilder;
        mb4.setName <- "ping";
        mb4.body <- ([method] => {
            Console.log <- "pong";
        });
        mb4.build.register;
    }
}

*no-gc
*auto-methods
class CalcHost {
    field arg0: int = 100;
}

*no-gc
class BuilderInferDemo {
    main {
        c: CalcHost = new CalcHost;
        Console.log <- c.calc <- 2;
        r1: int || string = c.pick <- true;
        r2: int || string = c.pick <- false;
        Console.log <- (r1 as int);
        Console.log <- (r2 as string);
        mt1: string? = c.maybeText <- true;
        mt2: string? = c.maybeText <- false;
        Console.log <- (mt1 ?? "nil") + ":" + (mt2 ?? "nil");
        c.ping;
    }
}
)kn", "BuilderInferDemo::main", {"42", "99", "ok", "yes:nil", "pong"});

    t.expectVmOutput("140. Builder 6.1d: cls.fieldBuilder (initializer, class-manage, aliasTo chain field)", R"kn(
*applicate <- Application.CLASS
public mark WithFields {}

public mark-processor WithFieldsProcessor {
    compileExecute {
        -arg m: WithFields;
        -arg cls: CompileClass;

        fb1: CompileFieldBuilder = cls.fieldBuilder;
        fb1.setName <- "counter";
        fb1.setType <- classOf(int);
        fb1.setClassManage <- true;
        fb1.setInitializer <- ([] => 77);
        fb1.build.register;

        fb2: CompileFieldBuilder = cls.fieldBuilder;
        fb2.setName <- "aliased";
        fb2.setType <- classOf(int);
        fb2.aliasTo <- classOf(BaseData), "secret";
        fb2.build.register;
    }
}

*no-gc
class BaseData {
    field secret: int = 55;
}

*no-gc
*with-fields
class DerivedData {
    extend this public BaseData;

    main {
        Console.log <- DerivedData.counter;
        d: DerivedData = new DerivedData;
        Console.log <- d.aliased;
        d.aliased = 88;
        Console.log <- d.secret;
    }
}
)kn", "DerivedData::main", {"77", "55", "88"});

    t.expectVmOutput("141. Builder 6.1d: cls.constructorBuilder (constructBase + class-manage) & cls.destructorBuilder (scoped, 0 leaks)", R"kn(
*applicate <- Application.CLASS
public mark AutoLifecycle {}

public mark-processor AutoLifecycleProcessor {
    compileExecute {
        -arg m: AutoLifecycle;
        -arg cls: CompileClass;

        aVal: CompileArgument = (CompileArgument.of <- classOf(int), "v").build;
        cb: CompileConstructorBuilder = cls.constructorBuilder;
        cb.addArgument <- aVal;
        cb.constructBase <- classOf(BaseBox), [([] => (aVal.select <- cb))];
        cb.body <- ([ctor] => {
            Console.log <- "ctor:" + (aVal.select <- ctor);
        });
        cb.build.register;

        scb: CompileConstructorBuilder = cls.constructorBuilder;
        scb.setClassManage <- true;
        scb.body <- ([ctor] => {
            Console.log <- "static-ctor";
        });
        scb.build.register;

        db: CompileDestructorBuilder = cls.destructorBuilder;
        db.body <- ([dtor] => {
            Console.log <- "dtor:" + baseVal;
        });
        db.build.register;
    }
}

*no-gc
class BaseBox {
    field baseVal: int = 0;
    constructor {
        -arg x: int;
        baseVal = x;
    }
}

*no-gc
*auto-lifecycle
scoped class DerivedBox {
    extend this public BaseBox;
}

*no-gc
class LifecycleRunner {
    main {
        b: DerivedBox = new DerivedBox <- 123;
        Console.log <- b.baseVal;
    }
}
)kn", "LifecycleRunner::main", {"static-ctor", "ctor:123", "123", "dtor:123"});

    t.expectVmOutput("142. Builder 6.1d: compileFinish project builders (classBuilder, frameBuilder, enumBuilder, findClass, subtypesOf, classesWithMark)", R"kn(
*applicate <- Application.CLASS
public mark Entity {}

public mark-processor ProjectGenProcessor {
    compileFinish {
        -arg project: CompileProject;

        // 1. Generate Enum
        eb: CompileClassBuilder = project.enumBuilder;
        eb.setName <- "GenStatus";
        eb.addEnumEntry <- "OK";
        eb.addEnumEntry <- "ERR";
        eb.build.register;

        // 2. Generate Frame
        frb: CompileClassBuilder = project.frameBuilder;
        frb.setName <- "GenPair";
        frCls: CompileClass = frb.build.register;
        frFb: CompileFieldBuilder = frCls.fieldBuilder;
        frFb.setName <- "a";
        frFb.setType <- classOf(int);
        frFb.build.register;

        // 3. Generate Contract implementation for subtypesOf(Repo)
        for r in project.subtypesOf <- classOf(Repo) {
            cb: CompileClassBuilder = project.classBuilder;
            cb.setName <- r.name + "Impl";
            cb.setNoGc <- true;
            cb.addContract <- r.asClass;
            impl: CompileClass = cb.build.register;

            mb: CompileMethodBuilder = impl.methodBuilder;
            mb.setName <- "id";
            mb.setReturnType <- classOf(int);
            mb.body <- ([m] => { return 777; });
            mb.build.register;
        }

        // 4. Verify classesWithMark & findClass
        ents = project.classesWithMark <- classOf(Entity);
        if ents.len != 1 {
            project.reportError <- "Expected 1 entity";
        }
        if (project.findClass <- "UserRepo") == null {
            project.reportError <- "UserRepo not found";
        }
    }
}

*no-gc
public contract Repo {
    embody id (int);
}

*no-gc
*entity
class UserRepo {
    contract this public Repo;
    override id (int) { return 1; }
}

*no-gc
class ProjectGenRunner {
    main {
        Console.log <- GenStatus.ERR.ordinal + ":" + GenStatus.ERR.name;
        p: GenPair = new GenPair;
        p.a = 42;
        Console.log <- p.a;
        impl: Repo = new UserRepoImpl;
        Console.log <- impl.id;
    }
}
)kn", "ProjectGenRunner::main", {"1:ERR", "42", "777"});

    t.expectVmOutput("143. Mutation 6.1d: In-place mutations (appendArguments, addDefer, replaceBody, setReturnType, removeField, removeMethod, addContract, field.setInitializer)", R"kn(
*applicate <- Application.CLASS
public mark PatchMe {}

public mark-processor PatchMeProcessor {
    compileExecute {
        -arg m: PatchMe;
        -arg cls: CompileClass;

        cls.removeField <- "deadField";
        cls.removeMethod <- "deadMethod";
        cls.addContract <- classOf(Pingable);

        fOpt: CompileField? = cls.getField <- "val";
        if fOpt as CompileField f {
            f.setInitializer <- ([] => 10);
        }

        cmOpt: CompileMethod? = cls.getMethod <- "compute";
        if cmOpt as CompileMethod cm {
            extra: CompileArgument = ((CompileArgument.of <- classOf(int), "bonus").setDefaultValue <- ([] => 5)).build;
            cm.appendArguments <- extra;
            cm.setReturnType <- classOf(int);
            cm.addDefer <- DeferKind.ALWAYS, ([] => { Console.log <- "deferred"; });
            cm.replaceBody <- ([method] => {
                return val + (extra.select <- method);
            });
        }
    }
}

*no-gc
public contract Pingable {
    embody ping (int);
}

*no-gc
*patch-me
class PatchTarget {
    field deadField: int = 999;
    field val: int = 1;

    deadMethod { Console.log <- "dead"; }
    ping (int) { return 33; }

    compute (string) {
        return "old";
    }

    main {
        t: PatchTarget = new PatchTarget;
        Console.log <- t.compute <- 20;
        Console.log <- t.compute;
        p: Pingable = t;
        Console.log <- p.ping;
    }
}
)kn", "PatchTarget::main", {"deferred", "30", "deferred", "15", "33"});

    t.expectVmOutput("144. Reflect 6.1d: Polymorphic ReflectTarget helper accepts Class, RuntimeField, and RuntimeMethod uniformly", R"kn(
*applicate <- Application.CLASS, Application.FIELD, Application.METHOD
public mark Marker {}

*no-gc
*marker
class Sample {
    *marker
    field x: int = 1;

    *marker
    foo {}
}

class PolyReflectApp {
    describe (string) {
        link -arg rt: ReflectTarget;
        return rt.name + ":" + rt.markCount + ":" + (rt.hasMark <- classOf(Marker));
    }

    main {
        c: Class = classOf(Sample);
        Console.log <- (describe <- c);
        fOpt: RuntimeField? = c.getField <- "x";
        if fOpt as RuntimeField rf { Console.log <- (describe <- rf); }
        mOpt: RuntimeMethod? = c.getMethod <- "foo";
        if mOpt as RuntimeMethod rm { Console.log <- (describe <- rm); }
    }
}
)kn", "PolyReflectApp::main", {
        "Sample:2:true",
        "x:1:true",
        "foo:1:true"
    });

    t.expectVmOutput("145. Ergonomics 6.2: Cascade operator '..' (fields, compound, flow calls, zero-arg, new, scoped, ranges)", R"kn(
*no-gc
class Box {
    public field val: int = 0;
    public field tag: string = "init";

    add (int) {
        -arg d: int;
        val += d;
        return val;
    }

    bump {
        val += 1;
    }
}

*no-gc
class CascadeDemo {
    main {
        scoped b: Box = new Box ..val = 10 ..val += 5 ..tag = "ok" ..add <- 7 ..bump;
        Console.log <- b.val;
        Console.log <- b.tag;

        sum: int = 0;
        for i in 0..4 {
            sum += i;
        }
        Console.log <- sum;

        w: string = when 5 {
            1..10 => "in-range";
            other => "out";
        };
        Console.log <- w;
    }
}
)kn", "CascadeDemo::main", {"23", "ok", "10", "in-range"});

    t.expectVmOutput("146. Ergonomics 6.2: Cascade '..' on CompileClassBuilder + right-associative '<-' without parens", R"kn(
*applicate <- Application.CLASS
public mark AutoCounter {}

public mark-processor AutoCounterProcessor {
    compileExecute {
        -arg mk: AutoCounter;
        -arg cls: CompileClass;

        (cls.fieldBuilder
            ..setName <- "count"
            ..setType <- classOf(int)
            ..setAccess <- Access.PUBLIC).build.register;

        (cls.methodBuilder
            ..setName <- "inc"
            ..setAccess <- Access.PUBLIC
            ..setNoGc <- true
            ..body <- ([] => {
                this.count += 1;
                return this.count;
            })).build.register;
    }
}

*auto-counter
class CounterModel {}

class CascadeMetaDemo {
    fmt (string) {
        -arg x: int;
        return "val=" + x;
    }

    main {
        m: CounterModel = new CounterModel;
        Console.log <- fmt <- m.inc;
        Console.log <- fmt <- m.inc;
    }
}
)kn", "CascadeMetaDemo::main", {"val=1", "val=2"});

    t.expectVmOutput("147. Ergonomics 6.2: Flow-sensitive '!= null' and '== null' narrowing (if, &&, early return, else)", R"kn(
class Node {
    public field label: string = "";
    constructor { -arg l: string; label = l; }
}

class NullNarrowDemo {
    pick (string) {
        -arg a: Node?;
        -arg b: Node?;
        if a != null && b != null {
            return a.label + "+" + b.label;
        }
        if a == null {
            return "a-null";
        } else {
            return "only-a:" + a.label;
        }
    }

    early (string) {
        -arg x: Node?;
        if x == null {
            return "none";
        }
        return x.label;
    }

    main {
        n1: Node = new Node <- "L";
        n2: Node = new Node <- "R";
        Console.log <- pick <- n1, n2;
        Console.log <- pick <- n1, null;
        Console.log <- pick <- null, n2;
        Console.log <- early <- null;
        Console.log <- early <- n1;
    }
}
)kn", "NullNarrowDemo::main", {"L+R", "only-a:L", "a-null", "none", "L"});

    t.expectSema("147b. Sema 6.2: Nullable access without null check still rejected", R"kn(
class Box {
    public field v: int = 1;
}
class BadNull {
    main {
        b: Box? = null;
        Console.log <- b.v;
    }
}
)kn", true);

    t.expectVmOutput("148. Ergonomics 6.2: Immutable handle types (Class/RuntimeField) pass to normal '-arg' without 'link'", R"kn(
class Item {
    public field price: int = 10;
}

class HandleArgDemo {
    describe (string) {
        -arg rt: ReflectTarget;
        return rt.name;
    }

    main {
        c: Class = classOf(Item);
        Console.log <- describe <- c;
        f: RuntimeField? = c.getField <- "price";
        if f != null {
            Console.log <- describe <- f;
        }
    }
}
)kn", "HandleArgDemo::main", {"Item", "price"});

    t.expectVmOutput("149. Stdlib 6.2: Functional.kn (*no-gc lambda-contracts Action/Predicate/UnaryOp/BinaryOp/Consumer/Supplier)", R"kn(
*no-gc
class FunctionalDemo {
    runAction {
        -arg act: Action;
        act.run;
    }

    filterCheck (bool) {
        -arg v: int;
        -arg pred: IntPredicate;
        return pred.test <- v;
    }

    mapAndFold (int) {
        -arg a: int;
        -arg b: int;
        -arg unary: IntUnaryOp;
        -arg bin: IntBinaryOp;
        return bin.apply <- (unary.apply <- a), (unary.apply <- b);
    }

    consumeStr {
        -arg sup: StringSupplier;
        -arg con: StringConsumer;
        con.accept <- sup.get;
    }

    main {
        runAction <- ([] => { Console.log <- "action-ok"; });
        Console.log <- filterCheck <- 12, ([x] => x > 10);
        Console.log <- mapAndFold <- 3, 4, ([x] => x * 2), ([l, r] => l + r);
        consumeStr <- ([] => "hello-functional"), ([s] => { Console.log <- s; });
    }
}
)kn", "FunctionalDemo::main", {"action-ok", "true", "14", "hello-functional"});

    t.expectVmOutput("150. Perf 6.2: CoW refcounted heap strings (>23B) across fields, arrays, concat & self-assign with 0 leaks", R"kn(
*no-gc
class StrBox {
    public field text: string = "";
}

*no-gc
class CowStringDemo {
    main {
        prefix: string = "very-long-prefix-exceeding-23-bytes-";
        full: string = prefix + "suffix-payload";
        scoped box: StrBox = new StrBox ..text = full;
        box.text = box.text;
        copyStr: string = box.text;
        arr: string[] = [copyStr, full + "-v2"];
        Console.log <- box.text;
        Console.log <- arr[0];
        Console.log <- arr[1];
    }
}
)kn", "CowStringDemo::main", {
        "very-long-prefix-exceeding-23-bytes-suffix-payload",
        "very-long-prefix-exceeding-23-bytes-suffix-payload",
        "very-long-prefix-exceeding-23-bytes-suffix-payload-v2"
    });

    {
        BytecodeModule optMod;
        FunctionChunk fn;
        fn.name = "Opt::main";
        fn.maxRegs = 4;
        fn.code = {
            encodeAsBx(OpCode::LoadI16, 1, 42),        // 0: r1 = 42
            encodeAsBx(OpCode::Jmp, 0, 2),             // 1: jmp -> 4 (jumps over dead code)
            encodeAsBx(OpCode::LoadI16, 1, 99),        // 2: dead!
            encodeAsBx(OpCode::LoadI16, 1, 100),       // 3: dead!
            encodeAsBx(OpCode::Jmp, 0, 1),             // 4: jmp -> 6 (threaded target)
            encodeAsBx(OpCode::LoadI16, 1, 77),        // 5: dead!
            encodeABC(OpCode::PrintI64, 1),            // 6: print r1
            encodeABC(OpCode::Ret, 0, 0),              // 7: ret
            encodeAsBx(OpCode::LoadI16, 1, 123)        // 8: dead after Ret!
        };
        fn.lines = std::vector<uint32_t>(fn.code.size(), 1u);
        optMod.functions.push_back(std::move(fn));
        optMod.funcIndex.emplace("Opt::main", 0);

        const OptimizationStats stats = BytecodeOptimizer::optimize(optMod);
        std::string vErr;
        const bool valid = VirtualMachine::validateModule(optMod, vErr);
        VirtualMachine vm;
        const VmResult res = vm.execute(optMod, "Opt::main");
        const bool ok = valid && res.ok &&
                        stats.threadedJumps > 0 &&
                        stats.removedDeadCode > 0 &&
                        res.output.size() == 1 && res.output[0] == "42" &&
                        res.liveOwnedAfterRun == 0;
        t.expectBool("151. Opt 6.2: BytecodeOptimizer jump-threading & dead-code elimination", ok,
                     ok ? ("threaded=" + std::to_string(stats.threadedJumps) +
                           ", dead=" + std::to_string(stats.removedDeadCode))
                        : (vErr.empty() ? res.error : vErr));
    }

    t.expectVmOutput("152. Concurrency 6.2: AtomicInt & AtomicBool across threads (Thread.spawnNoGc)", R"kn(
*no-gc
class AtomicDemo {
    main {
        scoped counter: AtomicInt = new AtomicInt <- 10;
        scoped flag: AtomicBool = new AtomicBool <- false;
        Console.log <- counter.get;
        Console.log <- counter.add <- 5;
        Console.log <- counter.sub <- 3;
        Console.log <- counter.compareAndSet <- 12, 20;
        Console.log <- counter.get;
        Console.log <- flag.compareAndSet <- false, true;
        Console.log <- flag.get;

        scoped sum: AtomicInt = new AtomicInt <- 0;
        {
            t1: Thread = Thread.spawnNoGc <- ([] => {
                for i in 1..100 {
                    sum.add <- 1;
                }
            });
            t2: Thread = Thread.spawnNoGc <- ([] => {
                for i in 1..100 {
                    sum.add <- 1;
                }
            });
            t1.join;
            t2.join;
        }
        Console.log <- sum.get;
    }
}
)kn", "AtomicDemo::main", {"10", "15", "12", "true", "20", "true", "true", "200"});

    t.expectVmOutput("153. Concurrency 6.2: scoped class Thread subclass (.start + RAII join in destructor)", R"kn(
*no-gc
class Payload {
    public field tag: string = "worker-payload-exceeding-23-bytes";
}

*no-gc
scoped class WorkerThread {
    parent this public Thread;
    scoped field payload: Payload = new Payload;
    field outRef: AtomicInt;
    field mult: int = 1;

    constructor {
        -arg out: AtomicInt;
        -arg m: int;
        this.outRef = out;
        this.mult = m;
    }

    override run {
        Thread.yield;
        Thread.sleep <- 1;
        this.outRef.add <- 7 * this.mult;
        Console.log <- this.payload.tag;
    }
}

*no-gc
class ThreadSubclassDemo {
    main {
        scoped acc: AtomicInt = new AtomicInt <- 0;
        {
            scoped w: WorkerThread = new WorkerThread <- acc, 6;
            w.start;
            // deterministic join happens in WorkerThread destructor before payload is freed!
        }
        Console.log <- acc.get;
    }
}
)kn", "ThreadSubclassDemo::main", {"worker-payload-exceeding-23-bytes", "42"});

    t.expectSema("154. Sema 6.2: safe GC allocation inside Thread.run rejected (*no-gc)", R"kn(
class Box {
    public field v: int = 1;
}

scoped class BadThread {
    parent this public Thread;

    override run {
        safe b: Box = new Box;
        Console.log <- b.v;
    }
}
)kn", true);

    t.expectVmOutput("155. Concurrency 6.2: Channel<int> & Channel<string> (CoW >23B) + tryReceive + close/catch", R"kn(
*no-gc
class ChannelDemo {
    main {
        ch: Channel<int> = new Channel<int>;
        emptyVal: int? = ch.tryReceive;
        Console.log <- emptyVal == null;

        t: Thread = Thread.spawnNoGc <- ([] => {
            ch.send <- 11;
            ch.send <- 22;
            ch.close;
        });

        Console.log <- ch.receive;
        Console.log <- ch.receive;
        t.join;
        Console.log <- ch.isClosed;

        err: Exception? = null;
        try err {
            x: int = ch.receive;
            Console.log <- x;
        }
        else-if err as ChannelClosedException {
            Console.log <- "caught-closed";
        }

        sch: Channel<string> = new Channel<string>;
        t2: Thread = Thread.spawnNoGc <- ([] => {
            longStr: string = "channel-heap-string-prefix-" + "payload-over-23-bytes";
            sch.send <- longStr;
        });
        got: string = sch.receive;
        t2.join;
        Console.log <- got;
    }
}
)kn", "ChannelDemo::main", {
        "true", "11", "22", "true", "caught-closed",
        "channel-heap-string-prefix-payload-over-23-bytes"
    });

    t.expectVmOutput("156. Concurrency 6.2: Channel<T> move semantics for scoped objects (0 leaks)", R"kn(
*no-gc
scoped class MsgBox {
    public field code: int = 0;
    public field label: string = "";

    constructor {
        -arg c: int;
        -arg l: string;
        this.code = c;
        this.label = l;
    }
}

*no-gc
class MoveChannelDemo {
    main {
        ch: Channel<MsgBox> = new Channel<MsgBox>;
        {
            scoped item: MsgBox = new MsgBox <- 99, "moved-scoped-payload-over-23-bytes";
            ch.send <- item;
        }
        recv: MsgBox = ch.receive;
        Console.log <- recv.code;
        Console.log <- recv.label;
    }
}
)kn", "MoveChannelDemo::main", {"99", "moved-scoped-payload-over-23-bytes"});

    t.expectSema("157. Sema 6.2: Channel<T>.send use-after-move rejected", R"kn(
*no-gc
scoped class Token {
    public field id: int = 1;
}

*no-gc
class BadMove {
    main {
        ch: Channel<Token> = new Channel<Token>;
        scoped tok: Token = new Token;
        ch.send <- tok;
        Console.log <- tok.id;
    }
}
)kn", true);

    t.expectVmOutput("158. Concurrency 6.2: Shared<T> atomic refcounting across threads (0 leaks)", R"kn(
*no-gc
class SharedDemo {
    main {
        s1: Shared<string> = new Shared<string> <- ("shared-cow-string-" + "longer-than-23-bytes");
        Console.log <- s1.refCount;
        {
            s2: Shared<string> = s1.clone;
            Console.log <- s1.refCount;
            t: Thread = Thread.spawnNoGc <- ([] => {
                Console.log <- s2.get;
            });
            t.join;
        }
        Console.log <- s1.refCount;
        Console.log <- s1.get;
    }
}
)kn", "SharedDemo::main", {
        "1", "2",
        "shared-cow-string-longer-than-23-bytes",
        "1",
        "shared-cow-string-longer-than-23-bytes"
    });

    t.expectVmOutput("159. Concurrency 6.2: Thread-safe lazy class-manage initialized once across concurrent threads", R"kn(
*no-gc
class ConfigOnce {
    class-manage field initCount: int = 0;

    class-manage computeOnce (int) {
        initCount = initCount + 1;
        Thread.sleep <- 2;
        return 777;
    }

    class-manage getCached (int) {
        lazy class-manage cached: int = computeOnce;
        return cached;
    }

    main {
        scoped sum: AtomicInt = new AtomicInt <- 0;
        Tasks.scope <- ([scope] => {
            for i in 1..4 {
                scope.spawn <- ([] => {
                    sum.add <- getCached;
                });
            }
        });
        Console.log <- initCount;
        Console.log <- sum.get;
    }
}
)kn", "ConfigOnce::main", {"1", "3108"});

    t.expectVmOutput("160. Concurrency 6.2: Tasks.scope structured concurrency with zero-copy link borrow", R"kn(
*no-gc
class SharedAcc {
    scoped field total: AtomicInt = new AtomicInt <- 0;
    public field factor: int = 10;

    addScaled {
        -arg n: int;
        this.total.add <- n * this.factor;
    }

    value (int) {
        return this.total.get;
    }
}

*no-gc
class TaskScopeDemo {
    runWithBorrow {
        link -arg acc: SharedAcc;
        Tasks.scope <- ([scope] => {
            scope.spawn <- ([] => { acc.addScaled <- 2; });
            scope.spawn <- ([] => { acc.addScaled <- 3; });
            scope.spawn <- ([] => { acc.addScaled <- 5; });
        });
    }

    main {
        scoped acc: SharedAcc = new SharedAcc;
        runWithBorrow <- acc;
        Console.log <- acc.value;
    }
}
)kn", "TaskScopeDemo::main", {"100"});

    t.expectVmOutput("161. Concurrency 6.2: async method (Incoming<T>) + wait + .wait + exception propagation", R"kn(
*no-gc
class AsyncDemo {
    async calc (int) {
        -arg a: int;
        -arg b: int;
        Thread.sleep <- 1;
        return a * b;
    }

    async greet (string) {
        -arg who: string;
        return "async-hello-exceeding-23-bytes-" + who;
    }

    async boom (int) {
        ex: RuntimeException = new RuntimeException <- "async-boom";
        ex.throw;
        return 0;
    }

    main {
        t1: Incoming<int> = calc <- 6, 7;
        t2: Incoming<string> = greet <- "kinet";
        Console.log <- wait t1;
        Console.log <- t2.wait;
        Console.log <- t1.isReady;

        err: Exception? = null;
        try err {
            bad: Incoming<int> = boom;
            v: int = wait bad;
            Console.log <- v;
        }
        else-if err as RuntimeException re {
            Console.log <- re.message;
        }
    }
}
)kn", "AsyncDemo::main", {"42", "async-hello-exceeding-23-bytes-kinet", "true", "async-boom"});

    t.expectKbcRoundTrip("162. Runtime Marks 6.3a: *runtime retains field values in .kbc while non-runtime marks keep name only", R"kn(
*runtime
*applicate <- Application.CLASS
public mark RtTag {
    field label: string = "def";
    field code: int = 9;
}

*applicate <- Application.CLASS
public mark CompileTag {
    field label: string = "compile-def";
    field code: int = 42;
}

*rt-tag <- "live", code: 77
*compile-tag <- "build-only", code: 99
class TargetObj {}

class RetentionApp {
    main {
        c: Class = classOf(TargetObj);
        Console.log <- (c.hasMark <- classOf(RtTag));
        Console.log <- (c.hasMark <- classOf(CompileTag));

        if (c.getMark <- classOf(RtTag)) as RtTag rt {
            Console.log <- rt.label + ":" + rt.code;
        }
        if (c.getMark <- classOf(CompileTag)) as CompileTag ct {
            Console.log <- ct.label + ":" + ct.code;
        }
    }
}
)kn", "RetentionApp::main", {"true", "true", "live:77", ":0"});

    t.expectKbcRoundTrip("163. Runtime Marks 6.3a: runtimeExecute bootstrap across Class/Field/Method/Param ordered by *order", R"kn(
*runtime
*applicate <- Application.CLASS, Application.FIELD, Application.METHOD, Application.PARAM
public mark TraceRt {
    field tag: string = "def";
}

*order <- 2
public mark-processor SecondRtProc {
    runtimeExecute {
        -arg m: TraceRt;
        -arg target: ReflectTarget;
        Console.log <- "p2:any:" + target.name + ":" + m.tag;
    }
}

*order <- 1
public mark-processor FirstRtProc {
    runtimeExecute {
        -arg m: TraceRt;
        -arg cls: Class;
        Console.log <- "p1:class:" + cls.name + ":" + m.tag;
    }

    runtimeExecute {
        -arg m: TraceRt;
        -arg fld: RuntimeField;
        Console.log <- "p1:field:" + fld.name + ":" + m.tag;
    }

    runtimeExecute {
        -arg m: TraceRt;
        -arg meth: RuntimeMethod;
        Console.log <- "p1:method:" + meth.name + ":" + m.tag;
    }

    runtimeExecute {
        -arg m: TraceRt;
        -arg prm: RuntimeParam;
        Console.log <- "p1:param:" + prm.name + ":" + m.tag;
    }
}

*trace-rt <- "svc"
class ServiceRt {
    *trace-rt <- "id"
    field uid: int = 1;

    *trace-rt <- "op"
    handle {
        *trace-rt <- "arg"
        -arg payload: string;
    }
}

class BootApp {
    main {
        Console.log <- "main";
    }
}
)kn", "BootApp::main", {
        "p1:class:ServiceRt:svc",
        "p1:field:uid:id",
        "p1:method:handle:op",
        "p1:param:payload:arg",
        "p2:any:ServiceRt:svc",
        "p2:any:uid:id",
        "p2:any:handle:op",
        "p2:any:payload:arg",
        "main"
    });

    t.expectSema("164. Sema 6.3a: runtimeExecute on non-*runtime mark is rejected", R"kn(
*applicate <- Application.CLASS
public mark PlainMark {
    field v: int = 1;
}

public mark-processor BadRtProc {
    runtimeExecute {
        -arg m: PlainMark;
        -arg cls: Class;
    }
}

class App { main {} }
)kn", true);

    t.expectVmOutput("165. Runtime Marks 6.3a: Types.classesWithMark + Class.fieldsWithMark/methodsWithMark + target-typed Class.newInstance", R"kn(
*runtime
*applicate <- Application.CLASS
public mark Command {
    field name: string = "";
}

*runtime
*applicate <- Application.FIELD, Application.METHOD
public mark Flag {}

public contract CommandHandler {
    embody run (string);
}

*command <- "ping"
class PingCmd {
    contract this public CommandHandler;

    *flag
    field count: int = 3;

    *flag
    override run (string) {
        return "pong:" + count;
    }
}

*command <- "echo"
class EchoCmd {
    contract this public CommandHandler;

    override run (string) {
        return "echo-ok";
    }
}

class RegistryApp {
    main {
        cmds: Class[] = Types.classesWithMark <- classOf(Command);
        Console.log <- cmds.len;
        for c in cmds {
            if (c.getMark <- classOf(Command)) as Command cmd {
                h: CommandHandler? = c.newInstance;
                if h != null {
                    Console.log <- cmd.name + "=" + h.run;
                }
            }
        }
        pCls: Class = classOf(PingCmd);
        Console.log <- (pCls.fieldsWithMark <- classOf(Flag)).len;
        Console.log <- (pCls.methodsWithMark <- classOf(Flag)).len;
    }
}
)kn", "RegistryApp::main", {"2", "ping=pong:3", "echo=echo-ok", "1", "1"});

    t.expectSema("166. Sema 6.3a: Class.newInstance without explicit nullable target type is rejected", R"kn(
class Box {}
class App {
    main {
        x = classOf(Box).newInstance;
    }
}
)kn", true);

    t.expectVmOutput("167. FFI 6.3b: RawPointer<T> (*no-gc alloc, read, write, offset, isNull, free)", R"kn(
*no-gc
class PtrApp {
    main {
        empty: RawPointer<ubyte> = null;
        Console.log <- empty.isNull;

        buf: RawPointer<int> = new RawPointer<int> <- 4;
        Console.log <- buf.isNull;
        buf.write <- 10;
        p1: RawPointer<int> = buf.offset <- 1;
        p1.write <- 25;
        p2: RawPointer<int> = buf.offset <- 2;
        p2.write <- 99;
        Console.log <- buf.read + (buf.offset <- 1).read + (buf.offset <- 2).read + (buf.offset <- 3).read;
        Console.log <- buf.address != (0 as ulong);
        buf.free;
    }
}
)kn", "PtrApp::main", {"true", "false", "134", "true"});

    t.expectKbcRoundTrip("168. FFI 6.3b: extern \"C\" calling libc (abs, strlen) and libm (sqrt, pow) + .kbc round-trip", R"kn(
*no-gc
class NativeStd {
    class-manage extern "C" abs (int) { -arg x: int; }
    class-manage extern "C" atoi (int) { -arg s: string; }
    class-manage extern "C" "libm.so.6" sqrt (double) { -arg x: double; }
    class-manage extern "C" "libm.so.6" pow (double) { -arg x: double; -arg y: double; }

    main {
        Console.log <- (abs <- -42);
        Console.log <- (atoi <- "12345");
        Console.log <- (sqrt <- 25.0);
        Console.log <- (pow <- 2.0, 5.0);
    }
}
)kn", "NativeStd::main", {"42", "12345", "5", "32"});

    {
        const std::string hdrPath = "/tmp/kinet_ffi_test.h";
        const std::string srcPath = "/tmp/kinet_ffi_test.c";
        const std::string soPath  = "/tmp/libkinet_ffi_test.so";
        {
            std::ofstream hf(hdrPath);
            hf << "#pragma once\n"
               << "int fastAdd(int a, int b);\n"
               << "int sumArray(const int* arr, int len);\n";
            std::ofstream cf(srcPath);
            cf << "int fastAdd(int a, int b) { return a + b; }\n"
               << "int sumArray(const int* arr, int len) { int s = 0; for (int i = 0; i < len; ++i) s += arr[i]; return s; }\n";
        }
        const int rc = std::system(("gcc -shared -fPIC " + srcPath + " -o " + soPath).c_str());
        t.expectBool("169a. FFI 6.3b: compile test C shared library", rc == 0);
        if (rc == 0) {
            t.expectVmOutput("169b. FFI 6.3b: import \"header.h\" from cpp \"lib.so\" direct C calls + RawPointer<int>", R"kn(
import "/tmp/kinet_ffi_test.h" from cpp "/tmp/libkinet_ffi_test.so";

*no-gc
class NativeMath {
    main {
        Console.log <- (fastAdd <- 10, 20);
        buf: RawPointer<int> = new RawPointer<int> <- 3;
        buf.write <- 4;
        (buf.offset <- 1).write <- 5;
        (buf.offset <- 2).write <- 6;
        Console.log <- (sumArray <- buf, 3);
        buf.free;
    }
}
)kn", "NativeMath::main", {"30", "15"});
        }
        std::remove(hdrPath.c_str());
        std::remove(srcPath.c_str());
        std::remove(soPath.c_str());
    }

    {
        const std::string sampleHpp = R"cpp(
class Counter {
public:
    Counter(int initial);
    ~Counter();
    void add(int delta);
    int value() const;
};
)cpp";
        const auto gen = kinet::frontend::CppBridgeGen::generateFromSource(sampleHpp, "counter.hpp", "libcounter.so");
        t.expectBool("170a. FFI 6.3b: kn bind generates C++ extern \"C\" bridge",
                     gen.cppSource.find("extern \"C\"") != std::string::npos &&
                     gen.cppSource.find("Counter_new(int initial)") != std::string::npos &&
                     gen.cppSource.find("Counter_delete(void* self)") != std::string::npos &&
                     gen.cppSource.find("Counter_add(void* self, int delta)") != std::string::npos);
        t.expectBool("170b. FFI 6.3b: kn bind generates scoped Kinet wrapper class",
                     gen.kinetSource.find("public scoped class Counter") != std::string::npos &&
                     gen.kinetSource.find("RawPointer<ubyte>") != std::string::npos &&
                     gen.kinetSource.find("destructor") != std::string::npos);
        t.expectSema("170c. FFI 6.3b: generated Kinet bridge wrapper passes type-checking", gen.kinetSource, false);
    }

    return t.summary();
}

} // namespace

int main(int argc, char** argv) {
    bool useColor = true;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--no-color") useColor = false;
    }

    const std::vector<LoadedUnit> coreUnits = loadCoreStdlib(std::filesystem::path(KINET_STDLIB_DIR) / "kinet" / "core");
    if (coreUnits.empty()) {
        std::cerr << "[FATAL] No core stdlib files found in " << (std::filesystem::path(KINET_STDLIB_DIR) / "kinet" / "core") << "\n";
        return EXIT_FAILURE;
    }

    DiagnosticRenderer renderer(useColor);
    std::vector<const Program*> coreProgs;
    coreProgs.reserve(coreUnits.size());
    for (const auto& u : coreUnits) {
        if (!u.ok) {
            for (const auto& d : u.diagnostics) {
                std::cerr << renderer.render(d, u.source);
            }
            return EXIT_FAILURE;
        }
        coreProgs.push_back(&u.program);
    }

    if (argc >= 3 && std::string_view(argv[1]) == "--explain") {
        std::cout << DiagnosticRenderer::explainCode(argv[2]) << "\n";
        return EXIT_SUCCESS;
    }

    if (argc <= 1 || std::string_view(argv[1]) == "test" || std::string_view(argv[1]) == "--no-color") {
        return runTestSuite(coreProgs, useColor);
    }

    const std::string cmd = argv[1];
    std::vector<std::string> rest;
    for (int i = 2; i < argc; ++i) rest.emplace_back(argv[i]);

    if (cmd == "run" || cmd == "check" || cmd == "build") {
        return runCliCommand(coreProgs, cmd, rest);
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

    std::cerr << "Kinet CLI v0.4d\n"
              << "Commands:\n"
              << "  kn test                                                Run built-in test suite\n"
              << "  kn run   <files...> [--entry C::m] [--debug] [--disasm] Compile and execute\n"
              << "  kn check <files...> [--no-color]                        Type-check only\n"
              << "  kn bind  <header.hpp> [--lib lib.so] [--out-dir dir]   Generate C++ FFI bridge\n";
    return EXIT_FAILURE;
}
