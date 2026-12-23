#include "kinet/backend/JitEngine.hpp"
#include "kinet/backend/LlvmAotEmitter.hpp"
#include "kinet/core/Diagnostics.hpp"
#include "kinet/core/PackageFetcher.hpp"
#include "kinet/core/StdlibLoader.hpp"
#include "kinet/frontend/Lexer.hpp"
#include "kinet/frontend/Parser.hpp"
#include "kinet/frontend/CppBridgeGen.hpp"
#include "kinet/ir/Compiler.hpp"
#include "kinet/ir/Optimizer.hpp"
#include "kinet/ir/Serializer.hpp"
#include "kinet/sema/TypeChecker.hpp"
#include "kinet/vm/MarkProcessorBridge.hpp"
#include "kinet/vm/CryptoEngine.hpp"
#include "kinet/vm/HttpEngine.hpp"
#include "kinet/vm/PostgresEngine.hpp"
#include "kinet/vm/Vm.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
using namespace kinet::backend;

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
                        const std::vector<std::string>& expected,
                        std::istream* stdinStream = nullptr) {
        expectVmOutputMulti(name, {src}, entry, expected, stdinStream);
    }

    void expectVmOutputMulti(std::string_view name,
                             const std::vector<std::string_view>& sources,
                             std::string_view entry,
                             const std::vector<std::string>& expected,
                             std::istream* stdinStream = nullptr) {
        ++total_;
        const VmResult res = compileAndRunMulti(sources, entry, stdinStream);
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
                                std::string_view entry,
                                std::istream* stdinStream = nullptr) {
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
        VmConfig cfg;
        cfg.stdinStream = stdinStream;
        return vm.execute(compiled.module, entry, cfg);
    }

    void pass(std::string_view name, std::string_view note = {}) {
        ++passed_;
        std::cout << ansi_.green() << "[PASS]" << ansi_.reset() << " " << name;
        if (!note.empty()) std::cout << ansi_.gray() << " -> " << note << ansi_.reset();
        std::cout << std::endl;
    }

    void fail(std::string_view name, const std::string& reason) {
        std::cout << ansi_.red() << "[FAIL]" << ansi_.reset() << " " << name << "\n  " << reason << std::endl;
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
    public tag (string) { return "box"; }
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
    public field id: int = 7;
    public getId (int) { return id; }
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
public class User { public field id: int = 1; }
public class Role { public field rank: int = 2; }
)kn",
        R"kn(
namespace app.util;
public class Helper { public class-manage ping (int) { return 7; } }
)kn",
        R"kn(
namespace app.main;
import app.models.User;
import app.models.Models#!Role;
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
public class Item { public field v: int = 10; }
)kn",
        R"kn(
namespace app.b;
*no-gc
public class Item { public field v: int = 99; }
*no-gc
public class Extra { public field e: int = 32; }
)kn",
        R"kn(
namespace app.main;
import *;
import app.a.Items#!Item;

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
    public field r: int = 5;
}

*no-gc
class Rect {
    parent this public Shape;
    public field w: int = 3;
    public field h: int = 4;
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
    public manual field secondary: Buffer? = null;

    public initSecondary {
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
    public field fd: int = 7;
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
    public field tag: string = "orig";
    public field n: int = 10;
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
    public field val: int = 77;
    public getVal (int) { return val; }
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
    public field id: int = 0;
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
    public replace {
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
    public boost (int) {
        speed += 5;
        return speed;
    }
}

*no-gc
class Fighter {
    field dmg: int = 20;
    public strike (int) {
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
    public field a: int = 0;
    constructor {
        -arg x: int;
        a = x;
    }
}

*no-gc
class BaseB {
    public field b: int = 0;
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
    public field code: int = 11;
}

*no-gc
class Second {
    public field code: int = 22;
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

    t.expectVmCheck("81. VM 5C.1: Tri-color Mark-and-Sweep GC collects unreachable cycles & preserves live roots", R"kn(
class Node {
    public field id: int = 0;
    public field next: Node? = null;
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
    public field v: int = 0;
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
    public field x: int = 0;
    public field tag: string = "";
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
    public field code: int = 0;
    public field payload: string = "";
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

    t.expectVmCheck("93. VM 5C.3: Slab allocator (0 GC overhead in *no-gc) & Arena chunk freelist reuse", R"kn(
*no-gc
class SmallObj {
    public field a: int = 1;
    public field b: int = 2;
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
    public speak (string) { return "woof"; }
    public fetch (string) { return "ball"; }
}

*no-gc
class Cat {
    public speak (string) { return "meow"; }
    public climb (string) { return "tree"; }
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

    t.expectVmOutput("102. Audit 5C.4a: Move from arena to manual + array move + return from arena + break/throw unwind", R"kn(
*no-gc
class Box {
    public field v: int = 0;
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
    public field id: int = 0;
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
    public field code: int = 0;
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

    t.expectVmOutput("105. VM 5C.4b: phase state graph (Opened -> Active -> Committed/RolledBack) + if/else merge + when @Phase", R"kn(
*no-gc
class SqlTransaction {
    phase Opened, Active, Committed, RolledBack;

    public phase Opened begin {
        phase = Active;
        Console.log <- "tx:begin";
    }

    public phase Active execute {
        -arg sql: string;
        Console.log <- "tx:exec:" + sql;
    }

    public phase Active commit {
        phase = Committed;
        Console.log <- "tx:commit";
    }

    public phase Opened || Active rollback {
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
    public phase Opened open { phase = Active; }
    public phase Active query { Console.log <- 1; }
    public phase Active close { phase = Closed; }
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
    public phase Opened open { phase = Active; }
    public phase Active close { phase = Closed; }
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
    public phase Opened open { phase = Active; }
    public phase Active close { phase = Closed; }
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

    public phase Opened commit (bool~) {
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
    public field a: int = 1;
    field b: int = 2;
    field c: int = 3;
    public field d: int = 4;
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

    t.expectSemaMulti("115. Props 6.1: *no-gc emits warning (not error) for safe variable", {
        R"kn(
props ProjectProps {
    prop checkInfiniteLoops { return true; }
}
)kn",
        R"kn(
class Item {}
*no-gc
class BadGcVar {
    test {
        safe x: Item = new Item;
        Console.log <- 1;
    }
}
)kn"
    }, false);

    t.expectSemaMulti("116. Sema: package-protected, project-protected, api-protected & unknown modifier rejected", {
        R"kn(
namespace app.core;
*no-gc
public class Service {
    package-protected field pkgSecret: int = 1;
    project-protected field projVal: int = 2;
    api-protected field apiVal: int = 3;
    public selfCheck (int) { return apiVal; }
}
)kn",
        R"kn(
namespace other.mod;
import app.core.*;
*no-gc
class ExternalClient {
    test {
        s: Service = new Service;
        Console.log <- s.selfCheck;
        Console.log <- s.projVal; // allowed (same user project)
        Console.log <- s.apiVal;  // rejected (same project, different class -> api-protected!)
    }
}
)kn"
    }, true, "Cannot access api-protected member");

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

    t.expectVmOutput("120. Core 6.1b: *utility processor traverses cls.fields & cls.methods, sets isClassManage & executes statically", R"kn(
*applicate <- Application.CLASS
public mark StaticUtil {}

public mark-processor StaticUtilProcessor {
    compileExecute {
        -arg m: StaticUtil;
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
*static-util
class MathUtil {
    public field factor: int = 10;

    public scale (int) {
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

    {
        std::vector<uint8_t> badKbc = {
            0x4B, 0x42, 0x43, 0x00,
            0x07, 0x00, 0x00, 0x00,
            0xFF, 0xFF, 0xFF, 0x7F
        };
        std::string err;
        auto res = KbcSerializer::deserialize(badKbc, &err);
        t.expectBool("136. Audit: Malformed .kbc rejected safely", !res.has_value() && !err.empty(), err);
    }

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
        fb1.setAccess <- Access.PUBLIC;
        fb1.setClassManage <- true;
        fb1.setInitializer <- ([] => 77);
        fb1.build.register;

        fb2: CompileFieldBuilder = cls.fieldBuilder;
        fb2.setName <- "aliased";
        fb2.setType <- classOf(int);
        fb2.setAccess <- Access.PUBLIC;
        fb2.aliasTo <- classOf(BaseData), "secret";
        fb2.build.register;
    }
}

*no-gc
class BaseData {
    public field secret: int = 55;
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
    public field baseVal: int = 0;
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

    public add (int) {
        -arg d: int;
        val += d;
        return val;
    }

    public bump {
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

    t.expectVmOutput("149. Stdlib 6.2: Functional.kn (*no-gc lambda-contracts Action/Predicate/UnaryOperator/BinaryOperator/Consumer/Supplier)", R"kn(
*no-gc
class FunctionalDemo {
    runAction {
        -arg act: Action;
        act.run;
    }

    filterCheck (bool) {
        -arg v: int;
        -arg pred: Predicate<int>;
        return pred.test <- v;
    }

    mapAndFold (int) {
        -arg a: int;
        -arg b: int;
        -arg unary: UnaryOperator<int>;
        -arg bin: BinaryOperator<int>;
        return bin.apply <- (unary.apply <- a), (unary.apply <- b);
    }

    consumeStr {
        -arg sup: Supplier<string>;
        -arg con: Consumer<string>;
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
            encodeAsBx(OpCode::LoadI16, 1, 42),
            encodeAsBx(OpCode::Jmp, 0, 2),
            encodeAsBx(OpCode::LoadI16, 1, 99),
            encodeAsBx(OpCode::LoadI16, 1, 100),
            encodeAsBx(OpCode::Jmp, 0, 1),
            encodeAsBx(OpCode::LoadI16, 1, 77),
            encodeABC(OpCode::PrintI64, 1),
            encodeABC(OpCode::Ret, 0, 0),
            encodeAsBx(OpCode::LoadI16, 1, 123)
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

    t.expectSema("154. Sema 6.2: safe GC allocation inside Thread.run warns (advisory *no-gc)", R"kn(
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
)kn", false);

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

    public addScaled {
        -arg n: int;
        this.total.add <- n * this.factor;
    }

    public value (int) {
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

    t.expectVmOutput("171. Generics 6.3c: generic lambda-contracts Predicate<T>/Consumer<T>/Supplier<T>/BinaryOperator<T>/Function<T,R>", R"kn(
*no-gc
class GenericFuncApp {
    main {
        isEven: Predicate<int> = ([n] => n % 2 == 0);
        nonEmpty: Predicate<string> = ([s] => s.len > 0);
        toTag: Function<int, string> = ([n] => "v=" + n);
        addD: BinaryOperator<double> = ([a, b] => a + b);
        sup: Supplier<int> = ([] => 42);
        con: Consumer<string> = ([msg] => { Console.log <- msg; });

        Console.log <- (isEven.test <- 8);
        Console.log <- (nonEmpty.test <- "ok");
        Console.log <- (toTag.apply <- sup.get);
        Console.log <- (addD.apply <- 1.5, 2.5);
        con.accept <- "gen-ok";
    }
}
)kn", "GenericFuncApp::main", {"true", "true", "v=42", "4", "gen-ok"});

    t.expectVmOutput("172. IO 6.3c: kinet.io File, FileWriter, FileReader (write, append, size, readAll, remove, 0 leaks)", R"kn(
import kinet.io.*;

*no-gc
class IoApp {
    main {
        f: File = new File <- "/tmp/kinet_io_test.txt";
        wRes: bool~ = f.write <- "hello-";
        wRes.suppress;
        aRes: bool~ = f.append <- "kinet-io";
        aRes.suppress;

        Console.log <- f.exists;
        sz: long~ = f.size;
        if !sz.hasException {
            Console.log <- sz;
        }
        txt: string~ = f.readAll;
        if !txt.hasException {
            Console.log <- txt;
        }

        rm: bool~ = f.remove;
        rm.suppress;
        Console.log <- f.exists;
    }
}
)kn", "IoApp::main", {"true", "14", "hello-kinet-io", "false"});

    t.expectVmOutput("173. IO 6.3c: kinet.io missing file returns Exceptional<T> with IOException (0 leaks)", R"kn(
import kinet.io.*;

*no-gc
class IoErrApp {
    main {
        f: File = new File <- "/tmp/definitely_missing_kinet_io_file.txt";
        Console.log <- f.exists;
        txt: string~ = f.readAll;
        Console.log <- txt.hasException;
        if txt.exception as IOException ioe {
            Console.log <- (ioe.message.len > 0);
        }
    }
}
)kn", "IoErrApp::main", {"false", "true", "true"});

    t.expectVmOutput("174. Generics 6.4a: Full monomorphization of generic classes (Box<int>, Box<string>, Pair<K,V>, nested Box<Pair<...>>, T[], T?)", R"kn(
*no-gc
class Box<T> {
    field val: T;

    constructor {
        -arg initial: T;
        val = initial;
    }

    public get (T) { return val; }
    public set { -arg v: T; val = v; }
}

*no-gc
class Pair<K, V> {
    public field first: K;
    public field second: V;

    constructor {
        -arg k: K;
        -arg v: V;
        first = k;
        second = v;
    }
}

class Holder<T> {
    field items: T[] = [];
    public field last: T? = null;

    public setAll {
        -arg arr: T[];
        items = arr;
        if arr.len > 0 {
            last = arr[arr.len - 1];
        }
    }

    public count (int) { return items.len; }
}

class GenericMonoApp {
    main {
        scoped bi: Box<int> = new Box<int> <- 10;
        bi.set <- 42;
        Console.log <- bi.get;

        scoped bs: Box<string> = new Box<string> <- "monomorphized-cow-string-over-23-bytes";
        Console.log <- bs.get;

        p: Pair<string, int> = new Pair<string, int> <- "score", 99;
        bp: Box<Pair<string, int>> = new Box<Pair<string, int>> <- p;
        Console.log <- bp.get.first + ":" + bp.get.second;

        h: Holder<int> = new Holder<int>;
        h.setAll <- [7, 13];
        Console.log <- h.count;
        if h.last != null {
            Console.log <- h.last;
        }
    }
}
)kn", "GenericMonoApp::main", {"42", "monomorphized-cow-string-over-23-bytes", "score:99", "2", "13"});

    t.expectVmOutput("179. HTTP 6.4b: HttpServer minimalist routing + HttpClient keep-alive pool (0 leaks)", R"kn(
import kinet.net.http.*;

*no-gc
class HttpMinimalApp {
    main {
        srv: HttpServer = new HttpServer <- 0, "127.0.0.1";
        srv.get <- "/ping", ([ctx] => {
            ctx.text <- "pong";
        });
        srv.get <- "/users/:id", ([ctx] => {
            idVal: string = ctx.param <- "id";
            qVal: string = ctx.query <- "q";
            ctx.setHeader <- "X-User", idVal;
            ctx.text <- idVal + ":" + qVal;
        });
        srv.post <- "/echo", ([ctx] => {
            ctx.send <- 201, ctx.body;
        });
        srv.start;

        cli: HttpClient = new HttpClient <- 3000;
        baseUrl: string = "http://127.0.0.1:" + srv.port;

        r1: HttpResponse~ = cli.get <- baseUrl + "/ping";
        if !r1.hasException {
            Console.log <- r1.status + ":" + r1.body;
        }

        r2: HttpResponse~ = cli.get <- baseUrl + "/users/42?q=hello";
        if !r2.hasException {
            Console.log <- r2.status + ":" + r2.body + ":" + (r2.header <- "X-User");
        }

        r3: HttpResponse~ = cli.post <- baseUrl + "/echo", "payload-over-23-bytes-cow-string", "text/plain";
        if !r3.hasException {
            Console.log <- r3.status + ":" + r3.body;
        }

        r4: HttpResponse~ = cli.get <- baseUrl + "/missing";
        if !r4.hasException {
            Console.log <- r4.status;
        }

        cli.close;
        srv.stop;
    }
}
)kn", "HttpMinimalApp::main", {"200:pong", "200:42:hello:42", "201:payload-over-23-bytes-cow-string", "404"});

    t.expectVmOutput("180. HTTP 6.4b: Declarative *controller / *get / *post / *path / *body routing (0 leaks)", R"kn(
import kinet.net.http.*;

*no-gc
*controller <- "/api"
class ApiController {
    *get <- "/items/:id"
    getItem (string) {
        *path <- "id"
        -arg id: int;
        return "item-" + (id + 1);
    }

    *post <- "/items"
    createItem (string) {
        *body
        -arg payload: string;
        return "created:" + payload;
    }
}

*no-gc
class HttpControllerApp {
    main {
        srv: HttpServer = new HttpServer <- 0, "127.0.0.1";
        ctrl: ApiController = new ApiController;
        srv.registerController <- ctrl;
        srv.start;

        cli: HttpClient = new HttpClient <- 3000;
        baseUrl: string = "http://127.0.0.1:" + srv.port;

        r1: HttpResponse~ = cli.get <- baseUrl + "/api/items/99";
        if !r1.hasException {
            Console.log <- r1.status + ":" + r1.body;
        }

        r2: HttpResponse~ = cli.post <- baseUrl + "/api/items", "widget", "text/plain";
        if !r2.hasException {
            Console.log <- r2.status + ":" + r2.body;
        }

        cli.close;
        srv.stop;
    }
}
)kn", "HttpControllerApp::main", {"200:item-100", "200:created:widget"});

    t.expectVmOutput("181. HTTP 6.4b: HttpClient error returns HttpResponse~ with HttpException (0 leaks)", R"kn(
import kinet.net.http.*;

*no-gc
class HttpErrApp {
    main {
        cli: HttpClient = new HttpClient <- 500;
        r: HttpResponse~ = cli.get <- "ftp://invalid-scheme";
        Console.log <- r.hasException;
        if r.hasException {
            r.suppress;
        }
        cli.close;
    }
}
)kn", "HttpErrApp::main", {"true"});

    {
        std::istringstream fakeIn("hello world 42 9000000000 3.5 true\nrest of line\n");
        t.expectVmOutput("182. Stdlib 6.5: Console.read (whitespace), readLine, readInt, readLong, readDouble, readBool (0 leaks)", R"kn(
*native
*no-gc
class InputApp {
    main {
        w1: string = Console.read;
        w2: string = Console.read;
        n: int = Console.readInt;
        lg: long = Console.readLong;
        d: double = Console.readDouble;
        b: bool = Console.readBool;
        ln: string = Console.readLine;
        Console.log <- w1 + "|" + w2 + "|" + n + "|" + lg + "|" + d + "|" + b + "|" + ln;
    }
}
)kn", "InputApp::main", {"hello|world|42|9000000000|3.5|true|rest of line"}, &fakeIn);
    }

    t.expectVmOutput("183. IO 6.5: PrintWriter + Scanner (file & string, auto-close in destructor, 0 leaks)", R"kn(
import kinet.io.*;

*no-gc
class PrintScanApp {
    main {
        {
            pw: PrintWriter = new PrintWriter <- "/tmp/kinet_pw_scan.txt", false;
            pw.print <- "alpha ";
            pw.println <- 123;
            pw.println <- "beta-long-string-over-23-bytes";
            pw.flush;
        }
        {
            sc: Scanner = new Scanner <- "/tmp/kinet_pw_scan.txt", true;
            Console.log <- sc.hasNext;
            Console.log <- sc.next;
            Console.log <- sc.nextInt;
            Console.log <- sc.nextLine;
        }
        s2: Scanner = new Scanner <- "true 7.25", false;
        Console.log <- s2.nextBool;
        Console.log <- s2.nextDouble;
        f: File = new File <- "/tmp/kinet_pw_scan.txt";
        rm: bool~ = f.remove;
        rm.suppress;
    }
}
)kn", "PrintScanApp::main", {"true", "alpha", "123", "beta-long-string-over-23-bytes", "true", "7.25"});

    t.expectVmOutput("184. Util 6.5: Collections hierarchy, Concurrent*, Math, Time, pure-Kinet Json (0 leaks)", R"kn(
import kinet.util.*;

*no-gc
class UtilApp {
    main {
        nums: ArrayList<int> = new ArrayList<int>;
        nums.add <- 10;
        nums.add <- 20;
        nums.set <- 1, 99;
        Console.log <- nums.size + ":" + (nums.get <- 0) + ":" + (nums.get <- 1) + ":" + (nums.contains <- 99);

        st: Stack<int> = new Stack<int>;
        st.push <- 5;
        st.push <- 8;
        Console.log <- st.peek + ":" + st.pop + ":" + st.size;

        dq: ArrayDeque<int> = new ArrayDeque<int>;
        dq.offer <- 11;
        dq.offer <- 22;
        p1: int? = dq.peek;
        p2: int? = dq.poll;
        if p1 != null && p2 != null {
            Console.log <- p1 + ":" + p2 + ":" + dq.size;
        }

        tags: HashSet<string> = new HashSet<string>;
        Console.log <- tags.add <- "alpha";
        Console.log <- tags.add <- "alpha";
        Console.log <- tags.contains <- "alpha";
        Console.log <- tags.size;

        scores: HashMap<string, int> = new HashMap<string, int>;
        scores.put <- "alice", 100;
        scores.put <- "bob", 250;
        Console.log <- scores.getOrDefault <- "alice", 0;
        Console.log <- scores.getOrDefault <- "charlie", -1;
        Console.log <- scores.containsKey <- "bob";

        cmap: ConcurrentMap<string, int> = new ConcurrentMap<string, int>;
        cmap.put <- "k", 77;
        cq: ConcurrentQueue<int> = new ConcurrentQueue<int>;
        cq.offer <- 33;
        Console.log <- (cmap.getOrDefault <- "k", 0) + ":" + cq.poll;

        Console.log <- ((Math.abs <- -7) as int) + ":" + ((Math.clamp <- 15, 0, 10) as int) + ":" + (Math.gcd <- 24, 18) + ":" + (Math.factorial <- 5) + ":" + (Math.sqrt <- 16.0);
        Console.log <- (Math.PI > 3.14) && (Math.TAU > 6.28);

        d: Duration = Duration.ofSeconds <- 2L;
        sw: Stopwatch = new Stopwatch;
        sw.start;
        sw.stop;
        Console.log <- d.toMillis + ":" + (sw.elapsedNanos >= 0L);

        raw: string = "  {\"user\":\"progiple\",\"level\":65,\"active\":true}  ";
        Console.log <- (Json.isValid <- raw) + ":" + (Json.isValid <- "{bad") + ":" + (Json.getString <- raw, "user") + ":" + (Json.getInt <- raw, "level") + ":" + (Json.getBool <- raw, "active");
        Console.log <- ("  hi  ".trim) + ":" + ("abcdef".substring <- 1, 4);
    }
}
)kn", "UtilApp::main", {"2:10:99:true", "8:8:1", "11:11:1", "true", "false", "true", "1", "100", "-1", "true", "77:33", "7:10:6:120:4", "true", "2000:true", "true:false:progiple:65:true", "hi:bcd"});

    t.expectVmOutput("185. Util 6.5: for-in over Iterable<T> & Iterator<T> (ArrayList, Stack, ListIterator, 0 leaks)", R"kn(
import kinet.util.*;

*no-gc
class IterApp {
    main {
        nums: ArrayList<int> = new ArrayList<int>;
        nums.add <- 1;
        nums.add <- 2;
        nums.add <- 3;
        sum: int = 0;
        for x in nums {
            sum = sum + x;
        }
        Console.log <- sum;

        st: Stack<int> = new Stack<int>;
        st.push <- 10;
        st.push <- 20;
        stSum: int = 0;
        for v in st {
            stSum = stSum + v;
        }
        Console.log <- stSum;

        it: ListIterator<int> = new ListIterator<int> <- nums;
        itSum: int = 0;
        for y in it {
            itSum = itSum + y;
        }
        Console.log <- itSum;
    }
}
)kn", "IterApp::main", {"6", "30", "6"});

    t.expectSema("186. Sema: 'parent' on contract is rejected (must use 'contract' or 'extend')", R"kn(
contract Greeter {
    embody greet;
}
class BadImpl {
    parent this public Greeter;
    greet {}
}
)kn", true);

    t.expectVmOutput("187. Lang: dynamic array allocation new T[size] + universal hashCode & equals (0 leaks)", R"kn(
*no-gc
class Point {
    field x: int;
    field y: int;

    constructor {
        -arg px: int;
        -arg py: int;
        x = px;
        y = py;
    }

    public hashCode (long) {
        return ((x * 31) + y) as long;
    }

    public equals (bool) {
        -arg other: Point;
        return x == other.x && y == other.y;
    }
}

*no-gc
class DynBuffer<T> {
    field data: T[];

    constructor {
        -arg cap: int;
        data = new T[cap];
    }

    public len (int) { return data.len; }
}

*no-gc
class DynArrHashApp {
    main {
        n: int = 4;
        arr: int[] = new int[n];
        arr[0] = 10;
        arr[3] = 40;
        Console.log <- arr.len + ":" + arr[0] + ":" + arr[3];

        strs: string[] = new string[2];
        strs[0] = "hello-cow-string-over-23-bytes";
        Console.log <- strs.len + ":" + strs[0];

        buf: DynBuffer<int> = new DynBuffer<int> <- 5;
        Console.log <- buf.len;

        s1: string = "kinet";
        s2: string = "kinet";
        Console.log <- (s1.hashCode == s2.hashCode) + ":" + (s1.equals <- s2) + ":" + (42.equals <- 42);

        p1: Point = new Point <- 3, 4;
        p2: Point = new Point <- 3, 4;
        Console.log <- p1.hashCode + ":" + (p1.equals <- p2);
    }
}
)kn", "DynArrHashApp::main", {"4:10:40", "2:hello-cow-string-over-23-bytes", "5", "true:true:true", "97:true"});

    t.expectVmOutput("188. Concurrency: contract Lock + SpinLock (pure Kinet) & MutexLock (0 leaks)", R"kn(
*no-gc
class LockApp {
    testLock {
        link -arg lk: Lock;
        lk.acquire;
        Console.log <- lk.tryAcquire;
        lk.release;
        Console.log <- lk.tryAcquire;
        lk.release;
    }

    main {
        sp: SpinLock = new SpinLock;
        testLock <- sp;
        mx: MutexLock = new MutexLock;
        testLock <- mx;
    }
}
)kn", "LockApp::main", {"false", "true", "false", "true"});

    t.expectSema("189. Sema: class fields and methods default to private", R"kn(
*no-gc
class SecretBox {
    field secret: int = 42;
    hidden (int) { return secret; }
}

*no-gc
class AccessTest {
    main {
        b: SecretBox = new SecretBox;
        Console.log <- b.secret;
        Console.log <- b.hidden;
    }
}
)kn", true, "Cannot access private member");

    {
        auto parseAndCheckProps = [&](std::string_view src, TargetMode expected) -> bool {
            Lexer lex(src);
            const auto lr = lex.tokenize();
            if (!lr.errors.empty()) return false;
            Parser parser(lr.tokens, src);
            Program prog = parser.parseProgram();
            if (parser.hasErrors()) return false;
            std::vector<const Program*> allProgs = coreProgs;
            allProgs.push_back(&prog);
            TypeChecker checker;
            checker.marks().setStrictUnknownMarks(true);
            attachNativeMarkProcessors(checker);
            SemaContext sema = checker.analyze(allProgs);
            return !sema.hasErrors() && sema.props.targetMode == expected;
        };
        const bool okJit = parseAndCheckProps(
            "props ProjectProps { prop targetMode { link -arg m: any; m = TargetMode.JIT; } }\n",
            TargetMode::JIT);
        const bool okAot = parseAndCheckProps(
            "props ProjectProps { prop targetMode { link -arg m: any; m = TargetMode.AOT; } }\n",
            TargetMode::AOT);
        const bool okVm = parseAndCheckProps(
            "props ProjectProps { prop targetMode { link -arg m: any; m = TargetMode.VM; } }\n",
            TargetMode::VM);
        t.expectBool("190. Props 7: props.kn targetMode = TargetMode.JIT / AOT / VM",
                     okJit && okAot && okVm,
                     okJit && okAot && okVm ? "" : "targetMode mismatch");
    }

    {
        const std::string src = R"kn(
*no-gc
class JitFib {
    fib (int) {
        -arg n: int;
        if n <= 1 { return n; }
        return (fib <- n - 1) + (fib <- n - 2);
    }

    main {
        Console.log <- fib <- 10;
        sum: int = 0;
        for i in 1 .. 5 {
            sum += i * 2;
        }
        Console.log <- sum;
        Console.log <- 2 ** 8;
        Console.log <- (10 > 3);
    }
}
)kn";
        Lexer lex(src);
        const auto lr = lex.tokenize();
        Parser parser(lr.tokens, src);
        Program prog = parser.parseProgram();
        std::vector<const Program*> allProgs = coreProgs;
        allProgs.push_back(&prog);
        TypeChecker checker;
        checker.marks().setStrictUnknownMarks(true);
        attachNativeMarkProcessors(checker);
        SemaContext sema = checker.analyze(allProgs);
        Compiler comp;
        CompileResult cr = comp.compile(std::vector<const Program*>{&prog}, sema);
        JitEngine jit;
        const bool canJit = cr.ok() && jit.canJitModule(cr.module, "JitFib::main");
        const JitResult jr = jit.execute(cr.module, "JitFib::main");
        const std::vector<std::string> expected{"55", "30", "256", "true"};
        const bool pass = canJit && jr.ok && jr.usedNativeJit && jr.output == expected && jr.liveOwnedAfterRun == 0;
        t.expectBool("191. JIT 7: Native x86-64 JIT compiles & runs recursive Fibonacci + loops (0 leaks) -> " +
                         std::to_string(jr.codeBytes) + "B",
                     pass,
                     pass ? "" : ("ok=" + std::to_string(jr.ok) + " native=" + std::to_string(jr.usedNativeJit) + " err=" + jr.error));
    }

    {
        const std::string src = R"kn(
*no-gc
class AotMath {
    fact (int) {
        -arg n: int;
        if n <= 1 { return 1; }
        return n * (fact <- n - 1);
    }

    main {
        Console.log <- fact <- 6;
        Console.log <- 3 ** 4;
    }
}
)kn";
        Lexer lex(src);
        const auto lr = lex.tokenize();
        Parser parser(lr.tokens, src);
        Program prog = parser.parseProgram();
        std::vector<const Program*> allProgs = coreProgs;
        allProgs.push_back(&prog);
        TypeChecker checker;
        checker.marks().setStrictUnknownMarks(true);
        attachNativeMarkProcessors(checker);
        SemaContext sema = checker.analyze(allProgs);
        Compiler comp;
        CompileResult cr = comp.compile(std::vector<const Program*>{&prog}, sema);
        const std::filesystem::path exePath = std::filesystem::temp_directory_path() / "kinet_aot_test_192";
        const std::filesystem::path outTxt = std::filesystem::temp_directory_path() / "kinet_aot_test_192.txt";
        AotBuildOptions opts;
        const AotBuildResult ar = LlvmAotEmitter::buildExecutable(cr.module, "AotMath::main", exePath, opts);
        std::string captured;
        int rc = -1;
        if (ar.ok) {
            rc = std::system(("'" + exePath.string() + "' > '" + outTxt.string() + "'").c_str());
            std::ifstream ifs(outTxt);
            captured.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        std::error_code ec;
        std::filesystem::remove(exePath, ec);
        std::filesystem::remove(outTxt, ec);
        const bool pass = ar.ok && ar.usedLlvmNative && rc == 0 && captured == "720\n81\n";
        t.expectBool("192. AOT 7: LLVM IR (.ll) compiles native ELF binary via clang++ + libkinet-rt & runs",
                     pass,
                     pass ? "" : ("ok=" + std::to_string(ar.ok) + " err=" + ar.error + " out=" + captured));
    }

    {
        const std::string src = R"kn(
import kinet.util.*;

*no-gc
class AotFullApp {
    main {
        scoped list: ArrayList<string> = new ArrayList<string>;
        list.add <- "alpha-long-string-for-cow-test";
        list.add <- "beta";
        scoped map: HashMap<string, int> = new HashMap<string, int>;
        map.put <- "count", list.size;
        raw: string = "{\"lang\":\"Kinet\",\"ver\":1}";
        Console.log <- list.get <- 0;
        Console.log <- map.getOrDefault <- "count", 0;
        Console.log <- Json.getString <- raw, "lang";
    }
}
)kn";
        Lexer lex(src);
        const auto lr = lex.tokenize();
        Parser parser(lr.tokens, src);
        Program prog = parser.parseProgram();
        std::vector<const Program*> allProgs = coreProgs;
        allProgs.push_back(&prog);
        TypeChecker checker;
        checker.marks().setStrictUnknownMarks(true);
        attachNativeMarkProcessors(checker);
        SemaContext sema = checker.analyze(allProgs);
        Compiler comp;
        CompileResult cr = comp.compile(std::vector<const Program*>{&prog}, sema);
        const std::filesystem::path exePath = std::filesystem::temp_directory_path() / "kinet_aot_test_193";
        const std::filesystem::path outTxt = std::filesystem::temp_directory_path() / "kinet_aot_test_193.txt";
        const AotBuildResult ar = LlvmAotEmitter::buildExecutable(cr.module, "AotFullApp::main", exePath);
        std::string captured;
        int rc = -1;
        if (ar.ok) {
            rc = std::system(("'" + exePath.string() + "' > '" + outTxt.string() + "'").c_str());
            std::ifstream ifs(outTxt);
            captured.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        std::error_code ec;
        std::filesystem::remove(exePath, ec);
        std::filesystem::remove(outTxt, ec);
        const bool pass = ar.ok && rc == 0 && captured == "alpha-long-string-for-cow-test\n2\nKinet\n";
        t.expectBool("193. AOT 7: Full Kinet program (ArrayList, HashMap, Json) compiles to standalone native ELF binary",
                     pass,
                     pass ? "" : ("ok=" + std::to_string(ar.ok) + " err=" + ar.error + " out=" + captured));
    }

    t.expectVmOutput("194. Stdlib: Console.print + Scanner Iterator<string> + Closeable/Flushable (0 leaks)", R"kn(
import kinet.io.*;

*no-gc
class StdHierarchyApp {
    closeResource {
        link -arg c: Closeable;
        c.close;
    }

    main {
        Console.print <- "A:";
        Console.print <- 42;
        Console.log <- ":ok";

        scoped sc: Scanner = new Scanner <- "one two three";
        for tok in sc {
            Console.print <- tok + ",";
        }
        Console.log <- "end";
        closeResource <- sc;
    }
}
)kn", "StdHierarchyApp::main", {"A:42:ok", "one,two,three,end"});

    t.expectSema("195. Sema: Exceptional<T> with only .hasException (no suppress/reassign) rejected", R"kn(
*no-gc
class BadExCheck {
    main {
        n: int~ = Console.readInt~;
        if n.hasException {
            Console.log <- "oops";
        }
    }
}
)kn", true, "Required check missing");

    t.expectVmOutput("196. VM: frame value-copy semantics (assign + pass-by-value, 0 leaks)", R"kn(
*no-gc
frame Vec2 {
    public field x: int = 0;
    public field y: int = 0;
    public constructor { -arg ax: int; -arg ay: int; x = ax; y = ay; }
}
*no-gc
class FrameCopyTest {
    bump {
        -arg v: Vec2;
        v.x += 100;
    }
    main {
        a: Vec2 = new Vec2 <- 3, 4;
        b: Vec2 = a;
        b.x = 99;
        bump <- a;
        Console.log <- "$[a.x]:$[a.y]:$[b.x]";
    }
}
)kn", "FrameCopyTest::main", {"3:4:99"});

    t.expectSema("197a. Sema: implicit var decl enforces check-required on T~", R"kn(
*no-gc
class ImplCheck {
    main {
        n = Console.readInt~;
    }
}
)kn", true, "Required check missing");

    t.expectSema("197b. Sema: implicit var decl enforces terminal phase check", R"kn(
*no-gc
class Tx {
    phase Opened, Closed;
    public phase Opened close { phase = Closed; }
}
*no-gc
class ImplPhase {
    main {
        tx = new Tx;
    }
}
)kn", true, "non-terminal phase");

    t.expectSema("198. Sema: checked exception inside while loop rejected", R"kn(
class MyErr { parent this public CheckedException; }
class LoopThrow {
    main {
        i: int = 0;
        while i < 1 do {
            i += 1;
            MyErr.throw;
        }
    }
}
)kn", true, "Unhandled check-required exception");

    t.expectSema("199. Sema: unphased field/param cannot bypass @Phase parameter", R"kn(
class Tx {
    phase Opened, Closed;
    public phase Opened close { phase = Closed; }
}
class PhaseBypass {
    needClosed { -arg tx: Tx@Closed; }
    bad {
        -arg unknownStateTx: Tx;
        needClosed <- unknownStateTx;
    }
}
)kn", true);

    t.expectSema("200. Sema: mutable array invariance rejects Dog[] -> Animal[]", R"kn(
class Animal {}
class Dog { parent this public Animal; }
class ArrInv {
    take { -arg a: Animal[]; }
    main {
        dogs: Dog[] = [new Dog];
        take <- dogs;
    }
}
)kn", true);

    t.expectVmOutput("201. VM: Math.sqrt(int) & Math.pow(int, int) overloads", R"kn(
import kinet.util.*;
class MathOverloadApp {
    main {
        n16: int = 16;
        r: double = Math.sqrt <- n16;
        p: double = Math.pow <- 2, 10;
        Console.log <- "$[r as int]:$[p as int]";
    }
}
)kn", "MathOverloadApp::main", {"4:1024"});

    t.expectVmOutput("202. VM: import *; & single-class import kinet.util.Json;", R"kn(
import *;
class ImportAllApp {
    main {
        ok: bool = Json.isValid <- "{\"a\":1}";
        Console.log <- "$[ok]";
    }
}
)kn", "ImportAllApp::main", {"true"});

    t.expectVmOutput("203. VM: *auto-providing order-independent (main above relay)", R"kn(
*no-gc
frame Cfg { public field v: int = 7; }
class AutoProvOrder {
    compute (int) {
        -arg x: int;
        provided -arg cfg: Cfg;
        return x + cfg.v;
    }
    main {
        cfg: Cfg = new Cfg;
        provide cfg {
            Console.log <- relay <- 35;
        }
    }
    *auto-providing
    relay (int) {
        -arg x: int;
        return compute <- x;
    }
}
)kn", "AutoProvOrder::main", {"42"});

    t.expectVmOutput("204. VM: nested defer always inside inner block", R"kn(
class NestedDeferApp {
    main {
        flag: bool = true;
        if flag {
            defer always { Console.log <- "inner-defer"; }
            Console.log <- "inside";
        }
        Console.log <- "after";
    }
}
)kn", "NestedDeferApp::main", {"inside", "inner-defer", "after"});

    {
        BytecodeModule badMod;
        FunctionChunk fn;
        fn.name = "Bad::main";
        fn.maxRegs = 2;
        fn.code.push_back(encodeAsBx(OpCode::LoadI16, 99, 1));
        fn.code.push_back(encodeABC(OpCode::Ret, 0, 0));
        badMod.functions.push_back(std::move(fn));
        badMod.funcIndex["Bad::main"] = 0;
        std::string vErr;
        t.expectBool("205. Security: .kbc validator rejects out-of-bounds register",
                     !VirtualMachine::validateModule(badMod, vErr));
    }

    {
        auto lexRes = Lexer("class Div0 { main { a: int = 10; b: int = 0; Console.log <- a / b; } }").tokenize();
        Parser p(lexRes.tokens, "");
        auto prog = p.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);
        TypeChecker tc;
        attachNativeMarkProcessors(tc);
        auto sema = tc.analyze(progs);
        Compiler comp;
        auto cr = comp.compile(progs, sema);
        JitEngine jit;
        auto jr = jit.execute(cr.module, "Div0::main");
        t.expectBool("206a. Security: JIT division by zero traps cleanly",
                     !jr.ok && jr.error.find("ArithmeticException") != std::string::npos);

        auto lexRes2 = Lexer("class RecOvf { f { f; } main { f; } }").tokenize();
        Parser p2(lexRes2.tokens, "");
        auto prog2 = p2.parseProgram();
        std::vector<const Program*> progs2 = coreProgs;
        progs2.push_back(&prog2);
        TypeChecker tc2;
        attachNativeMarkProcessors(tc2);
        auto sema2 = tc2.analyze(progs2);
        Compiler comp2;
        auto cr2 = comp2.compile(progs2, sema2);
        auto jr2 = jit.execute(cr2.module, "RecOvf::main");
        t.expectBool("206b. Security: JIT recursion stack overflow traps cleanly",
                     !jr2.ok && jr2.error.find("StackOverflowError") != std::string::npos);
    }

    {
        http::HttpRequestView req;
        size_t consumed = 0;
        const std::string raw = "POST / HTTP/1.1\r\nContent-Length: 18446744073709551615\r\n\r\nhi";
        const auto st = http::parseHttpRequest(raw, req, consumed);
        t.expectBool("207. Security: HttpEngine rejects Content-Length overflow",
                     st == http::ParseStatus::Error);
    }

    t.expectVmOutput("208. Perf: Json.escape large string with escapes (0 leaks)", R"kn(
import kinet.util.*;
class JsonPerfApp {
    main {
        s: string = "\"hello\nworld\t\\test\"";
        big: string = "";
        for i in 0 ..< 50 { big = big + s; }
        esc: string = Json.escape <- big;
        Console.log <- "$[esc.len > big.len]";
    }
}
)kn", "JsonPerfApp::main", {"true"});

    t.expectSema("209a. Sema: class missing embody method becomes abstract automatically", R"kn(
contract Greeter { embody greet (string); }
class BadGreeter { contract this public Greeter; }
class Main { main { x = new BadGreeter; } }
)kn", true, "Cannot instantiate abstract/contract type");

    t.expectSema("209a2. Sema: class missing embody field rejected even if abstract", R"kn(
contract HasField { embody field id: int; embody run; }
class BadImpl { contract this public HasField; }
)kn", true, "must explicitly declare 'embody' field");

    t.expectSema("209a3. Sema: embody field directly in class rejected", R"kn(
class BadClass { embody field id: int; }
)kn", true, "can only be declared in a 'contract'");

    t.expectSema("209b. Sema: inheriting from lock class rejected", R"kn(
lock class SealedBase {}
class BadChild { parent this public SealedBase; }
)kn", true, "Cannot inherit from 'lock'");

    t.expectSema("210a. Sema: safe color on frame rejected", R"kn(
frame Pt { public field x: int = 0; }
class BadFrameSafe { main { safe p: Pt = new Pt; } }
)kn", true, "frame");

    t.expectSema("210b. Sema: nameOf unknown identifier rejected", R"kn(
class BadNameOf { main { s: string = nameOf(nonExistentSym); } }
)kn", true, "Unknown symbol");

    t.expectVmOutput("211. Mark: *setter on field & *data on class", R"kn(
class FieldSetterApp {
    *setter
    public field age: int = 10;
    public field locked: int = 99;
    main {
        app: FieldSetterApp = new FieldSetterApp;
        app.setAge <- 25;
        Console.log <- "$[app.age]";
    }
}
)kn", "FieldSetterApp::main", {"25"});

    t.expectSema("212. Sema: generic constraint on T rejects non-conforming type", R"kn(
contract Printable { embody show (string); }
class Box<T> {
    contract T public Printable;
    public field val: T;
}
class BadBoxUser {
    main {
        b: Box<int> = new Box<int>;
    }
}
)kn", true, "does not satisfy constraint");

    t.expectVmOutput("213. VM: link -arg primitive writeback", R"kn(
class LinkWritebackApp {
    addTen {
        link -arg x: int;
        x += 10;
    }
    main {
        n: int = 5;
        addTen <- n;
        Console.log <- "$[n]";
    }
}
)kn", "LinkWritebackApp::main", {"15"});

    t.expectVmOutput("214. VM: operator overloading (operator+, operator[])", R"kn(
*no-gc
frame Vec {
    public field x: int = 0;
    public field y: int = 0;
    public constructor { -arg ax: int; -arg ay: int; x = ax; y = ay; }
    public operator+ (Vec) {
        -arg o: Vec;
        return new Vec <- (x + o.x), (y + o.y);
    }
    public operator[] (int) {
        -arg idx: int;
        if idx == 0 { return x; }
        return y;
    }
}
*no-gc
class OpApp {
    main {
        a: Vec = new Vec <- 1, 2;
        b: Vec = new Vec <- 3, 4;
        c: Vec = a + b;
        Console.log <- "$[c[0]]:$[c[1]]";
    }
}
)kn", "OpApp::main", {"4:6"});

    t.expectVmOutput("215. VM: extension methods (int:doubled, string:shout)", R"kn(
class ExtHelpers {
    public int:doubled (int) { return this * 2; }
    public string:shout (string) { return this + "!"; }
}
class ExtApp {
    main {
        x: int = 21;
        s: string = "kinet";
        Console.log <- "$[x.doubled]:$[s.shout]";
    }
}
)kn", "ExtApp::main", {"42:kinet!"});

    {
        auto lr = Lexer(R"kn(
class CustomConfigException {
    parent this public RuntimeException;
    constructor {
        -arg msg: string;
        construct RuntimeException <- msg, "Check your config.kn file.";
    }
}
class CustomHintApp {
    main {
        ex: CustomConfigException = new CustomConfigException <- "Missing port";
        ex.throw;
    }
}
)kn").tokenize();
        Parser p(lr.tokens, "");
        auto prog = p.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);
        TypeChecker tc;
        attachNativeMarkProcessors(tc);
        auto sema = tc.analyze(progs);
        Compiler comp;
        auto cr = comp.compile(progs, sema);
        VirtualMachine vm;
        auto vr = vm.execute(cr.module, "CustomHintApp::main");
        t.expectBool("216. VM: custom exception hint propagated to VmResult.hint",
                     !vr.ok && vr.hint == "Check your config.kn file." && vr.liveOwnedAfterRun == 0);
    }

    {
        const std::string src217 = R"kn(
class DualEntryApp {
    main {
        Console.log <- "no-args";
    }
    main {
        -arg args: string[];
        Console.log <- "$[args.len]:$[args[0]]:$[args[1]]";
    }
}
class OnlyArgsApp {
    main {
        -arg args: string[];
        Console.log <- "only-args:$[args.len]";
    }
}
)kn";
        auto lr = Lexer(src217).tokenize();
        Parser p(lr.tokens, src217);
        auto prog = p.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);
        TypeChecker tc;
        attachNativeMarkProcessors(tc);
        auto sema = tc.analyze(progs);
        Compiler comp;
        auto cr = comp.compile(progs, sema);
        const auto kbcBytes = KbcSerializer::serialize(cr.module);
        std::string deserErr;
        const auto loadedOpt = KbcSerializer::deserialize(kbcBytes, &deserErr);

        bool ok = cr.ok() && loadedOpt.has_value();
        if (ok) {
            VirtualMachine vm;
            const std::string e1 = resolveEntryPoint(*loadedOpt, "DualEntryApp::main", false);
            auto r1 = vm.execute(*loadedOpt, e1);
            ok = ok && r1.ok && r1.output.size() == 1 && r1.output[0] == "no-args" && r1.liveOwnedAfterRun == 0;

            VmConfig cfg;
            cfg.programArgs = {"alpha", "beta-very-long-heap-string-over-23-bytes"};
            const std::string e2 = resolveEntryPoint(*loadedOpt, "DualEntryApp::main", !cfg.programArgs.empty());
            auto r2 = vm.execute(*loadedOpt, e2, cfg);
            ok = ok && r2.ok && r2.output.size() == 1 &&
                 r2.output[0] == "2:alpha:beta-very-long-heap-string-over-23-bytes" && r2.liveOwnedAfterRun == 0;

            const std::string e3 = resolveEntryPoint(*loadedOpt, "OnlyArgsApp::main", false);
            auto r3 = vm.execute(*loadedOpt, e3);
            ok = ok && r3.ok && r3.output.size() == 1 && r3.output[0] == "only-args:0" && r3.liveOwnedAfterRun == 0;
        }
        t.expectBool("217. VM: dual entry points main() and main(string[]) + .kbc roundtrip (0 leaks)", ok);
    }

    {
        const std::string src218 = R"kn(
class InterpErrApp {
    main {
        n: int = 2;
        x: int = n + 1;
        Console.log <- "val=$[n ** -1]";
    }
}
)kn";
        auto lr = Lexer(src218).tokenize();
        Parser p(lr.tokens, src218);
        auto prog = p.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);
        TypeChecker tc;
        attachNativeMarkProcessors(tc);
        auto sema = tc.analyze(progs);
        Compiler comp;
        auto cr = comp.compile(progs, sema);
        VirtualMachine vm;
        auto vr = vm.execute(cr.module, "InterpErrApp::main");
        const std::string hint = DiagnosticRenderer::inferHint(vr.error);
        t.expectBool("218. VM: runtime error inside $[...] string interpolation reports exact source line",
                     !vr.ok &&
                     vr.error.find("(line 6)") != std::string::npos &&
                     vr.error.find("Negative exponent in integer power") != std::string::npos &&
                     !hint.empty());
    }

    t.expectVmOutput("219. VM: ArrayList<int> heavy grow loop (scoped field ownership transfer, 0 leaks)", R"kn(
import kinet.util.*;

*no-gc
class HeavyGrowApp {
    main {
        scoped list = new ArrayList<int>;
        for i in 1..100000 {
            list.add <- i;
        }
        Console.log <- "$[list.size]:$[list.get <- 0]:$[list.get <- 99999]";
    }
}
)kn", "HeavyGrowApp::main", {"100000:1:100000"});

    t.expectVmOutput("220. Util: Java-style collection constructors, Arrays.copy/sortInt & bulk ops (0 leaks)", R"kn(
import kinet.util.*;

*no-gc
class JavaCollectionsApp {
    main {
        scoped list = new ArrayList<int> <- 64;
        for i in 1..6 { list.add <- i; }
        list.add <- 2;
        removed: bool = list.remove <- 4;
        evensRemoved: int = list.removeIf <- ([x] => x % 2 == 0);
        scoped copyList = new ArrayList<int> <- list;
        copyList.ensureCapacity <- 128;
        capAfterEnsure: int = copyList.capacity;
        copyList.trimToSize;
        capAfterTrim: int = copyList.capacity;

        arr: int[] = copyList.toArray;
        Arrays.sortInt <- arr;
        Console.log <- "$[removed]:$[evensRemoved]:$[copyList.size]:$[capAfterEnsure]:$[capAfterTrim]:$[arr[0]],$[arr[1]],$[arr[2]]";

        scoped dq = new ArrayDeque<int> <- 16;
        dq.addLast <- 10;
        dq.addFirst <- 5;
        dq.addLast <- 20;
        p1: int? = dq.pollFirst;
        p2: int? = dq.pollLast;
        Console.log <- "$[p1 ?? -1]:$[p2 ?? -1]:$[dq.size]";

        scoped set = new HashSet<int> <- 32;
        set.addAll <- copyList;
        Console.log <- "$[set.containsAll <- copyList]:$[set.size]";

        scoped map = new HashMap<string, int> <- 32;
        map.put <- "a", 1;
        prev: int? = map.putIfAbsent <- "a", 99;
        repOk: bool = map.replace <- "a", 42;
        scoped ks = fun map.keys;
        Console.log <- "$[prev ?? -1]:$[repOk]:$[map.getOrDefault <- "a", 0]:$[ks.size]";

        scoped st = new Stack<int> <- 16;
        st.push <- 100;
        st.push <- 200;
        Console.log <- "$[st.search <- 100]:$[st.search <- 200]";
    }
}
)kn", "JavaCollectionsApp::main", {
        "true:3:3:128:3:1,3,5",
        "5:20:1",
        "true:3",
        "1:true:42:1",
        "2:1"
    });

    // 221. VM: custom toString (virtual) and null printing in Console.log / interpolation (0 leaks)
    t.expectVmOutput("221. VM: custom toString (virtual) and null printing (0 leaks)", R"kn(
*no-gc
class Person {
    public field name: string;
    constructor {
        -arg n: string;
        name = n;
    }
    public toString (string) {
        return "Person(" + name + ")";
    }
}

*no-gc
class Worker {
    parent this public Person;
    constructor {
        -arg n: string;
        construct Person <- n;
    }
    public override toString (string) {
        return "Worker(" + name + ")";
    }
}

*no-gc
class ToStringApp {
    main {
        Console.log <- null;
        empty: Person? = null;
        Console.log <- empty;
        p: Person = new Person <- "Alex";
        Console.log <- p;
        w: Person = new Worker <- "Bob";
        Console.log <- w;
        Console.log <- "$[p], $[empty]";
    }
}
)kn", "ToStringApp::main", {
        "null",
        "null",
        "Person(Alex)",
        "Worker(Bob)",
        "Person(Alex), null"
    });

    {
        bool pkgOk = true;
        const std::filesystem::path fakeRoot = std::filesystem::current_path();
        const auto s1 = parsePackageSpec("github:kinet-lang/http@v1.0.0", fakeRoot, {});
        if (!s1.isRemote || s1.gitUrl != "https://github.com/kinet-lang/http.git" || s1.ref != "v1.0.0") pkgOk = false;

        const auto s2 = parsePackageSpec("gh:org/mono/packages/ui#main", fakeRoot, {});
        if (!s2.isRemote || s2.gitUrl != "https://github.com/org/mono.git" || s2.subpath != "packages/ui" || s2.ref != "main") pkgOk = false;

        const auto s3 = parsePackageSpec("https://github.com/user/lib", fakeRoot, {});
        if (!s3.isRemote || s3.gitUrl != "https://github.com/user/lib.git" || !s3.ref.empty()) pkgOk = false;

        const auto s4 = parsePackageSpec("mathx@v2", fakeRoot, {"github:myorg"});
        if (!s4.isRemote || s4.gitUrl != "https://github.com/myorg/mathx.git" || s4.ref != "v2") pkgOk = false;

        const auto s5 = parsePackageSpec("libs/nonexistent_local", fakeRoot, {});
        if (s5.isRemote) pkgOk = false;

        const std::string propsSrc = R"kn(
props P {
    prop repositories { link -arg list: string[]; list = ["github:myorg", "https://github.com"]; }
    prop plugins { link -arg list: string[]; list = ["gh:myorg/fw@v1"]; }
    prop depends { link -arg list: string[]; list = ["mathx"]; }
}
)kn";
        Lexer pLex(propsSrc, 0);
        auto pLexRes = pLex.tokenize();
        Parser pParser(pLexRes.tokens, propsSrc);
        auto pProg = pParser.parseProgram();
        const ProjectProps parsed = TypeChecker::parseProps({&pProg});
        if (parsed.repositories.size() != 2 || parsed.plugins.size() != 1 || parsed.depends.size() != 1) pkgOk = false;

        t.expectBool("package_fetcher_and_repositories_props", pkgOk);
    }

    t.expectVmOutput("222. MarkProcessor: dynamic addMark (classOf & Mark instance with args) triggers other processors (0 leaks)", R"kn(
import kinet.core.Console;
import kinet.core.CompileTargets.*;
import kinet.core.Marks.*;

*applicate <- Application.CLASS
public mark TagMark {
    field label: string = "default";
    field code: int = 0;
}

public mark-processor TagMarkProcessor {
    compileExecute {
        -arg m: TagMark;
        -arg cls: CompileClass;
        lbl: string = m.label;
        cd: int = m.code;
        mb: CompileMethodBuilder = cls.methodBuilder;
        mb.setName <- "getTagInfo";
        mb.setReturnType <- classOf(string);
        mb.body <- ([method] => {
            return lbl + ":" + cd;
        });
        mb.build.register;
    }
}

*applicate <- Application.CLASS
public mark AutoTagged {
}

public mark-processor AutoTaggedProcessor {
    compileExecute {
        -arg m: AutoTagged;
        -arg cls: CompileClass;

        mb: CompileMethodBuilder = cls.methodBuilder;
        mb.setName <- "computeNoGc";
        mb.setReturnType <- classOf(int);
        mb.addMark <- classOf(NoGc);
        mb.body <- ([method] => {
            return 42;
        });
        mb.build.register;

        tm: TagMark = new TagMark <- "auto", 77;
        cls.addMark <- tm;
    }
}

*auto-tagged
class TaggedApp {
    main {
        app: TaggedApp = new TaggedApp;
        Console.log <- app.computeNoGc;
        Console.log <- app.getTagInfo;
    }
}
)kn", "TaggedApp::main", {
        "42",
        "auto:77"
    });

    t.expectVmOutput("223. DB: SQLite Connection, PreparedStatement, ResultSet & RAII Transaction (0 leaks)", R"kn(
import kinet.core.Console;
import kinet.db.*;

*no-gc
class DbApp {
    main {
        conn: Connection~ = Database.openSqlite <- ":memory:";
        conn.suppress;
        ex1: int~ = conn.execute <- "CREATE TABLE users (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, score REAL, active INTEGER, note TEXT);";
        ex1.suppress;

        stmt: PreparedStatement~ = conn.prepare <- "INSERT INTO users (name, score, active, note) VALUES (?, ?, ?, ?);";
        stmt.suppress;
        stmt.bindString <- 1, "Alice";
        stmt.bindDouble <- 2, 9.5;
        stmt.bindBool <- 3, true;
        stmt.bindNull <- 4;
        u1: int~ = stmt.executeUpdate;
        u1.suppress;

        stmt.clearBindings;
        stmt.bindString <- 1, "Bob";
        stmt.bindDouble <- 2, 7.25;
        stmt.bindBool <- 3, false;
        stmt.bindString <- 4, "admin";
        u2: int~ = stmt.executeUpdate;
        u2.suppress;

        tx: Transaction~ = conn.beginTransaction;
        tx.suppress;
        ex2: int~ = conn.execute <- "INSERT INTO users (name, score, active, note) VALUES ('Ghost', 1.0, 0, 'rolled_back');";
        ex2.suppress;
        rb: bool~ = tx.rollback;
        rb.suppress;

        tx2: Transaction~ = conn.beginTransaction;
        tx2.suppress;
        ex3: int~ = conn.execute <- "INSERT INTO users (name, score, active, note) VALUES ('Charlie', 8.0, 1, 'ok');";
        ex3.suppress;
        cm: bool~ = tx2.commit;
        cm.suppress;

        rs: ResultSet~ = conn.query <- "SELECT id, name, score, active, note FROM users ORDER BY id;";
        rs.suppress;
        while rs.next do {
            n: string = rs.getString <- "name";
            sc: double = rs.getDouble <- "score";
            act: bool = rs.getBool <- 3;
            isN: bool = rs.isNull <- "note";
            Console.log <- "$[n] score=$[sc] active=$[act] nullNote=$[isN]";
        }

        cfg: DbConfig = new DbConfig;
        cfg.host = "127.0.0.1";
        cfg.port = 59999;
        cfg.user = "kinet";
        cfg.password = "secret";
        cfg.database = "app_db";
        myConn: Connection~ = Database.openMysql <- cfg;
        if myConn.hasException {
            myConn.suppress;
            Console.log <- "mysqlErr=true";
        }
    }
}
)kn", "DbApp::main", {
        "Alice score=9.5 active=true nullNote=true",
        "Bob score=7.25 active=false nullNote=false",
        "Charlie score=8 active=true nullNote=false",
        "mysqlErr=true"
    });

    t.expectVmOutput("224. Frame/Copy sugar: new Frame { ... }, copy expr { ... }, and semicolon frame algebra (0 leaks)", R"kn(
import kinet.core.Console;

*no-gc
frame Point3D {
    field x: int = 0;
    field y: int = 0;
    field z: int = 0;
    field label: string = "origin";
}

*no-gc
frame Point2D = Point3D - z - label;

*no-gc
class SugarApp {
    main {
        p1: Point3D = new Point3D { x = 10, y = 20, label = "A" };
        p2: Point3D = copy p1 { x = 99, label = "B" };
        p3: Point2D = new Point2D { x = 3, y = 4 };
        flag: bool = true;
        if copy flag {
            Console.log <- "$[p1.x],$[p1.y],$[p1.label]";
            Console.log <- "$[p2.x],$[p2.y],$[p2.label]";
            Console.log <- "$[p3.x],$[p3.y]";
        }
    }
}
)kn", "SugarApp::main", {
        "10,20,A",
        "99,20,B",
        "3,4"
    });

    t.expectVmOutput("225. VM: nullable <-> not-null casts and member access on T!", R"kn(
*no-gc
class Box {
    public field x: int = 42;
}

*no-gc
class CastApp {
    main {
        a: int? = 5 as int?;
        b: int = a as int;
        c: int! = a as int!;
        d: int? = c as int?;

        e: Box? = (new Box) as Box?;
        f: Box = e as Box;
        g: Box! = e as Box!;
        h: Box? = g as Box?;

        s1: string = "ok";
        s2: string? = s1 as string?;
        s3: string = s2 as string;
        s4: string! = s2 as string!;

        hasD: bool = d as int;
        hasNull: bool = (null as int?) as int;
        Console.log <- "$[b]:$[c]:$[f.x]:$[g.x]:$[s3]:$[s4]:$[hasD]:$[hasNull]";
    }
}
)kn", "CastApp::main", {"5:5:42:42:ok:ok:true:false"});

    t.expectParseError("226. Parse: old import pkg.File#Type without '!' is rejected", R"kn(
import kinet.util.Json#Json;
class App { main {} }
)kn");

    {
        const std::string propsSrc = R"kn(
props P {
    prop targetMode { return "JIT"; }
    prop checkInfiniteLoops { return false; }
    prop maxStructuresPerFile { return 3; }
}
)kn";
        Lexer pLex(propsSrc, 0);
        const auto pLexRes = pLex.tokenize();
        Parser pParser(pLexRes.tokens, propsSrc);
        const Program pProg = pParser.parseProgram();
        const ProjectProps parsed = TypeChecker::parseProps({&pProg});
        t.expectBool("227. Props: return/var-decl/string targetMode extraction",
                     parsed.targetMode == TargetMode::JIT &&
                     parsed.checkInfiniteLoops == false &&
                     parsed.maxStructuresPerFile == 3);
    }

    t.expectVmOutputMulti("228. VM Multi-file: import a.b.* (non-recursive) vs import a.b.*.* (recursive)", {
        R"kn(
namespace app.pkg;
*no-gc
public class Top { public field v: int = 10; }
)kn",
        R"kn(
namespace app.pkg.sub;
*no-gc
public class Nested { public field v: int = 32; }
)kn",
        R"kn(
namespace app.main;
import app.pkg.*.*;

*no-gc
class App {
    main {
        t: Top = new Top;
        n: Nested = new Nested;
        Console.log <- t.v + n.v;
    }
}
)kn"
    }, "App::main", {"42"});

    t.expectSemaMulti("229. Imports: non-recursive import a.b.* does not pull a.b.sub", {
        R"kn(
namespace app.pkg;
public class Top {}
)kn",
        R"kn(
namespace app.pkg.sub;
public class Nested {}
)kn",
        R"kn(
namespace app.main;
import app.pkg.*;

class App {
    main { n: Nested = new Nested; }
}
)kn"
    }, true);

    t.expectVmOutput("230. VM: Java-like string utility methods (trim/strip/case/blank/contains/replace/repeat/split)", R"kn(
*no-gc
class StringUtilsApp {
    main {
        s: string = "  Hello, Kinet World!  ";
        tr: string = s.trim;
        st: string = s.strip;
        lo: string = tr.toLowerCase;
        up: string = tr.toUpperCase;
        hasKinet: bool = tr.contains <- "Kinet";
        lastO: int = tr.lastIndexOf <- "o";
        eqIgn: bool = "hello".equalsIgnoreCase <- "HELLO";
        rep: string = tr.replace <- "World", "Lang";
        rpt: string = "ab".repeat <- 3;
        emp: bool = "".isEmpty;
        blk: bool = "   \t ".isBlank;
        parts: string[] = "a,b,c".split <- ",";
        Console.log <- "$[tr]|$[st]|$[lo]|$[up]|$[hasKinet]|$[lastO]|$[eqIgn]|$[rep]|$[rpt]|$[emp]|$[blk]|$[parts.len]|$[parts[1]]";
    }
}
)kn", "StringUtilsApp::main", {
        "Hello, Kinet World!|Hello, Kinet World!|hello, kinet world!|HELLO, KINET WORLD!|true|14|true|Hello, Kinet Lang!|ababab|true|true|3|b"
    });

    t.expectSema("231. Sema: T! rejects plain T and T?", R"kn(
class NullStrictApp {
    takeStrict { -arg s: string!; }
    main {
        plain: string = "hi";
        takeStrict <- plain;
    }
}
)kn", true);

    t.expectSema("232. Sema: List<string!> rejects List<string?> and List<string>", R"kn(
import kinet.util.*;
class GenericStrictApp {
    takeStrict { -arg list: List<string!>; }
    main {
        l: List<string> = new ArrayList<string>;
        takeStrict <- l;
    }
}
)kn", true);

    t.expectVmOutput("233. VM: 3-tier nullability (T? <- T/T!, T <- T?/T!), null-check narrowing to T!, and List<string?> variance", R"kn(
import kinet.util.*;
*no-gc
class NullPolymorphismApp {
    takeNullable (string) { -arg s: string?; return s ?? "nil"; }
    takePlain (string) { -arg s: string; return s; }
    takeStrict (string) { -arg s: string!; return s as string; }

    sumList (int) {
        -arg list: List<string?>;
        return list.size;
    }

    earlyNarrow (string) {
        -arg s: string?;
        if s == null { return "empty"; }
        return takeStrict <- s;
    }

    main {
        sNull: string? = "a";
        sPlain: string = "b";
        sStrict: string! = "c" as string!;

        r1: string = takeNullable <- sPlain;
        r2: string = takeNullable <- sStrict;
        r3: string = takePlain <- sNull;
        r4: string = takePlain <- sStrict;
        r5: string = earlyNarrow <- sNull;

        if sNull != null {
            r6: string = takeStrict <- sNull;
            Console.log <- "$[r1]:$[r2]:$[r3]:$[r4]:$[r5]:$[r6]";
        }

        lPlain: ArrayList<string> = new ArrayList<string>;
        lPlain.add <- "x";
        lStrict: ArrayList<string!> = new ArrayList<string!>;
        lStrict.add <- ("y" as string!);
        lStrict.add <- ("z" as string!);
        Console.log <- "$[sumList <- lPlain]:$[sumList <- lStrict]";
    }
}
)kn", "NullPolymorphismApp::main", {"b:c:a:c:a:a", "1:2"});

    {
        const std::string src = R"kn(
*no-gc
class UncheckedCastWarnApp {
    takeStrict { -arg s: string!; }
    main {
        s: string? = "ok";
        x: string! = s as string!;
        takeStrict <- s;
        takeStrict <- x;
    }
}
)kn";
        Lexer lex(src, 0);
        const auto lexRes = lex.tokenize();
        Parser parser(lexRes.tokens, src);
        const Program prog = parser.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);
        TypeChecker tc(true);
        attachNativeMarkProcessors(tc);
        const SemaContext sema = tc.analyze(progs);
        bool hasUncheckedWarn = false;
        for (const auto& w : sema.diagnostics) {
            if (w.isWarning && w.message.find("Unchecked cast from nullable") != std::string::npos) {
                hasUncheckedWarn = true;
                break;
            }
        }
        t.expectBool("234. Sema: unchecked `s as T!` warns and auto-narrows `s` to `T!` in block",
                     !sema.hasErrors() && hasUncheckedWarn);
    }

    t.expectVmOutput("235. VM: *all-args-constructor and *debug stdlib processors", R"kn(
*no-gc
*all-args-constructor
*debug
class PersonDto {
    public field name: string = "";
    public field age: int = 0;

    *debug
    public info (string) {
        return "$[name]:$[age]";
    }
}

*no-gc
class ProcDemoApp {
    main {
        p: PersonDto = new PersonDto <- "Alice", 28;
        Console.log <- p.info;
    }
}
)kn", "ProcDemoApp::main", {
        "[DEBUG] type PersonDto (fields=2, methods=2)",
        "[DEBUG] method PersonDto::info -> string",
        "Alice:28"
    });

    t.expectSema("236. Sema: capturing scoped variable in lambda without explicit copy is rejected", R"kn(
import kinet.util.*;

class Item {
    public field v: int = 42;
}

class App {
    main {
        scoped it: Item = new Item;
        sup: Supplier<Item> = ([] => it);
        Console.log <- sup.get.v;
    }
}
)kn", "Cannot capture 'scoped' variable 'it' in lambda without explicit 'copy'");

    t.expectVmOutput("237. VM: capturing scoped/manual variable in lambda with explicit copy avoids UAF (0 leaks)", R"kn(
import kinet.util.*;

class Item {
    public field v: int = 0;
}

class App {
    class-manage makeSupplier (Supplier<Item>) {
        scoped it: Item = new Item { v = 99 };
        return ([] => copy it);
    }

    main {
        sup: Supplier<Item> = App.makeSupplier;
        Console.log <- sup.get.v;
    }
}
)kn", "App::main", {"99"});

    t.expectSema("238. Sema: outer while true with inner loop^1.break rejected as infinite loop", R"kn(
class App {
    main {
        while true do {
            while true do {
                loop^1.break;
            }
        }
    }
}
)kn", "Infinite loop detected: condition is never modified and loop has no 'break' or 'return'");

    t.expectSema("239. Sema: while true with dead if false { break; } rejected as infinite loop", R"kn(
class App {
    main {
        while true do {
            if false {
                break;
            }
        }
    }
}
)kn", "Infinite loop detected: condition is never modified and loop has no 'break' or 'return'");

    t.expectVmOutput("240. VM: outer while true with inner loop^0.break exits cleanly", R"kn(
class App {
    main {
        while true do {
            while true do {
                loop^0.break;
            }
        }
        Console.log <- "done";
    }
}
)kn", "App::main", {"done"});

    t.expectVmOutput("241. VM: TupleExpr, shorthand tuple syntax, and Tuple/Union nullability variance", R"kn(
class App {
    private cortTest (int, double) {
        -arg val: (string, double);
        return val[0].len, val[1] * 2.0;
    }

    private takeUnion (int || string) {
        -arg u: (int || string);
        return u;
    }

    main {
        cort1: string, double = "test_line", 1.0;
        cort2 = "abc", 2.5;
        r1 = cortTest <- cort1;
        r2 = cortTest <- cort2;
        Console.log <- r1[0] + ":" + r1[1];
        Console.log <- r2[0] + ":" + r2[1];

        strictT: (int!, double) = (5 as int!, 3.0);
        plainT: (int, double) = strictT;
        optT: (int?, double) = plainT;
        Console.log <- plainT[0] + ":" + optT[1];

        uStrict: (int! || string!) = (7 as int!);
        uRes = takeUnion <- uStrict;
        when uRes {
            as int n => Console.log <- "u=" + n;
            as string s => Console.log <- s;
        }
    }
}
)kn", "App::main", {"9:2", "3:5", "5:3", "u=7"});

    t.expectVmOutput("242. VM: Method-level generics with inference and explicit type args", R"kn(
class Helper {
    public identity<T> (T) {
        -arg x: T;
        return x;
    }

    public makePair<A, B> (A, B) {
        -arg a: A;
        -arg b: B;
        return a, b;
    }
}

class App {
    main {
        h: Helper = new Helper;
        n = h.identity <- 42;
        s = h.identity<string> <- "hello";
        p = h.makePair <- "age", 18;
        Console.log <- n + ":" + s + ":" + p[0] + "=" + p[1];
    }
}
)kn", "App::main", {"42:hello:age=18"});

    t.expectVmOutput("243. VM: Inferred field type with *getter and overloaded compound assignment (+=)", R"kn(
class Vec {
    *getter
    field val = 1;

    operator+ (Vec) {
        -arg other: Vec;
        res = new Vec;
        res.val = this.val + other.val;
        return res;
    }
}

class App {
    main {
        a = new Vec;
        b = new Vec;
        c = a + b;
        c += b;
        Console.log <- c.getVal;
    }
}
)kn", "App::main", {"3"});

    t.expectVmOutput("244. VM: lazy variable wraps non-lazy call into Lazy<T> with invoke & suppress", R"kn(
class App {
    class-manage field calls: int = 0;

    class-manage compute (int) {
        -arg x: int;
        App.calls = App.calls + 1;
        return x * 10;
    }

    main {
        lazy v = App.compute <- 5;
        Console.log <- App.calls;
        Console.log <- v.invoke;
        Console.log <- v.invoke;
        Console.log <- App.calls;
        v.suppress;
        Console.log <- v.invoke;
        Console.log <- App.calls;
    }
}
)kn", "App::main", {"0", "50", "50", "1", "50", "2"});

    t.expectVmOutput("245. VM: when tuple pattern destructuring and binding with union element", R"kn(
class CortCheck {
    classify2 (int) {
        -arg cort: (string, int || bool);
        ret: int = when cort {
            (str, 0) {
                Console.log <- str;
                that 0;
            };
            (str, false) {
                Console.log <- str;
                that 1;
            };
            (str, as int num) {
                Console.log <- str + ":" + num;
                that 2;
            };
            (str, flag as bool) {
                Console.log <- str + ":" + flag;
                that 3;
            };
            other {
                that -1;
            };
        };
        return ret;
    }

    main {
        Console.log <- classify2 <- ("a", 0);
        Console.log <- classify2 <- ("b", false);
        Console.log <- classify2 <- ("c", 42);
        Console.log <- classify2 <- ("d", true);
    }
}
)kn", "CortCheck::main", {"a", "0", "b", "1", "c:42", "2", "d:true", "3"});

    t.expectVmOutput("246. VM: Return-type method overloading selects matching expected type", R"kn(
class OverloadingTest {
    main {
        test: int = check;
        d: double = check;
        Console.log <- test + ":" + d;
    }

    private check (double) {
        return 1.5;
    }

    private check (int) {
        return 7;
    }
}
)kn", "OverloadingTest::main", {"7:1.5"});

    t.expectVmOutput("247. VM: fun obj.method disambiguates method over same-named private field", R"kn(
class Holder {
    private field items: int = 2;

    public items (int) {
        return this.items + 100;
    }
}

class DisambigTest {
    main {
        h: Holder = new Holder;
        a: int = fun h.items;
        b: int = h.items;
        Console.log <- a + ":" + b;
    }
}
)kn", "DisambigTest::main", {"102:102"});

    t.expectVmOutput("248. VM: extern \"C\" with lock string constant field", R"kn(
class NativeExtConst {
    private class-manage lock field LIBC: string = "";
    public class-manage extern "C" LIBC abs (int) { -arg x: int; }

    main {
        Console.log <- (abs <- -77);
    }
}
)kn", "NativeExtConst::main", {"77"});

    t.expectVmOutput("249. VM: Mutable local variable captured across multiple lambdas shares state", R"kn(
class CaptureTest {
    main {
        count: int = 0;
        msg: string = "a";
        inc: Action = ([] => {
            count = count + 1;
            msg += "b";
        });
        add10: Action = ([] => {
            count += 10;
        });
        reset: Action = ([] => {
            count = 0;
        });
        inc.run;
        inc.run;
        add10.run;
        Console.log <- "$[count]:$[msg]";
        reset.run;
        inc.run;
        Console.log <- count;
    }
}
)kn", "CaptureTest::main", {"12:abb", "1"});

    t.expectVmOutput("250. VM: scoped cl = new SafeClass allocates directly as Owned (0 GC allocations, 0 leaks)", R"kn(
class SafeBox {
    public field v: int = 42;
}

class DirectScopedTest {
    main {
        scoped b = new SafeBox;
        scoped b2: SafeBox = new SafeBox;
        Console.log <- b.v + b2.v;
    }
}
)kn", "DirectScopedTest::main", {"84"});

    {
        const std::string extPropsSrc = R"kn(
props P {
    prop name { return "kinet-ui"; }
    prop version { return "1.2.3"; }
    prop kinetVersion { return "1.4.0"; }
    prop kind { return ProjectKind.Library; }
    prop optLevel { return 3; }
    prop gcThreshold { return 256; }
    prop noGcLint { return false; }
    prop resources { return ["styles", "assets/icon.png"]; }
    prop nativeLibs { return "build/libkinet_qt.so"; }
}
)kn";
        Lexer eLex(extPropsSrc, 0);
        const auto eLexRes = eLex.tokenize();
        Parser eParser(eLexRes.tokens, extPropsSrc);
        const Program eProg = eParser.parseProgram();
        const ProjectProps ep = TypeChecker::parseProps({&eProg});
        t.expectBool("251. Props: extended props.kn fields (name, version, kind, resources, nativeLibs, optLevel, gcThreshold, noGcLint)",
                     ep.name == "kinet-ui" &&
                     ep.version == "1.2.3" &&
                     ep.kinetVersion == "1.4.0" &&
                     ep.kind == ProjectKind::Library &&
                     ep.optLevel == 3 &&
                     ep.gcThreshold == 256 &&
                     ep.noGcLint == false &&
                     ep.resources.size() == 2 &&
                     ep.nativeLibs.size() == 1 &&
                     ep.nativeLibs[0] == "build/libkinet_qt.so");
    }

    {
        setenv("KINET_OFFLINE", "1", 1);
        const PackageSpec trustedSpec = parsePackageSpec("ProGiple/KinetUI@1.0.0", {}, {});
        const PackageSpec untrustedSpec = parsePackageSpec("github:SomeoneElse/UntrustedLib@1.0.0", {}, {});
        const PackageSpec allowedSpec = parsePackageSpec("SomeoneElse/AllowedLib@1.0.0", {}, {"https://github.com/SomeoneElse"});
        t.expectBool("252. PackageFetcher: trusted ProGiple/* resolves without repositories; untrusted requires explicit repository",
                     trustedSpec.isRemote && !trustedSpec.isUntrusted &&
                     untrustedSpec.isRemote && untrustedSpec.isUntrusted &&
                     allowedSpec.isRemote && !allowedSpec.isUntrusted);
        unsetenv("KINET_OFFLINE");
    }

    {
        const std::string appSrc = R"kn(
class KarHello {
    main {
        Console.log <- "hello-from-kar";
    }
}
)kn";
        Lexer kLex(appSrc, 0);
        const auto kLexRes = kLex.tokenize();
        Parser kParser(kLexRes.tokens, appSrc);
        const Program kProg = kParser.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&kProg);
        TypeChecker tc;
        attachNativeMarkProcessors(tc);
        const SemaContext sema = tc.analyze(progs);
        Compiler comp;
        const CompileResult cr = comp.compile(progs, sema);

        KarArchive arch;
        arch.addTextEntry("META-INF/manifest.json", "{\n  \"name\": \"kar-hello\",\n  \"entry\": \"KarHello::main\"\n}\n");
        arch.addTextEntry("sources/KarHello.kn", appSrc);
        arch.addTextEntry("resources/theme.qss", "QWidget { color: #fff; }");
        arch.addEntry("classes.kbc", KbcSerializer::serialize(cr.module));

        const std::filesystem::path tmpKar = std::filesystem::temp_directory_path() / "kinet_test_253.kar";
        std::string wErr;
        const bool wrote = arch.writeToFile(tmpKar, &wErr);
        std::string rErr;
        const auto readBack = KarArchive::readFromFile(tmpKar, &rErr);
        bool ranOk = false;
        if (wrote && readBack) {
            if (const KarEntry* ke = readBack->findEntry("classes.kbc")) {
                if (auto modOpt = KbcSerializer::deserialize(ke->data)) {
                    VirtualMachine vm;
                    const VmResult vr = vm.execute(*modOpt, "KarHello::main");
                    ranOk = vr.ok && vr.output.size() == 1 && vr.output[0] == "hello-from-kar";
                }
            }
        }
        std::error_code ec;
        std::filesystem::remove(tmpKar, ec);
        t.expectBool("253. KarArchive: pack/read KAR1 archive (manifest, classes.kbc, sources, resources) & execute .kbc from .kar",
                     wrote && readBack && readBack->findEntry("resources/theme.qss") != nullptr && ranOk);
    }

    t.expectVmOutput("254. Util: EventBus & EventManager priorities, cancellation, once, tags (0 leaks)", R"kn(
import kinet.util.*;

class ClickEvent {
    contract this public CancellableEvent;
    public field id: string = "click";
    public field timestamp: long = 100L;
    public field cancelled: bool = false;
    public field log: string = "";

    public override isCancelled (bool) { return cancelled; }
    public override setCancelled {
        -arg value: bool;
        cancelled = value;
    }
}

class ClickListener {
    contract this public EventListener;
    public override handle {
        link -arg event: Event;
        if event as ClickEvent ce {
            ce.log = ce.log + "obj;";
        }
    }
}

class EventsApp {
    main {
        scoped bus = new EventBus;
        bus.on <- classOf(ClickEvent), ([e] => {
            if e as ClickEvent ce {
                ce.log = ce.log + "high-cancel;";
                ce.cancelled = true;
            }
        }), EventPriority.HIGH;
        bus.on <- classOf(ClickEvent), ([e] => {
            if e as ClickEvent ce { ce.log = ce.log + "low;"; }
        }), EventPriority.LOW;
        bus.on <- classOf(ClickEvent), ([e] => {
            if e as ClickEvent ce { ce.log = ce.log + "skipped;"; }
        }), EventPriority.HIGHEST;
        bus.on <- classOf(ClickEvent), ([e] => {
            if e as ClickEvent ce { ce.log = ce.log + "monitor;"; }
        }), EventPriority.MONITOR, true, "modA";

        ev: ClickEvent = new ClickEvent;
        ok1: bool = bus.dispatch <- classOf(ClickEvent), ev;
        Console.log <- "$[ok1]:$[ev.log]";

        bus.unregisterByTag <- "modA";
        Console.log <- bus.listenerCount <- classOf(ClickEvent);

        EventManager.once <- classOf(ClickEvent), ([e] => {
            if e as ClickEvent ce { ce.log = ce.log + "once;"; }
        });
        EventManager.register <- classOf(ClickEvent), new ClickListener;
        ev2: ClickEvent = new ClickEvent;
        EventManager.fire <- classOf(ClickEvent), ev2;
        EventManager.fire <- classOf(ClickEvent), ev2;
        Console.log <- ev2.log;
        EventManager.clear;
    }
}
)kn", "EventsApp::main", {
        "false:low;high-cancel;monitor;",
        "3",
        "once;obj;obj;"
    });

    t.expectVmOutput("255. VM: diamond <> subtype inference (List/Map) + cascade ..", R"kn(
import kinet.util.*;

*no-gc
class Box<T> {
    public field value: T;
    constructor { -arg v: T; value = v; }
}

class DiamondApp {
    main {
        list: List<int> = new ArrayList<>
            ..add <- 10
            ..add <- 20
            ..add <- 30;
        map: Map<string, int> = new HashMap<>
            ..put <- "k1", 7
            ..put <- "k2", 9;
        box: Box<string> = new Box<> <- "ok";
        Console.log <- "$[list.size]:$[list.get <- 1]:$[map.get <- "k2"]:$[box.value]";
    }
}
)kn", "DiamondApp::main", {
        "3:20:9:ok"
    });

    t.expectVmOutput("256. VM: target-typed new <- args, new { ... }, return new, call arg", R"kn(
*no-gc
class PairBox {
    public field a: int = 0;
    public field b: int = 0;
    constructor {}
    constructor { -arg x: int; -arg y: int; a = x; b = y; }
    public sum (int) { return a + b; }
}

class TargetNewApp {
    makeBox (PairBox) {
        return new <- 4, 5;
    }

    takeSum (int) {
        -arg p: PairBox;
        return p.sum;
    }

    main {
        p1: PairBox = new <- 10, 20;
        p2: PairBox = new { a = 3, b = 7 };
        p3: PairBox = makeBox;
        s: int = takeSum <- (new <- 11, 22);
        Console.log <- "$[p1.sum]:$[p2.sum]:$[p3.sum]:$[s]";
    }
}
)kn", "TargetNewApp::main", {
        "30:10:9:33"
    });

    t.expectSema("257. Sema: bare new without expected type rejected", R"kn(
class NoCtx {
    main {
        x = new;
    }
}
)kn", true, "Cannot infer type for 'new'");

    t.expectSema("258. Sema: diamond <> without expected type rejected", R"kn(
class Box<T> {
    public field v: T;
}
class BadDiamond {
    main {
        x = new Box<>;
    }
}
)kn", true, "Cannot infer generic type arguments");

    t.expectSema("259. Sema: while true with call and no exit rejected", R"kn(
class InfCall {
    main {
        while true do {
            Console.log <- "spin";
        }
    }
}
)kn", true, "condition is always true");

    t.expectSema("260. Sema: unreachable mutation and break after proceed rejected", R"kn(
class InfProceed {
    main {
        x: int = 0;
        while x < 10 do {
            proceed;
            x++;
            break;
        }
    }
}
)kn", true, "never modified");

    t.expectSema("261. Sema: for i = 0, i < 10, i-- monotonic divergence rejected", R"kn(
class InfDiverge {
    main {
        for i: int = 0, i < 10, i-- {
        }
    }
}
)kn", true, "never progresses toward termination bound");

    t.expectSema("262. Sema: while x < 10 with self-canceling x += 0 rejected", R"kn(
class InfNoOp {
    main {
        x: int = 0;
        while x < 10 do {
            x += 0;
        }
    }
}
)kn", true, "never modified");

    t.expectSema("263. Sema: for i in 1..10 step 0 rejected", R"kn(
class InfStepZero {
    main {
        for i in 1..10 step 0 {
            Console.log <- i;
        }
    }
}
)kn", true, "step cannot be 0");

    t.expectSema("264. Sema: while running with unmutated non-captured local across call rejected", R"kn(
class InfLocalCall {
    main {
        running: bool = true;
        while running do {
            Console.log <- "tick";
        }
    }
}
)kn", true, "never modified");

    t.expectVmOutput("265. VM: valid loops with *allow-infinite, .throw, arena break, and link arg", R"kn(
*no-gc
class ValidLoops {
    bump {
        link -arg flag: bool;
        flag = false;
    }

    *allow-infinite
    runDaemon (int) {
        c: int = 0;
        while true do {
            c++;
            if c == 2 { return c; }
        }
        return 0;
    }

    main {
        flag: bool = true;
        while flag do {
            bump <- flag;
        }
        d: int = runDaemon;
        *allow-infinite
        while true do {
            if d == 2 { break; }
        }
        arena 64 {
            while true do {
                break;
            }
        }
        Console.log <- "ok:$[d]";
    }
}
)kn", "ValidLoops::main", {
        "ok:2"
    });

    {
        const auto lin = TargetSpec::parse("linux-x64");
        const auto mac = TargetSpec::parse("macos-arm64");
        const auto win = TargetSpec::parse("windows-x64");
        const auto andr = TargetSpec::parse("aarch64-linux-android24");
        const auto ios = TargetSpec::parse("ios-arm64");
        const auto iosSim = TargetSpec::parse("ios-sim-arm64");
        t.expectBool("266. TargetSpec: parse all 5 OSes (linux, macos, windows, android, ios + triples)",
                     lin && lin->os == TargetOS::Linux && lin->arch == TargetArch::X86_64 &&
                     mac && mac->os == TargetOS::MacOS && mac->arch == TargetArch::Arm64 &&
                     win && win->os == TargetOS::Windows && win->exeExt() == ".exe" &&
                     andr && andr->os == TargetOS::Android && andr->isMobile() &&
                     ios && ios->os == TargetOS::IOS && !ios->supportsJit() &&
                     iosSim && iosSim->llvmTriple().find("simulator") != std::string::npos);
    }

    {
        const std::string src = R"kn(
class AotPlat {
    main {
        Console.log <- 42;
    }
}
)kn";
        Lexer lex(src, 0);
        const auto lr = lex.tokenize();
        Parser parser(lr.tokens, src);
        const Program prog = parser.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);
        TypeChecker tc;
        attachNativeMarkProcessors(tc);
        const SemaContext sema = tc.analyze(progs);
        Compiler comp;
        const CompileResult cr = comp.compile(progs, sema);
        const std::string irAndroid = LlvmAotEmitter::emitLlvmIr(
            cr.module, "AotPlat::main", *TargetSpec::parse("android-arm64"));
        const std::string irIos = LlvmAotEmitter::emitLlvmIr(
            cr.module, "AotPlat::main", *TargetSpec::parse("ios-arm64"));
        t.expectBool("267. LlvmAotEmitter: emitLlvmIr emits target triple & datalayout for android-arm64 and ios-arm64",
                     irAndroid.find("aarch64-linux-android24") != std::string::npos &&
                     irAndroid.find("target datalayout = ") != std::string::npos &&
                     irIos.find("arm64-apple-ios15.0") != std::string::npos);
    }

    t.expectVmOutput("268. VM: Platform.os, osName, archName, pointerSize, isDesktop", R"kn(
*no-gc
class PlatCheck {
    main {
        Console.log <- "$[Platform.os.name]:$[Platform.osName]:$[Platform.archName]:$[Platform.pointerSize]:$[Platform.isDesktop]";
    }
}
)kn", "PlatCheck::main", {
        std::string("LINUX:linux:x64:8:true")
    });

    {
        const std::string condSrc = R"kn(
*no-gc
*target <- TargetOS.LINUX
class PlatformDriver {
    public kind (string) { return "linux-driver"; }
}

*no-gc
*target <- TargetOS.ANDROID
class PlatformDriver {
    public kind (string) { return "android-driver"; }
}

*no-gc
class DriverApp {
    main {
        scoped drv: PlatformDriver = new;
        Console.log <- drv.kind;
    }
}
)kn";
        Lexer lex(condSrc, 0);
        const auto lr = lex.tokenize();
        Parser parser(lr.tokens, condSrc);
        const Program prog = parser.parseProgram();
        std::vector<const Program*> progs = coreProgs;
        progs.push_back(&prog);

        TypeChecker tcLin;
        tcLin.setTarget(*TargetSpec::parse("linux-x64"));
        attachNativeMarkProcessors(tcLin);
        const SemaContext semaLin = tcLin.analyze(progs);
        Compiler compLin;
        const CompileResult crLin = compLin.compile(progs, semaLin);
        VirtualMachine vmLin;
        VmConfig cfgLin;
        cfgLin.target = *TargetSpec::parse("linux-x64");
        const VmResult resLin = vmLin.execute(crLin.module, "DriverApp::main", cfgLin);

        TypeChecker tcAnd;
        tcAnd.setTarget(*TargetSpec::parse("android-arm64"));
        attachNativeMarkProcessors(tcAnd);
        const SemaContext semaAnd = tcAnd.analyze(progs);
        Compiler compAnd;
        const CompileResult crAnd = compAnd.compile(progs, semaAnd);
        VirtualMachine vmAnd;
        VmConfig cfgAnd;
        cfgAnd.target = *TargetSpec::parse("android-arm64");
        const VmResult resAnd = vmAnd.execute(crAnd.module, "DriverApp::main", cfgAnd);

        t.expectBool("269. Sema+VM: *target conditional compilation coexists across Linux and Android",
                     !semaLin.hasErrors() && resLin.ok && resLin.output.size() == 1 && resLin.output[0] == "linux-driver" &&
                     !semaAnd.hasErrors() && resAnd.ok && resAnd.output.size() == 1 && resAnd.output[0] == "android-driver");
    }

    {
        const std::string pSrc = R"kn(
props CrossProps {
    prop target { return "android-arm64"; }
    prop targets { return ["linux-x64", "android-arm64", "ios-arm64"]; }
    prop sysroot { return "/opt/android-ndk/sysroot"; }
}
)kn";
        Lexer pLex(pSrc, 0);
        const auto pLr = pLex.tokenize();
        Parser pParser(pLr.tokens, pSrc);
        const Program pProg = pParser.parseProgram();
        const ProjectProps cp = TypeChecker::parseProps({&pProg});
        t.expectBool("270. Props: props.kn parses target, targets, and sysroot",
                     cp.target == "android-arm64" &&
                     cp.targets.size() == 3 &&
                     cp.sysroot == "/opt/android-ndk/sysroot");
    }

    auto readProjectSources = [](const std::string& projectName) -> std::vector<std::string> {
        const std::filesystem::path srcDir = std::filesystem::path("/home/progiple/KinetProjects") / projectName / "src";
        std::error_code ec;
        if (!std::filesystem::is_directory(srcDir, ec)) return {};
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(srcDir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".kn") {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
        std::vector<std::string> out;
        out.reserve(files.size());
        for (const auto& p : files) {
            std::ifstream in(p);
            std::ostringstream ss;
            ss << in.rdbuf();
            out.push_back(ss.str());
        }
        return out;
    };
    auto buildMulti = [](const std::vector<std::string>& pkgFiles, std::string_view appSrc) -> std::vector<std::string_view> {
        std::vector<std::string_view> views;
        views.reserve(pkgFiles.size() + 1);
        for (const auto& s : pkgFiles) views.push_back(s);
        views.push_back(appSrc);
        return views;
    };

    t.expectVmOutput("271. Stdlib: StringUtil", R"kn(
*no-gc
class StringUtilApp {
    main {
        Console.log <- (StringUtil.isNullOrEmpty <- null) as string;
        Console.log <- (StringUtil.isNullOrBlank <- "   ") as string;
        Console.log <- StringUtil.defaultIfEmpty <- "", "fallback";
        Console.log <- StringUtil.reverse <- "Kinet";
        Console.log <- StringUtil.padLeft <- "42", 5, "0";
        Console.log <- StringUtil.padRight <- "hi", 4, "!";
        Console.log <- StringUtil.truncate <- "HelloWorld", 6, "..";
        Console.log <- StringUtil.capitalize <- "kinet";
        Console.log <- StringUtil.camelToSnake <- "userFirstName";
        Console.log <- StringUtil.snakeToCamel <- "user_first_name";
        Console.log <- (StringUtil.countOccurrences <- "ababa", "aba") as string;
        Console.log <- StringUtil.removePrefix <- "pre_name", "pre_";
        Console.log <- StringUtil.removeSuffix <- "file.kn", ".kn";
        Console.log <- StringUtil.join <- ["a", "b", "c"], "-";
        Console.log <- StringUtil.substringBetween <- "[hello]", "[", "]";
        Console.log <- (StringUtil.isDigits <- "12345") as string;
        Console.log <- (StringUtil.isAlpha <- "Kinet") as string;
        Console.log <- (StringUtil.isAlphaNumeric <- "Kinet2026") as string;
    }
}
)kn", "StringUtilApp::main", {
        "true", "true", "fallback", "teniK", "00042", "hi!!",
        "Hell..", "Kinet", "user_first_name", "userFirstName",
        "1", "name", "file", "a-b-c", "hello", "true", "true", "true"
    });

    t.expectVmOutput("272. Stdlib: Crypto (SHA-1/256/512, HMAC, PBKDF2, bcrypt) + Base64", R"kn(
import kinet.crypto.Base64;
import kinet.crypto.Crypto;

*no-gc
class CryptoApp {
    main {
        b64: string = Base64.encode <- "Kinet!";
        Console.log <- b64;
        Console.log <- Base64.decode <- b64;
        u64: string = Base64.encodeUrl <- "a+b/c=";
        Console.log <- Base64.decodeUrl <- u64;
        Console.log <- Crypto.sha1 <- "abc";
        Console.log <- Crypto.sha256 <- "abc";
        s512: string = Crypto.sha512 <- "abc";
        Console.log <- (s512.len) as string;
        hm: string = Crypto.hmacSha256 <- "key", "The quick brown fox";
        Console.log <- (hm.len) as string;
        pb: string = Crypto.pbkdf2Sha256 <- "password", "salt", 1, 32;
        Console.log <- pb;
        bc: string = Crypto.bcryptHash <- "secret123", 4;
        Console.log <- (Crypto.bcryptVerify <- "secret123", bc) as string;
        Console.log <- (Crypto.bcryptVerify <- "wrong", bc) as string;
        Console.log <- (Crypto.constantTimeEquals <- "abc", "abc") as string;
        Console.log <- (Crypto.constantTimeEquals <- "abc", "abd") as string;
    }
}
)kn", "CryptoApp::main", {
        "S2luZXQh", "Kinet!", "a+b/c=",
        "a9993e364706816aba3e25717850c26c9cd0d89d",
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "128", "64",
        "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
        "true", "false", "true", "false"
    });

    t.expectVmOutput("273. Stdlib: Stream & ParallelStream", R"kn(
import kinet.util.ArrayList;
import kinet.util.HashSet;
import kinet.util.ParallelStream;
import kinet.util.Stream;

*no-gc
class StreamApp {
    main {
        scoped list: ArrayList<int> = new ArrayList<>;
        for i in 1..8 { list.add <- i; }
        scoped s1: Stream<int> = list.stream
            ..filter <- ([x] => x % 2 == 1)
            ..map <- ([x] => x * 10)
            ..skip <- 1
            ..limit <- 2;
        scoped res: ArrayList<int> = s1.toList;
        Console.log <- (res.size) as string;
        Console.log <- (res.get <- 0) as string;
        Console.log <- (res.get <- 1) as string;

        scoped s2: Stream<int> = list.stream;
        s2.filter <- ([x] => x <= 4);
        sum: int = s2.reduce <- 0, ([a, b] => a + b);
        Console.log <- sum as string;
        scoped s3: Stream<int> = list.stream;
        Console.log <- (s3.anyMatch <- ([x] => x == 5)) as string;
        scoped s4: Stream<int> = list.stream;
        Console.log <- (s4.allMatch <- ([x] => x < 10)) as string;
        scoped s5: Stream<int> = list.stream;
        Console.log <- (s5.noneMatch <- ([x] => x > 10)) as string;

        scoped big: ArrayList<int> = new ArrayList<>;
        for i in 1..32 { big.add <- i; }
        scoped ps: ParallelStream<int> = big.parallelStream
            ..filter <- ([x] => x % 2 == 0)
            ..map <- ([x] => x / 2);
        pSum: int = ps.reduce <- 0, ([a, b] => a + b);
        Console.log <- pSum as string;
    }
}
)kn", "StreamApp::main", {
        "2", "30", "50", "10", "true", "true", "true", "136"
    });

    t.expectVmOutput("274. Stdlib: LiveStream & ParallelLiveStream eager stage-fusing trace", R"kn(
import kinet.util.ArrayList;
import kinet.util.LiveStream;
import kinet.util.ParallelLiveStream;

*no-gc
class LiveStreamApp {
    main {
        scoped list: ArrayList<int> = new ArrayList<>;
        list.add <- 1;
        list.add <- 2;
        list.add <- 3;
        trace: string = "";

        scoped s: LiveStream<int> = list.liveStream
            ..map <- ([x] => {
                trace += "F(" + (x as string) + ");";
                return x + 1;
            })
            ..map <- ([x] => {
                trace += "F2(" + (x as string) + ");";
                return x * 10;
            });
        Console.log <- "after_maps:" + trace;

        s.filter <- ([x] => {
            trace += "P(" + (x as string) + ");";
            return x >= 30;
        });
        Console.log <- "after_filter1:" + trace;

        s.map <- ([x] => {
            trace += "F3(" + (x as string) + ");";
            return x + 5;
        });
        Console.log <- "after_map3:" + trace;

        s.filter <- ([x] => {
            trace += "P2(" + (x as string) + ");";
            return x > 35;
        });
        Console.log <- "after_filter2:" + trace;

        scoped out: ArrayList<int> = s.toList;
        Console.log <- "after_toList:" + trace;
        Console.log <- (out.size) as string;
        Console.log <- (out.get <- 0) as string;

        scoped big: ArrayList<int> = new ArrayList<>;
        for i in 1..20 { big.add <- i; }
        scoped pls: ParallelLiveStream<int> = big.parallelLiveStream
            ..map <- ([x] => x * 2)
            ..filter <- ([x] => x <= 10);
        pRes: int = pls.reduce <- 0, ([a, b] => a + b);
        Console.log <- pRes as string;
    }
}
)kn", "LiveStreamApp::main", {
        "after_maps:",
        "after_filter1:F(1);F2(2);F(2);F2(3);F(3);F2(4);",
        "after_map3:F(1);F2(2);F(2);F2(3);F(3);F2(4);P(20);P(30);P(40);",
        "after_filter2:F(1);F2(2);F(2);F2(3);F(3);F2(4);P(20);P(30);P(40);F3(30);F3(40);",
        "after_toList:F(1);F2(2);F(2);F2(3);F(3);F2(4);P(20);P(30);P(40);F3(30);F3(40);P2(35);P2(45);",
        "1",
        "45",
        "30"
    });

    t.expectVmOutput("275. Stdlib: Sql savepoints & Transactions.inTransaction", R"kn(
import kinet.db.Connection;
import kinet.db.Database;
import kinet.db.ResultSet;
import kinet.db.SqlException;
import kinet.db.Transaction;
import kinet.db.Transactions;

*no-gc
class SqlTxApp {
    main {
        err: Exception? = null;
        try err {
            scoped conn: Connection = Database.openSqlite <- ":memory:";
            conn.execute <- "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT)";
            scoped tx: Transaction = conn.beginTransaction;
            conn.execute <- "INSERT INTO items (id, name) VALUES (1, 'a')";
            tx.savepoint <- "sp1";
            conn.execute <- "INSERT INTO items (id, name) VALUES (2, 'b')";
            tx.rollbackTo <- "sp1";
            tx.releaseSavepoint <- "sp1";
            tx.commit;

            scoped rs: ResultSet = conn.query <- "SELECT COUNT(*) FROM items";
            if rs.next {
                Console.log <- (rs.getInt <- 0) as string;
            }
            rs.close;
            Transactions.inTransaction <- (conn), ([itx] => {
                itx.savepoint <- "sp_inner";
                itx.releaseSavepoint <- "sp_inner";
                return true;
            });
            scoped rs2: ResultSet = conn.query <- "SELECT COUNT(*) FROM items";
            if rs2.next {
                Console.log <- (rs2.getInt <- 0) as string;
            }
            rs2.close;
            conn.close;
        } else-if err as SqlException e {
            Console.log <- "ERR:" + e.message;
        }
    }
}
)kn", "SqlTxApp::main", {"1", "1"});

    {
        kinet::vm::db::PgConnParams pgp;
        const bool okUrl = kinet::vm::db::parsePostgresUrl("postgres://alice:s3cr3t@db.local:5433/appdb", pgp);
        const std::string pgSql = kinet::vm::db::convertQMarksToPgParams("SELECT * FROM users WHERE name = ? AND age > ? AND tag = '?'");
        t.expectBool("275b. PostgresEngine: URL parser & ? -> $N parameter converter",
                     okUrl && pgp.user == "alice" && pgp.password == "s3cr3t" &&
                     pgp.host == "db.local" && pgp.port == 5433 && pgp.database == "appdb" &&
                     pgSql == "SELECT * FROM users WHERE name = $1 AND age > $2 AND tag = '?'");
    }

    {
        const auto kedisFiles = readProjectSources("Kedis");
        if (!kedisFiles.empty()) t.expectVmOutputMulti("276. Package: Kedis (RESP2 codec, KV/Hash/List/Set/PubSub, DTO Repo, Marks Mapper)",
            buildMulti(kedisFiles, R"kn(
import kedis.KedisClient;
import kedis.KedisCodec;
import kedis.KedisDocument;
import kedis.KedisEntity;
import kedis.KedisField;
import kedis.KedisId;
import kedis.KedisIndex;
import kedis.KedisMapper;
import kedis.KedisOp;
import kedis.KedisParams;
import kedis.KedisRepo;
import kedis.KedisRepoExecutor;
import kedis.KedisRepository;
import kedis.RespCodec;
import kedis.RespDecodeResult;
import kedis.RespValue;
import kinet.util.ArrayList;

*kedis-entity <- "sessions", 3600
class SessionEntity {
    *kedis-id
    public field id: string = "";

    *kedis-index
    *kedis-field <- "user_id"
    public field userId: string = "";

    public field role: string = "guest";
}

*kedis-repo <- "SessionEntity"
contract SessionRepo {
    *kedis-op <- "FIND_BY_ID", ""
    embody findSession (KedisDocument?) { -arg id: string; }

    *kedis-op <- "FIND_BY_INDEX", "user_id"
    embody findByUser (ArrayList<string>) { -arg userId: string; }
}

class UserDto {
    public field name: string = "";
    public field age: int = 0;
    constructor { -arg n: string; -arg a: int; name = n; age = a; }
}

class UserCodec {
    contract this public KedisCodec<UserDto>;
    public encode (string) {
        -arg value: UserDto;
        return value.name + "|" + (value.age as string);
    }
    public decode (UserDto) {
        -arg raw: string;
        parts: string[] = raw.split <- "|";
        return new UserDto <- parts[0], (StringUtil.parseInt <- parts[1]);
    }
}

class KedisApp {
    main {
        wire: string = RespCodec.encodeCommand <- ["SET", "k1", "v1"];
        decRes: RespDecodeResult = RespCodec.decode <- wire, 0;
        decoded: RespValue = decRes.value;
        Console.log <- (decoded.elementCount) as string;
        Console.log <- decoded.elements[0].text;

        scoped client: KedisClient = KedisClient.local;
        client.set <- "greeting", "hello";
        Console.log <- (client.get <- "greeting") ?? "";
        Console.log <- (client.incr <- "hits") as string;
        Console.log <- (client.incr <- "hits") as string;
        client.hSet <- "user:1", "role", "admin";
        Console.log <- (client.hGet <- "user:1", "role") ?? "";
        client.lPush <- "q", "job1";
        Console.log <- (client.rPop <- "q") ?? "";
        client.sAdd <- "tags", "kinet";
        Console.log <- (client.sIsMember <- "tags", "kinet") as string;

        codec: UserCodec = new;
        client.set <- "user:42", (codec.encode <- (new UserDto <- "Alice", 30));
        rawDto: string? = client.get <- "user:42";
        if rawDto != null {
            rawStr: string = rawDto;
            u: UserDto = codec.decode <- rawStr;
            Console.log <- u.name + ":" + (u.age as string);
        }

        mapper: KedisMapper = new;
        sdoc: KedisDocument = (new KedisDocument)..put <- "user_id", "u-42"..put <- "role", "owner";
        mapper.save <- classOf(SessionEntity), "s-1", sdoc, client;
        foundDoc: KedisDocument? = mapper.findById <- classOf(SessionEntity), "s-1", client;
        if foundDoc != null {
            d: KedisDocument = foundDoc;
            Console.log <- d.get <- "role";
        }
        scoped idxIds: ArrayList<string> = mapper.findIdsByIndex <- classOf(SessionEntity), "user_id", "u-42", client;
        Console.log <- idxIds.get <- 0;

        repoExec: KedisRepoExecutor = new;
        rDocOpt: KedisDocument? = repoExec.findOne <- classOf(SessionRepo), "findSession", ((new KedisParams)..put <- "id", "s-1"), client;
        if rDocOpt != null {
            rd: KedisDocument = rDocOpt;
            Console.log <- rd.get <- "role";
        }
        scoped rIds: ArrayList<string> = repoExec.findByIndex <- classOf(SessionRepo), "findByUser", ((new KedisParams)..put <- "user_id", "u-42"), client;
        Console.log <- rIds.get <- 0;
    }
}
)kn"), "KedisApp::main", {
            "3", "SET", "hello", "1", "2", "admin", "job1", "true", "Alice:30", "owner", "s-1", "owner", "s-1"
        });
    }

    {
        const auto kafkaFiles = readProjectSources("KinetKafka");
        if (!kafkaFiles.empty()) t.expectVmOutputMulti("277. Package: KinetKafka (topics, partitions, producer batch, consumer group, marks)",
            buildMulti(kafkaFiles, R"kn(
import kinet.kafka.ConsumerRecord;
import kinet.kafka.KafkaBroker;
import kinet.kafka.KafkaConsumer;
import kinet.kafka.KafkaKey;
import kinet.kafka.KafkaListener;
import kinet.kafka.KafkaListenerMeta;
import kinet.kafka.KafkaParams;
import kinet.kafka.KafkaProducer;
import kinet.kafka.KafkaPublish;
import kinet.kafka.KafkaRepo;
import kinet.kafka.KafkaRepoExecutor;
import kinet.kafka.KafkaSchema;
import kinet.kafka.KafkaTopic;
import kinet.kafka.KafkaTopicMeta;
import kinet.kafka.ProducerRecord;
import kinet.util.ArrayList;

*kafka-topic <- "orders", 3
class OrderEvent {
    *kafka-key
    public field orderId: string = "";
}

class OrderListener {
    *kafka-listener <- "orders", "billing-group"
    public onOrder { -arg payload: string; }
}

*kafka-repo <- "orders"
contract OrderPublisher {
    *kafka-publish <- "orders", "orderId", "payload"
    embody publishOrder (int, long) { -arg orderId: string; -arg payload: string; }
}

*no-gc
class KafkaApp {
    main {
        broker: KafkaBroker = new;
        provisioned: int = KafkaSchema.provisionTopics <- broker;
        Console.log <- provisioned as string;
        tMeta: KafkaTopicMeta = KafkaSchema.describeTopic <- classOf(OrderEvent);
        Console.log <- tMeta.topicName + ":" + tMeta.keyField;
        scoped ls: ArrayList<KafkaListenerMeta> = KafkaSchema.describeListeners <- classOf(OrderListener);
        Console.log <- (ls.get <- 0).groupId;

        producer: KafkaProducer = new <- broker;
        p0, off0 = producer.send <- (new ProducerRecord <- "orders", "k1", "order-1", 0);
        producer.enqueue <- (new ProducerRecord <- "orders", "k1", "order-2", 0);
        producer.enqueue <- (new ProducerRecord <- "orders", "k2", "order-3", 1);
        flushed: int = producer.flush;
        Console.log <- flushed as string;
        Console.log <- off0 as string;

        consumer: KafkaConsumer = new <- broker, "billing-group";
        consumer.subscribe <- "orders";
        scoped batch: ArrayList<ConsumerRecord> = consumer.poll <- 10;
        Console.log <- (batch.size) as string;
        Console.log <- (broker.committedOffset <- "billing-group", "orders", p0) as string;

        kp: KafkaParams = (new KafkaParams)..put <- "orderId", "k9"..put <- "payload", "order-9";
        rp, roff = KafkaRepoExecutor.publish <- classOf(OrderPublisher), "publishOrder", kp, producer;
        scoped lrecs: ArrayList<ConsumerRecord> = KafkaRepoExecutor.pollListener <- classOf(OrderListener), "onOrder", broker, 10;
        Console.log <- (lrecs.get <- 0).value;
    }
}
)kn"), "KafkaApp::main", {"1", "orders:orderId", "billing-group", "2", "0", "3", "2", "order-9"});
    }

    {
        const auto kabbitFiles = readProjectSources("KabbitMQ");
        if (!kabbitFiles.empty()) t.expectVmOutputMulti("278. Package: KabbitMQ (DIRECT/FANOUT/TOPIC wildcards, ack/nack, marks topology)",
            buildMulti(kabbitFiles, R"kn(
import kabbitmq.ExchangeType;
import kabbitmq.KabbitBroker;
import kabbitmq.KabbitChannel;
import kabbitmq.KabbitExchangeSpec;
import kabbitmq.KabbitListener;
import kabbitmq.KabbitMessage;
import kabbitmq.KabbitParams;
import kabbitmq.KabbitPublish;
import kabbitmq.KabbitQueueSpec;
import kabbitmq.KabbitRepo;
import kabbitmq.KabbitRepoExecutor;
import kabbitmq.KabbitTopology;

*kabbit-exchange-spec <- "events", "TOPIC"
*kabbit-queue-spec <- "q_orders", "events", "order.*.paid"
class OrdersQueueSpec {}

*kabbit-exchange-spec <- "events", "TOPIC"
*kabbit-queue-spec <- "q_audit", "events", "#"
class AuditQueueSpec {}

*kabbit-repo <- "events"
contract OrderPublisherRepo {
    *kabbit-publish <- "events", "order.{region}.paid"
    embody sendPaid (int) { -arg region: string; -arg body: string; }
}

class OrderConsumerHandler {
    *kabbit-listener <- "q_orders", false
    public onPaid { -arg body: string; }
}

*no-gc
class KabbitApp {
    main {
        broker: KabbitBroker = new;
        ch: KabbitChannel = new <- broker;
        declared: int = KabbitTopology.declareAll <- ch;
        Console.log <- declared as string;

        d1: int = ch.basicPublish <- "events", "order.eu.paid", "payload-1";
        d2: int = ch.basicPublish <- "events", "user.login", "payload-2";
        Console.log <- d1 as string;
        Console.log <- d2 as string;

        m1: KabbitMessage? = ch.basicGet <- "q_orders", false;
        if m1 != null {
            msg: KabbitMessage = m1;
            Console.log <- msg.body;
            ch.basicNack <- msg.deliveryTag, true;
        }
        m2: KabbitMessage? = ch.basicGet <- "q_orders", false;
        if m2 != null {
            msg2: KabbitMessage = m2;
            Console.log <- msg2.body;
            ch.basicAck <- msg2.deliveryTag;
        }
        Console.log <- (broker.queueDepth <- "q_orders") as string;
        Console.log <- (broker.queueDepth <- "q_audit") as string;

            kp: KabbitParams = new KabbitParams;
        kp.put <- "region", "us";
        kp.put <- "body", "repo-paid";
        pubCnt: int = KabbitRepoExecutor.publish <- classOf(OrderPublisherRepo), "sendPaid", kp, ch;
        rmOpt: KabbitMessage? = KabbitRepoExecutor.consumeListener <- classOf(OrderConsumerHandler), "onPaid", ch;
        if rmOpt != null {
            rm: KabbitMessage = rmOpt;
            Console.log <- rm.body;
            ch.basicAck <- rm.deliveryTag;
        }
    }
}
)kn"), "KabbitApp::main", {"2", "2", "1", "payload-1", "payload-1", "0", "2", "repo-paid"});
    }

    {
        const auto strataFiles = readProjectSources("Strata");
        if (!strataFiles.empty()) t.expectVmOutputMulti("279. Package: Strata ORM (marks, index/fk/transient, multi-dialect DDL, live SQLite CRUD)",
            buildMulti(strataFiles, R"kn(
import kinet.db.Connection;
import kinet.db.Database;
import kinet.db.SqlException;
import kinet.db.Transaction;
import kinet.db.TxCallback;
import kinet.util.ArrayList;
import strata.Agent;
import strata.Column;
import strata.CountBy;
import strata.Entity;
import strata.FindBy;
import strata.ForeignKey;
import strata.Id;
import strata.Index;
import strata.Inject;
import strata.Modifying;
import strata.NotNull;
import strata.Param;
import strata.Query;
import strata.Repository;
import strata.Service;
import strata.SqlDialect;
import strata.StrataAgentMeta;
import strata.StrataCompiledQuery;
import strata.StrataContext;
import strata.StrataParams;
import strata.StrataQueryEngine;
import strata.StrataRepositoryExecutor;
import strata.StrataRow;
import strata.StrataSchema;
import strata.StrataSession;
import strata.StrataTableMeta;
import strata.StrataTxManager;
import strata.Table;
import strata.Transactional;
import strata.Transient;

*entity
*table <- "users"
*no-gc
class UserEntity {
    *id
    public field id: long = 0L;

    *not-null
    *index
    *column <- "full_name"
    public field fullName: string = "";

    public field age: int = 0;

    *transient
    public field cachedLabel: string = "";
}

*repository <- "UserEntity", "userRepo"
contract UserRepository {
    *find-by <- ["full_name"], "id", 10
    embody findByName (ArrayList<StrataRow>) { -arg fullName: string; }

    *query <- "SELECT id, fullName, age FROM UserEntity WHERE age >= :minAge AND fullName ILIKE :pattern ORDER BY age"
    embody searchAdults (ArrayList<StrataRow>) {
        -arg minAge: int;
        -arg pattern: string;
    }

    *count-by <- ["age"]
    embody countWithAge (int) { -arg age: int; }

    *modifying
    *query <- "UPDATE UserEntity SET age = :newAge WHERE fullName = :name"
    embody updateAgeByName (int) { -arg newAge: int; -arg name: string; }
}

*agent
class AuditAgent {
    public field tag: string = "AUDIT_OK";
    constructor {}
}

*service <- "userService"
class UserService {
    public field ctorAudit: AuditAgent?;

    *inject
    public field extraAudit: AuditAgent?;

    *inject
    constructor {
        -arg auditAgent: AuditAgent;
        ctorAudit = auditAgent;
    }

    *transactional <- "SERIALIZABLE", false
    public registerAdult { -arg name: string; }
}

class StrataTestTx {
    contract this public TxCallback;
    constructor {}
    public run (bool) {
        -arg tx: Transaction;
        when tx {
            as @Active {
                tx.savepoint <- "sp_strata";
                tx.releaseSavepoint <- "sp_strata";
            }
            as @Finished {}
        };
        return true;
    }
}

class StrataApp {
    class-manage runCrud (bool~) {
        -arg session: StrataSession;
        link -arg conn: Connection@Open;
        row1: StrataRow = (new StrataRow)..put <- "full_name", "Alice"..putInt <- "age", 28;
        id1: long = session.insert <- classOf(UserEntity), row1, conn;

        row2: StrataRow = (new StrataRow)..put <- "full_name", "Bob"..putInt <- "age", 34;
        id2: long = session.insert <- classOf(UserEntity), row2, conn;

        found: StrataRow? = session.findById <- classOf(UserEntity), id1, conn;
        if found != null {
            r: StrataRow = found;
            Console.log <- (r.get <- "full_name") + ":" + (r.get <- "age");
        }
        rowU: StrataRow = (new StrataRow)..put <- "full_name", "Alice2"..putInt <- "age", 29;
        session.update <- classOf(UserEntity), id1, rowU, conn;
        allCnt: int = session.countAll <- classOf(UserEntity), conn;
        Console.log <- allCnt as string;
        session.deleteById <- classOf(UserEntity), id2, conn;
        afterDelCnt: int = session.countAll <- classOf(UserEntity), conn;
        Console.log <- afterDelCnt as string;
        return true;
    }

    class-manage runDiAndRepo (bool~) {
        -arg session: StrataSession;
        link -arg conn: Connection@Open;
        ctx: StrataContext = new;
        bootCnt: int = ctx.bootstrap;
        scoped agents: ArrayList<StrataAgentMeta> = StrataContext.discoverAgents;
        injs: string[] = StrataContext.describeInjections <- classOf(UserService);
        svcOpt: any? = ctx.getAgent <- "userService";
        diOk: bool = false;
        if svcOpt as UserService svc {
            if svc.ctorAudit != null && svc.extraAudit != null {
                ca: AuditAgent = svc.ctorAudit;
                ea: AuditAgent = svc.extraAudit;
                diOk = (ca.tag == "AUDIT_OK") && (ea.tag == "AUDIT_OK");
            }
        }
        Console.log <- (ctx.hasAgent <- "userService") as string + ":" + injs[0] + ":" + (diOk as string) + ":" + ((agents.size >= 3 && bootCnt >= 2) as string);

        StrataTxManager.runInTx <- classOf(UserService), "registerAdult", conn, new StrataTestTx;
        row3: StrataRow = (new StrataRow)..put <- "full_name", "Carol"..putInt <- "age", 40;
        session.insert <- classOf(UserEntity), row3, conn;

        pgCq: StrataCompiledQuery = StrataQueryEngine.compileMethod <- classOf(UserRepository), "searchAdults", SqlDialect.POSTGRES;
        Console.log <- pgCq.sql;

        exec: StrataRepositoryExecutor = new StrataRepositoryExecutor <- SqlDialect.SQLITE;
        sp1: StrataParams = new StrataParams;
        sp1.putInt <- "minAge", 35;
        sp1.put <- "pattern", "%carol%";
        adults: ArrayList<StrataRow> = exec.queryList <- classOf(UserRepository), "searchAdults", sp1, conn;
        r0: StrataRow = adults.get <- 0;
        Console.log <- r0.get <- "full_name";
        cnt40: int = exec.queryCount <- classOf(UserRepository), "countWithAge", ((new StrataParams)..putInt <- "age", 40), conn;
        Console.log <- cnt40 as string;
        upd: int = exec.execute <- classOf(UserRepository), "updateAgeByName", ((new StrataParams)..putInt <- "newAge", 41..put <- "name", "Carol"), conn;
        Console.log <- upd as string;
        return true;
    }

    main {
        meta: StrataTableMeta = StrataSchema.describe <- classOf(UserEntity);
        Console.log <- meta.tableName;
        Console.log <- meta.createTableSql <- SqlDialect.POSTGRES;
        idxSqls: string[] = meta.createIndexSqls;
        Console.log <- idxSqls[0];

        err: Exception? = null;
        try err {
            scoped conn: Connection = Database.openSqlite <- ":memory:";
            session: StrataSession = new <- SqlDialect.SQLITE;
            session.createTable <- classOf(UserEntity), conn;
            runCrud <- session, conn;
            runDiAndRepo <- session, conn;
            conn.close;
        } else-if err as SqlException e {
            Console.log <- "ERR:" + e.message;
        }
    }
}
)kn"), "StrataApp::main", {
            "users",
            "CREATE TABLE IF NOT EXISTS users (id BIGSERIAL PRIMARY KEY, full_name TEXT NOT NULL, age INT)",
            "CREATE INDEX IF NOT EXISTS idx_users_full_name ON users (full_name)",
            "Alice:28",
            "2",
            "1",
            "true:ctor:auditAgent->auditAgent:true:true",
            "SELECT id, full_name, age FROM users WHERE age >= ? AND full_name ILIKE ? ORDER BY age",
            "Carol",
            "1",
            "1"
        });
    }

    {
        const auto wsFiles = readProjectSources("KinetWS");
        if (!wsFiles.empty()) t.expectVmOutputMulti("280. Package: KinetWS (RFC 6455 handshake + frame encode/decode + WsRouter marks)",
            buildMulti(wsFiles, R"kn(
import kinet.ws.WsDecodeResult;
import kinet.ws.WsEndpoint;
import kinet.ws.WsEndpointMeta;
import kinet.ws.WsFrame;
import kinet.ws.WsFrameCodec;
import kinet.ws.WsHandshake;
import kinet.ws.WsOnMessage;
import kinet.ws.WsOpcode;
import kinet.ws.WsRouter;

*ws-endpoint <- "/ws/chat", "json"
class ChatEndpoint {
    *ws-on-message
    public onMsg { -arg payload: string; }
}

class WsApp {
    main {
        ep: WsEndpointMeta? = WsRouter.findByPath <- "/ws/chat";
        if ep != null {
            em: WsEndpointMeta = ep;
            Console.log <- em.path + ":" + em.onMessageMethod;
        }

        accept: string = WsHandshake.computeAcceptKey <- "dGhlIHNhbXBsZSBub25jZQ==";
        Console.log <- accept;
        resp: string = "HTTP/1.1 101 Switching Protocols\r\nSec-WebSocket-Accept: " + accept + "\r\n\r\n";
        Console.log <- (WsHandshake.verifyUpgradeResponse <- resp, "dGhlIHNhbXBsZSBub25jZQ==") as string;

        f: WsFrame = new <- WsOpcode.TEXT, "Hello Kinet WS!", true, true;
        wire: string = WsFrameCodec.encode <- f;
        decRes: WsDecodeResult = WsFrameCodec.decode <- wire, 0;
        dec: WsFrame = decRes.frameVal;
        Console.log <- dec.payload;
        Console.log <- (dec.masked) as string;
    }
}
)kn"), "WsApp::main", {
            "/ws/chat:onMsg",
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
            "true",
            "Hello Kinet WS!",
            "true"
        });
    }

    {
        const auto grpcFiles = readProjectSources("KinetGrpc");
        if (!grpcFiles.empty()) t.expectVmOutputMulti("281. Package: KinetGrpc (Protobuf wire codec + gRPC framing + RPC + marks schema)",
            buildMulti(grpcFiles, R"kn(
import kinet.grpc.GrpcChannel;
import kinet.grpc.GrpcFrameCodec;
import kinet.grpc.GrpcMethod;
import kinet.grpc.GrpcParams;
import kinet.grpc.GrpcProtoMapper;
import kinet.grpc.GrpcResponse;
import kinet.grpc.GrpcSchema;
import kinet.grpc.GrpcServer;
import kinet.grpc.GrpcService;
import kinet.grpc.GrpcServiceMeta;
import kinet.grpc.GrpcStatus;
import kinet.grpc.GrpcStubExecutor;
import kinet.grpc.ProtoField;
import kinet.grpc.ProtoMessage;
import kinet.grpc.ProtoMessageMeta;
import kinet.grpc.ProtoReader;
import kinet.grpc.ProtoWriter;

*proto-message <- "HelloReq"
class HelloReq {
    *proto-field <- 1, "string"
    public field name: string = "";
}

*grpc-service <- "demo", "Greeter"
class GreeterSvc {
    *grpc-method <- "SayHello", false
    public sayHello (string) { -arg n: string; return n; }
}

class GrpcApp {
    main {
        pm: ProtoMessageMeta = GrpcSchema.describeMessage <- classOf(HelloReq);
        sm: GrpcServiceMeta = GrpcSchema.describeService <- classOf(GreeterSvc);
        Console.log <- pm.messageName + ":" + sm.methods[0].fullPath;

        scoped srv: GrpcServer = new;
        srv.registerUnary <- "/demo.Greeter/SayHello", ([req] => {
            scoped rd: ProtoReader = new <- req.payload;
            t1, w1 = rd.readTag;
            name: string = rd.readString;
            t2, w2 = rd.readTag;
            num: int = rd.readSint32;

            scoped wr: ProtoWriter = new ProtoWriter;
            wr.writeString <- 1, ("Hi " + name + "#" + (num as string));
            return new GrpcResponse <- GrpcStatus.OK, (wr.toBytes);
        });

        scoped ch: GrpcChannel = new <- srv;
        scoped reqWr: ProtoWriter = new ProtoWriter;
        reqWr.writeString <- 1, "Kinet";
        reqWr.writeSint32 <- 2, -42;

        res: GrpcResponse = ch.callUnary <- "/demo.Greeter/SayHello", (reqWr.toBytes);
        Console.log <- (res.status == GrpcStatus.OK) as string;
        scoped outRd: ProtoReader = new <- res.payload;
        t3, w3 = outRd.readTag;
        Console.log <- outRd.readString;

        miss: GrpcResponse = ch.callUnary <- "/demo.Greeter/Missing", "";
        Console.log <- (miss.status == GrpcStatus.NOT_FOUND) as string;

        stubExec: GrpcStubExecutor = new;
        stubRes: GrpcResponse = stubExec.callUnary <- classOf(GreeterSvc), "SayHello", classOf(HelloReq), ((new GrpcParams)..put <- "name", "Stub"), ch;
        scoped outRd2: ProtoReader = new <- stubRes.payload;
        t4, w4 = outRd2.readTag;
        Console.log <- outRd2.readString;
    }
}
)kn"), "GrpcApp::main", {
            "HelloReq:/demo.Greeter/SayHello",
            "true",
            "Hi Kinet#-42",
            "true",
            "Hi Stub#0"
        });
    }

    {
        // Security hardening verification
        const std::string pgEsc = kinet::vm::db::convertQMarksToPgParams(
            "SELECT * FROM t WHERE a = 'it''s ?' AND b = ? -- comment ?");
        const bool pgOk = (pgEsc == "SELECT * FROM t WHERE a = 'it''s ?' AND b = $1 -- comment ?");
        const std::string rnd1 = kinet::vm::crypto::randomHex(16);
        const std::string rnd2 = kinet::vm::crypto::randomHex(16);
        const bool cryptoOk = rnd1.size() == 32 && rnd2.size() == 32 && rnd1 != rnd2 &&
                              kinet::vm::crypto::constantTimeEquals("secret123", "secret123") &&
                              !kinet::vm::crypto::constantTimeEquals("secret123", "secret124");
        t.expectBool("282. Security: Postgres escaped quotes/comments + OS CSPRNG + constant-time equals",
                     pgOk && cryptoOk);
    }

    t.expectSemaMulti("283. Mark: ambiguous mark across wildcard imports rejected", {
        R"kn(
namespace lib.a;
*runtime
public mark Tag { field a: string = "A"; }
)kn",
        R"kn(
namespace lib.b;
*runtime
public mark Tag { field b: string = "B"; }
)kn",
        R"kn(
namespace app;
import lib.a.*;
import lib.b.*;

*tag <- "x"
class Demo {}
)kn"
    }, true);

    t.expectVmOutputMulti("284. Mark: conflict resolved via # import and *namespace.mark qualification", {
        R"kn(
namespace lib.a;
*runtime
public mark Tag { field a: string = "A"; }
)kn",
        R"kn(
namespace lib.b;
import kinet.core.Class;
import kinet.core.Mark;
*runtime
public mark Tag { field b: string = "B"; }
public class LibBHelper {
    public class-manage readB (string) {
        -arg c: Class;
        m: Mark? = c.getMark <- classOf(Tag);
        if m as Tag t { return t.b; }
        return "NONE";
    }
}
)kn",
        R"kn(
namespace app;
import lib.a.*;
import lib.b.*;
import lib.a.Marks#!Tag;

*tag <- "fromA"
class First {}

*lib.b.tag <- "fromB"
class Second {}

class App {
    main {
        m1: Mark? = classOf(First).getMark <- classOf(Tag);
        if m1 as Tag t1 { Console.log <- t1.a; }
        Console.log <- LibBHelper.readB <- classOf(Second);
    }
}
)kn"
    }, "App::main", {"fromA", "fromB"});

    // 285. Covariant 'this' return type in base class inherited without override
    t.expectVmOutput("285. Self-type: covariant 'this' fluent chaining on subclass", R"kn(
namespace test;

class Base {
    public field x: int = 0;

    public setX (this) {
        -arg v: int;
        this.x = v;
        return this;
    }
}

class Child {
    parent this public Base;
    public field y: int = 0;

    public setY (this) {
        -arg v: int;
        this.y = v;
        return this;
    }
}

class Main {
    main {
        c: Child = (new Child).setX <- 10 .. .setY <- 25;
        Console.log <- c.x;
        Console.log <- c.y;
    }
}
)kn", "Main::main", {"10", "25"});

    // 286. Self-type 'this' and nullable 'this?' in contract and template
    t.expectVmOutput("286. Self-type: 'this' and 'this?' in contract and template", R"kn(
namespace test;

contract Cloneable {
    embody clone (this);
    embody maybeSelf (this?) {
        -arg ok: bool;
    }
}

class Box {
    contract this public Cloneable;
    public field val: int = 0;

    constructor {
        -arg v: int;
        this.val = v;
    }

    public clone (this) => new Box <- this.val;
    public maybeSelf (this?) {
        -arg ok: bool;
        if ok => return this;
        return null;
    }
}

class Main {
    main {
        b: Box = new Box <- 42;
        b2: Box = b.clone;
        Console.log <- b2.val;
        m: Box? = b.maybeSelf <- true;
        if m != null => Console.log <- m.val; else => Console.log <- -1;
        m2: Box? = b.maybeSelf <- false;
        if m2 != null => Console.log <- m2.val; else => Console.log <- -1;
    }
}
)kn", "Main::main", {"42", "42", "-1"});

    // 287. Operators in contract and template with polymorphic dispatch + stdlib operator templates
    t.expectVmOutput("287. Operators: stdlib Addable, Subtractable, Arithmetic, Comparable, Negatable, Indexable", R"kn(
namespace test;

class Vec2 {
    public field x: int = 0;
    public field y: int = 0;

    constructor {
        -arg x: int;
        -arg y: int;
        this.x = x;
        this.y = y;
    }

    public operator+ (this) {
        -arg other: this;
        return new Vec2 <- this.x + other.x, this.y + other.y;
    }

    public operator- (this) {
        -arg other: this;
        return new Vec2 <- this.x - other.x, this.y - other.y;
    }

    public operator- (this) => new Vec2 <- (0 - this.x), (0 - this.y);

    public operator* (this) {
        -arg other: this;
        return new Vec2 <- this.x * other.x, this.y * other.y;
    }

    public operator/ (this) {
        -arg other: this;
        return new Vec2 <- this.x / other.x, this.y / other.y;
    }

    public operator== (bool) {
        -arg other: this;
        return this.x == other.x && this.y == other.y;
    }

    public operator< (bool) {
        -arg other: this;
        return (this.x + this.y) < (other.x + other.y);
    }

    public operator> (bool) {
        -arg other: this;
        return (this.x + this.y) > (other.x + other.y);
    }

    public operator[] (int) {
        -arg idx: int;
        if idx == 0 => return this.x;
        return this.y;
    }
}

class Main {
    main {
        v1: Vec2 = new Vec2 <- 6, 8;
        v2: Vec2 = new Vec2 <- 2, 4;

        sum: Vec2 = v1 + v2;
        diff: Vec2 = v1 - v2;
        neg: Vec2 = -v2;
        Console.log <- sum[0];
        Console.log <- diff[1];
        Console.log <- neg[0];

        Console.log <- v1 > v2;
        Console.log <- v1 == v1;

        a: Addable = v1;
        av: Vec2 = (a + v2) as Vec2;
        Console.log <- av[0];

        b: Vec2 = new Vec2 <- 1, 1;
        b += v2;
        Console.log <- b.x;
    }
}
)kn", "Main::main", {"8", "4", "-2", "true", "true", "8", "3"});

    // 288. Intersection type A && B and multiple template conformance (positive)
    t.expectVmOutput("288. Intersection: A && B and composed templates", R"kn(
namespace test;

class Num {
    contract this public Addable, Subtractable;
    public field v: int = 0;

    constructor {
        -arg v: int;
        this.v = v;
    }

    public operator+ (this) {
        -arg other: this;
        return new Num <- this.v + other.v;
    }

    public operator- (this) {
        -arg other: this;
        return new Num <- this.v - other.v;
    }
}

class Main {
    useBoth (int) {
        -arg x: Addable && Subtractable;
        -arg y: Addable && Subtractable;
        s: Num = (x + y) as Num;
        d: Num = (x - y) as Num;
        return s.v + d.v;
    }

    useBothGeneric<T> (int) {
        -arg x: T;
        -arg y: T;
        contract T public Addable, Subtractable;
        s: Num = (x + y) as Num;
        return s.v;
    }

    main {
        n1: Num = new Num <- 10;
        n2: Num = new Num <- 3;
        Console.log <- useBoth <- n1, n2;
        Console.log <- useBothGeneric<Num> <- n1, n2;
    }
}
)kn", "Main::main", {"20", "13"});

    // 289. Intersection type A && B rejects incomplete implementation (negative)
    t.expectSema("289. Intersection: rejects type implementing only Addable", R"kn(
namespace test;

class OnlyAdd {
    public field v: int = 0;
    public operator+ (this) {
        -arg other: this;
        return new OnlyAdd;
    }
}

class Main {
    needBoth {
        -arg x: Addable && Subtractable;
    }

    main {
        needBoth <- new OnlyAdd;
    }
}
)kn", true);

    // 290. Extra operators: <=, >=, **, &, |, <<, >>, unary ! in templates
    t.expectVmOutput("290. Operators: <=, >=, **, &, |, <<, >>, unary ! in templates", R"kn(
namespace test;

class Bits {
    public field v: int = 0;
    constructor { -arg v: int; this.v = v; }

    public operator<= (bool) { -arg other: this; return this.v <= other.v; }
    public operator>= (bool) { -arg other: this; return this.v >= other.v; }
    public operator& (this)  { -arg other: this; return new Bits <- (this.v & other.v); }
    public operator| (this)  { -arg other: this; return new Bits <- (this.v | other.v); }
    public operator<< (this) { -arg bits: int;   return new Bits <- (this.v << bits); }
    public operator>> (this) { -arg bits: int;   return new Bits <- (this.v >> bits); }
    public operator! (this)  { return new Bits <- (this.v == 0 ? 1 : 0); }
}

class Main {
    main {
        a: Bits = new Bits <- 6;
        b: Bits = new Bits <- 3;
        Console.log <- b <= a;
        Console.log <- a >= b;
        c: Bits = a & b;
        d: Bits = a | b;
        e: Bits = b << 2;
        f: Bits = e >> 1;
        g: Bits = !a;
        Console.log <- c.v;
        Console.log <- d.v;
        Console.log <- e.v;
        Console.log <- f.v;
        Console.log <- g.v;
    }
}
)kn", "Main::main", {"true", "true", "2", "7", "12", "6", "0"});

    // 291. Dynamic virtual toString through template & intersection + default ClassName@0x...
    t.expectVmOutput("291. toString: dynamic virtual dispatch via template and intersection", R"kn(
namespace test;

class TestVal {
    public field val: int = 1;

    public operator+ (this) {
        -arg other: this;
        res: TestVal = new TestVal;
        res.val = this.val + other.val;
        return res;
    }

    public operator- (this) {
        -arg other: this;
        res: TestVal = new TestVal;
        res.val = this.val - other.val;
        return res;
    }

    public toString (string) => this.val.toString;
}

class Plain {}

class Main {
    runAdd {
        -arg a: Addable;
        -arg b: Addable;
        a += b;
        Console.log <- a;
    }

    runBoth {
        -arg a: Addable && Subtractable;
        -arg b: Addable && Subtractable;
        Console.log <- (a + b);
    }

    main {
        t1: TestVal = new TestVal;
        t2: TestVal = new TestVal;
        runAdd <- t1, t2;
        runBoth <- t1, t2;
        p: Plain = new Plain;
        s: string = p.toString;
        Console.log <- s.startsWith <- "Plain@0x";
    }
}
)kn", "Main::main", {"2", "2", "true"});

    // 292. Universal .toString on primitives and nullable values
    t.expectVmOutput("292. toString: universal .toString on primitives and nullables", R"kn(
namespace test;

class Main {
    main {
        i: int = 42;
        l: long = 100L;
        d: double = 2.5;
        b: bool = true;
        s: string = "hi";
        ns: string? = null;
        Console.log <- i.toString;
        Console.log <- l.toString;
        Console.log <- d.toString;
        Console.log <- b.toString;
        Console.log <- s.toString;
        Console.log <- ns.toString;
    }
}
)kn", "Main::main", {"42", "100", "2.5", "true", "hi", "null"});

    // 293. Index assignment operator []= concrete and via MutableIndexable<K, V>
    t.expectVmOutput("293. Operators: operator[]= concrete and via MutableIndexable", R"kn(
namespace test;

class IntPair {
    public field a: int = 0;
    public field b: int = 0;

    public operator[] (int) {
        -arg key: int;
        if key == 0 => return this.a;
        return this.b;
    }

    public operator[]= {
        -arg key: int;
        -arg value: int;
        if key == 0 => this.a = value;
        else => this.b = value;
    }
}

class Main {
    putAndGet (int) {
        -arg m: MutableIndexable<int, int>;
        -arg idx: int;
        -arg val: int;
        m[idx] = val;
        return m[idx];
    }

    main {
        p: IntPair = new IntPair;
        p[0] = 11;
        Console.log <- p[0];
        Console.log <- putAndGet <- p, 1, 77;
        Console.log <- p.b;
    }
}
)kn", "Main::main", {"11", "77", "77"});

    // 294. Primitives & strings & arrays satisfying operator templates (dynamic + generic)
    t.expectVmOutput("294. Templates: primitives, strings, and arrays satisfy operator templates", R"kn(
namespace test;

class Main {
    addAny {
        -arg a: Addable;
        -arg b: Addable;
        a += b;
        Console.log <- a;
    }

    addGeneric<T> (T) {
        -arg a: T;
        -arg b: T;
        contract T public Addable;
        return a + b;
    }

    readIdx<T> (int) {
        -arg arr: T;
        -arg i: int;
        contract T public Indexable<int, int>;
        return arr[i];
    }

    main {
        addAny <- 10, 5;
        addAny <- "hi-", "kinet";
        Console.log <- addGeneric<int> <- 20, 22;
        Console.log <- addGeneric<string> <- "foo", "bar";
        Console.log <- "abc" < "abd";
        Console.log <- "z" >= "a";
        nums: int[] = [3, 7, 9];
        Console.log <- readIdx<int[]> <- nums, 1;
    }
}
)kn", "Main::main", {"15", "hi-kinet", "42", "foobar", "true", "true", "7"});

    // 295. TreeSet, TreeMap, TreeList (with duplicates) & ConcurrentTree*
    t.expectVmOutput("295. Stdlib: TreeSet, TreeMap, TreeList & ConcurrentTree*", R"kn(
namespace test;
import kinet.util.*;

class Main {
    main {
        ts: TreeSet<int> = new TreeSet<int>;
        ts.add <- 30;
        ts.add <- 10;
        ts.add <- 20;
        ts.add <- 10;
        Console.log <- ts.size;
        Console.log <- ts[0];
        Console.log <- ts[2];
        ts.remove <- 20;
        Console.log <- ts.contains <- 20;

        tm: TreeMap<string, int> = new TreeMap<string, int>;
        tm["pear"] = 3;
        tm["apple"] = 1;
        tm["mango"] = 2;
        Console.log <- tm.firstKey;
        Console.log <- tm.lastKey;
        Console.log <- tm.getOrDefault <- "mango", -1;

        tl: TreeList<int> = new TreeList<int>;
        tl.add <- 5;
        tl.add <- 1;
        tl.add <- 5;
        tl.add <- 3;
        tl.add <- 5;
        Console.log <- tl.size;
        Console.log <- tl.countOf <- 5;
        Console.log <- tl[0];
        Console.log <- tl[2];
        rng: ArrayList<int> = tl.range <- 2, 5;
        Console.log <- rng.size;
        Console.log <- tl.removeAll <- 5;
        Console.log <- tl.size;

        cts: ConcurrentTreeSet<int> = new ConcurrentTreeSet<int>;
        cts.add <- 2;
        cts.add <- 1;
        Console.log <- cts.first;

        ctm: ConcurrentTreeMap<string, int> = new ConcurrentTreeMap<string, int>;
        ctm["b"] = 2;
        ctm["a"] = 1;
        Console.log <- ctm.firstKey;

        ctl: ConcurrentTreeList<int> = new ConcurrentTreeList<int>;
        ctl.add <- 4;
        ctl.add <- 4;
        Console.log <- ctl.countOf <- 4;
    }
}
)kn", "Main::main", {"3", "10", "30", "false", "apple", "pear", "2", "5", "3", "1", "5", "4", "3", "2", "1", "a", "2"});

    // 296. DateTime & Duration formatting, ISO parse, arithmetic, comparisons
    t.expectVmOutput("296. Stdlib: DateTime and Duration", R"kn(
namespace test;
import kinet.util.*;

*no-gc
class Main {
    main {
        dt: DateTime? = DateTime.parseIso <- "2026-05-10T14:30:45.123Z";
        if dt != null {
            Console.log <- dt.format <- "YYYY/MM/DD HH:mm:ss";
            dt2: DateTime = dt.plusHours <- 2L;
            Console.log <- dt2.hour;
            d: Duration = dt2.diff <- dt;
            Console.log <- d.format;
            Console.log <- dt < dt2;
        }
        dMin: Duration = Duration.ofMinutes <- 1L;
        dSec: Duration = Duration.ofSeconds <- 30L;
        d2: Duration = dMin + dSec;
        Console.log <- d2.format;
    }
}
)kn", "Main::main", {"2026/05/10 14:30:45", "16", "2h", "true", "1m 30s"});

    // 297. Regex: matches, contains, find with groups, findAll, replace, split, invalid pattern
    t.expectVmOutput("297. Stdlib: Regex", R"kn(
namespace test;
import kinet.util.*;

*no-gc
class Main {
    main {
        Console.log <- Regex.isValid <- "[a-z]+";
        Console.log <- Regex.isValid <- "[unclosed";
        Console.log <- Regex.matches <- "\\d+", "12345";
        Console.log <- Regex.contains <- "world", "hello world!";
        m: RegexMatch = Regex.find <- "(\\w+)=(\\d+)", "x=42";
        Console.log <- m.matched;
        Console.log <- m.group <- 1;
        Console.log <- m.group <- 2;
        all: string[] = Regex.findAll <- "\\d+", "a1 b22 c333";
        Console.log <- all.len;
        Console.log <- Regex.replace <- "\\d+", "a1 b2", "#";
        Console.log <- Regex.replaceFirst <- "\\d+", "a1 b2", "#";
        parts: string[] = Regex.split <- "[,;]+", "one,two;;three";
        Console.log <- parts.len;
    }
}
)kn", "Main::main", {"true", "false", "true", "true", "true", "x", "42", "3", "a# b#", "a# b2", "3"});

    // 298. Uuid: v4, v7, nil, parse, isValid, ordering
    t.expectVmOutput("298. Stdlib: Uuid", R"kn(
namespace test;
import kinet.util.*;

*no-gc
class Main {
    main {
        u1: Uuid = Uuid.v4;
        u2: Uuid = Uuid.v4;
        u7: Uuid = Uuid.v7;
        Console.log <- Uuid.isValid <- u1.toString;
        Console.log <- u1 != u2;
        Console.log <- (u7.toString).substring <- 14, 15;
        Console.log <- Uuid.isValid <- "not-a-uuid";
        nilU: Uuid = Uuid.nil;
        Console.log <- nilU.toString;
        parsed: Uuid? = Uuid.parse <- "550E8400-E29B-41D4-A716-446655440000";
        if parsed != null => Console.log <- parsed.toString;
    }
}
)kn", "Main::main", {"true", "true", "7", "false", "00000000-0000-0000-0000-000000000000", "550e8400-e29b-41d4-a716-446655440000"});

    // 299. Process & KarFile & Archive
    t.expectVmOutput("299. Stdlib: Process, KarFile, and Archive", R"kn(
namespace test;
import kinet.io.*;

*no-gc
class Main {
    main {
        r: ProcessResult = Process.exec <- "echo hello-kinet";
        Console.log <- r.ok;
        Console.log <- r.stdout.trim;
        r2: ProcessResult = Process.run <- "echo", ["safe-arg"];
        Console.log <- r2.stdout.trim;
        Console.log <- (Process.pid) > 0;
        Console.log <- Process.setEnv <- "KINET_TEST_ENV_VAR", "ok42";
        Console.log <- Process.env <- "KINET_TEST_ENV_VAR";

        kar: KarFile = new KarFile;
        Console.log <- kar.addText <- "a/hello.txt", "world!";
        Console.log <- kar.hasEntry <- "a/hello.txt";
        Console.log <- kar.entryCount;
        Console.log <- kar.readText <- "a/hello.txt";
        Console.log <- kar.save <- "build/test_stdlib.kar";
        kar.close;

        opened: KarFile? = KarFile.open <- "build/test_stdlib.kar";
        if opened != null {
            Console.log <- opened.readText <- "a/hello.txt";
            Console.log <- opened.removeEntry <- "a/hello.txt";
            Console.log <- opened.entryCount;
            opened.close;
        }
        Process.exec <- "rm -f build/test_stdlib.kar";
    }
}
)kn", "Main::main", {"true", "hello-kinet", "safe-arg", "true", "true", "ok42", "true", "true", "1", "world!", "true", "world!", "true", "0"});

    // 300. Shared OOP contracts: SortedSet, SortedMap, SortedList, Deque (both regular & concurrent)
    t.expectVmOutput("300. OOP: SortedSet, SortedMap, SortedList, Deque shared contracts", R"kn(
namespace test;
import kinet.util.*;

*no-gc
class Main {
    useSortedSet (int) {
        -arg s: SortedSet<int>;
        s.add <- 30;
        s.add <- 10;
        s.add <- 20;
        return s[1];
    }

    useSortedMap (int) {
        -arg m: SortedMap<string, int>;
        m["b"] = 2;
        m["a"] = 1;
        return m.getOrDefault <- "a", -1;
    }

    useSortedList (int) {
        -arg l: SortedList<int>;
        l.add <- 5;
        l.add <- 5;
        l.add <- 1;
        return l.countOf <- 5;
    }

    useDeque (int) {
        -arg d: Deque<int>;
        d.addFirst <- 10;
        d.addLast <- 20;
        return d.peekFirst ?? -1;
    }

    main {
        ts: TreeSet<int> = new TreeSet<int>;
        cts: ConcurrentTreeSet<int> = new ConcurrentTreeSet<int>;
        Console.log <- useSortedSet <- ts;
        Console.log <- useSortedSet <- cts;

        tm: TreeMap<string, int> = new TreeMap<string, int>;
        ctm: ConcurrentTreeMap<string, int> = new ConcurrentTreeMap<string, int>;
        Console.log <- useSortedMap <- tm;
        Console.log <- useSortedMap <- ctm;

        tl: TreeList<int> = new TreeList<int>;
        ctl: ConcurrentTreeList<int> = new ConcurrentTreeList<int>;
        Console.log <- useSortedList <- tl;
        Console.log <- useSortedList <- ctl;

        dq: ArrayDeque<int> = new ArrayDeque<int>;
        cdq: ConcurrentQueue<int> = new ConcurrentQueue<int>;
        Console.log <- useDeque <- dq;
        Console.log <- useDeque <- cdq;
    }
}
)kn", "Main::main", {"20", "20", "1", "1", "2", "2", "10", "10"});

    // 301. Dynamic runtime .kar plugin loading (PlaceholderAPI / Minecraft server style)
    {
        const std::string apiSrc = R"kn(
namespace papi;
public contract PlaceholderExpansion {
    embody id (string);
    embody resolve (string) {
        -arg key: string;
    }
}
)kn";
        const std::string pluginSrc = R"kn(
namespace myplugin;
import papi.*;
public class PlayerExpansion {
    contract this public PlaceholderExpansion;
    public id (string) => "player";
    public resolve (string) {
        -arg key: string;
        if key == "name" => return "Steve";
        return "unknown";
    }
}
)kn";
        const std::string hostSrc = R"kn(
namespace server;
import papi.*;
class Server {
    main {
        mod: LoadedModule? = PluginLoader.loadKar <- "build/test_papi_plugin.kar";
        if mod != null {
            Console.log <- mod.name;
            cls: Class? = mod.findClass <- "myplugin.PlayerExpansion";
            if cls == null => cls = mod.findClass <- "PlayerExpansion";
            if cls != null {
                inst: PlaceholderExpansion? = cls.newInstance;
                if inst != null {
                    Console.log <- inst.id;
                    Console.log <- inst.resolve <- "name";
                }
            }
        }
    }
}
)kn";
        // Compile plugin into build/test_papi_plugin.kar
        auto apiU = loadSource("api.kn", apiSrc, 1);
        auto plgU = loadSource("plugin.kn", pluginSrc, 2);
        std::vector<const Program*> pProgs = coreProgs;
        pProgs.push_back(&apiU.program);
        pProgs.push_back(&plgU.program);
        TypeChecker pTc;
        auto pSema = pTc.analyze(pProgs);
        Compiler pComp;
        auto pCres = pComp.compile(pProgs, pSema);
        bool packed = false;
        if (!pSema.hasErrors() && pCres.ok()) {
            kinet::core::KarArchive arch;
            arch.addTextEntry("manifest.json", R"({"name":"PlayerPAPI","version":"1.0.0","entry":"myplugin.PlayerExpansion"})");
            arch.addEntry("classes.kbc", KbcSerializer::serialize(pCres.module));
            packed = arch.writeToFile("build/test_papi_plugin.kar", nullptr);
        }
        t.expectBool("301a. Plugin .kar packed for dynamic loading", packed);
        t.expectVmOutputMulti("301b. Dynamic .kar plugin loading via PluginLoader", {apiSrc, hostSrc}, "Server::main",
                              {"PlayerPAPI", "player", "Steve"});
        std::error_code ec;
        std::filesystem::remove("build/test_papi_plugin.kar", ec);
    }

    // 302. CompileField.set <- method, value and 1-arg set <- value AST template folding
    t.expectVmOutput("302. Mark processor CompileField.set 2-arg and 1-arg forms", R"kn(
import kinet.core.*;
import kinet.io.Console;

*applicate <- Application.FIELD
public mark DoubleSet {}

public mark-processor DoubleSetProcessor {
    compileExecute {
        -arg m: DoubleSet;
        -arg f: CompileField;

        arg: CompileArgument = (CompileArgument.of <- f.type).build;
        mb1: CompileMethodBuilder = f.methodBuilder;
        mb1.setName <- "setScaled$[f.name.capitalize]";
        mb1.appendArguments <- arg;
        mb1.body <- [method] => {
            f.set <- method, ((arg.select <- method) * 2);
        };
        mb1.build.register;

        mb2: CompileMethodBuilder = f.methodBuilder;
        mb2.setName <- "reset$[f.name.capitalize]";
        mb2.body <- [method] => {
            f.set <- 42;
        };
        mb2.build.register;
    }
}

public class Counter {
    *double-set
    public field value: int = 0;

    public class-manage main {
        c: Counter = new Counter;
        c.setScaledValue <- 7;
        Console.log <- c.value;
        c.resetValue;
        Console.log <- c.value;
    }
}
)kn", "Counter::main", {"14", "42"});

    // 303. Incoming<T> synchronous creation, complete, fail, isReady, isFailed, completed, failed
    t.expectVmOutput("303. Incoming: sync new, complete, fail, completed, failed", R"kn(
namespace test;

class Main {
    main {
        p: Incoming<int> = new Incoming<int>;
        Console.log <- p.isReady;
        Console.log <- p.isFailed;
        p.complete <- 42;
        Console.log <- p.isReady;
        Console.log <- p.isFailed;
        Console.log <- p.wait;

        c: Incoming<string> = Incoming.completed <- "ok";
        Console.log <- c.isReady;
        Console.log <- c.wait;

        f: Incoming<int> = Incoming.failed <- "boom";
        Console.log <- f.isReady;
        Console.log <- f.isFailed;
    }
}
)kn", "Main::main", {"false", "false", "true", "false", "42", "true", "ok", "true", "true"});

    // 304. Incoming<T> chaining: then, thenAccept, catchError
    t.expectVmOutput("304. Incoming: then, thenAccept, catchError", R"kn(
namespace test;

class Main {
    main {
        p: Incoming<int> = new Incoming<int>;
        doubled: Incoming<int> = p.then <- [x] => x * 2;
        p.complete <- 21;
        Console.log <- doubled.wait;

        c: Incoming<int> = Incoming.completed <- 7;
        done: Incoming<none> = c.thenAccept <- [v] => {
            Console.log <- "accept:$[v]";
        };
        done.wait;

        f: Incoming<int> = Incoming.failed <- "oops";
        recovered: Incoming<int> = f.catchError <- [err] => 99;
        Console.log <- recovered.wait;
    }
}
)kn", "Main::main", {"42", "accept:7", "99"});

    // 305. Incoming combinators: allOf, anyOf, supplyAsync (default + ThreadPool)
    t.expectVmOutput("305. Incoming: allOf, anyOf, supplyAsync", R"kn(
namespace test;

class Main {
    main {
        pool: ThreadPool = new ThreadPool <- 2;
        Console.log <- pool.size;

        a: Incoming<int> = Incoming.supplyAsync <- [] => 10;
        b: Incoming<int> = Incoming.supplyAsync <- [] => 20, pool;

        both: Incoming<none> = Incoming.allOf <- a, b;
        both.wait;
        Console.log <- (a.wait + b.wait);

        c: Incoming<int> = Incoming.completed <- 55;
        d: Incoming<int> = new Incoming<int>;
        first: Incoming<int> = Incoming.anyOf <- c, d;
        Console.log <- first.wait;
        d.complete <- 66;

        pool.shutdown;
    }
}
)kn", "Main::main", {"2", "30", "55"});

    // 306. ThreadPool submit + *async-thread (dedicated and with pool)
    t.expectVmOutput("306. ThreadPool submit and *async-thread", R"kn(
namespace test;

class Main {
    *async-thread
    async computeDedicated (int) {
        -arg x: int;
        return x + 100;
    }

    main {
        r: Incoming<int> = computeDedicated <- 23;
        Console.log <- r.wait;

        counter: AtomicInt = new AtomicInt <- 0;
        pool: ThreadPool = new ThreadPool <- 2;
        pool.submit <- [] => {
            counter.add <- 5;
        };
        Thread.sleep <- 50;
        pool.shutdown;
        Console.log <- counter.get;
    }
}
)kn", "Main::main", {"123", "5"});

    // 307. Self-assignment of scoped Incoming (no UAF / NullPointerException)
    t.expectVmOutput("307. Self-assignment of scoped Incoming", R"kn(
namespace test;

class Main {
    main {
        scoped res = startAsync;
        res = res;
        Console.log <- wait res;
    }

    async startAsync (int) {
        return 5;
    }
}
)kn", "Main::main", {"5"});

    // 308. Triple-dot chain (...) on Incoming & regular objects, plus double-dot cascade (..)
    t.expectVmOutput("308. Triple-dot chain (...) and cascade (..)", R"kn(
namespace test;

class Calc {
    public add (int) {
        -arg x: int;
        return x + 10;
    }
}

class Main {
    main {
        scoped res = startAsync
            ...then <- [i] => i * 2
            ...then <- [i] => i + 1;
        Console.log <- wait res;

        scoped p = new Incoming<int>;
        p..thenAccept <- [v] => {
            Console.log <- v;
        }
         ..complete <- 42;
        Console.log <- p.wait;

        c = new Calc;
        v = c...add <- 5;
        Console.log <- v;
    }

    async startAsync (int) {
        return 5;
    }
}
)kn", "Main::main", {"11", "42", "42", "15"});

    // 309. Incoming complete/fail return bool, cancel/isCancelled, waitTimeout/orTimeout
    t.expectVmOutput("309. Incoming bool complete, cancel, timeouts", R"kn(
namespace test;

class Main {
    main {
        p: Incoming<int> = new Incoming<int>;
        first: bool = p.complete <- 10;
        second: bool = p.complete <- 20;
        Console.log <- first;
        Console.log <- second;
        Console.log <- p.waitTimeout <- 500;

        c: Incoming<int> = new Incoming<int>;
        wasCancelled: bool = c.cancel;
        Console.log <- wasCancelled;
        Console.log <- c.isCancelled;
        Console.log <- c.isFailed;

        okTimeout: Incoming<int> = (Incoming.completed <- 77).orTimeout <- 500;
        Console.log <- okTimeout.wait;
    }
}
)kn", "Main::main", {"true", "false", "10", "true", "true", "true", "77"});

    // 310. Incoming thenCompose, whenComplete, handle, thenCombine, runAsync with explicit ThreadPool
    t.expectVmOutput("310. Incoming full CompletableFuture API with ThreadPool", R"kn(
namespace test;

class Main {
    main {
        pool: ThreadPool = new ThreadPool <- 2;

        composed: Incoming<int> = (Incoming.completed <- 6)
            .thenCompose <- [x] => (Incoming.completed <- x * 7), pool;
        Console.log <- composed.wait;

        wc: Incoming<int> = (Incoming.completed <- 9)
            .whenComplete <- [v, err] => {
                Console.log <- v;
            }, pool;
        Console.log <- wc.wait;

        failedSrc: Incoming<int> = Incoming.failed <- "boom";
        handled: Incoming<int> = failedSrc
            .handle <- [v, err] => err.len > 0 ? -1 : v, pool;
        Console.log <- handled.wait;

        a: Incoming<int> = Incoming.completed <- 10;
        b: Incoming<int> = Incoming.completed <- 32;
        combined: Incoming<int> = a.thenCombine <- b, [x, y] => x + y, pool;
        Console.log <- combined.wait;

        flag: AtomicInt = new AtomicInt <- 0;
        r: Incoming<none> = Incoming.runAsync <- [] => {
            flag.add <- 1;
        }, pool;
        r.wait;
        Console.log <- flag.get;

        pool.shutdown;
    }
}
)kn", "Main::main", {"42", "9", "9", "-1", "42", "1"});

    // 311. Packed frame toBytes / fromBytes roundtrip (6-byte wire format)
    t.expectVmOutput("311. Packed frame toBytes/fromBytes roundtrip", R"kn(
namespace test;

*packed
frame Packet {
    field size: int;
    field active: bool;
    field flag: bit[1];
    field offset: sbit[12];
}

class Main {
    main {
        p = new Packet {
            size = 123456;
            active = true;
            flag = 1;
            offset = -42;
        };
        raw: ubyte[] = p.toBytes;
        Console.log <- raw.len;
        p2 = Packet.fromBytes <- raw;
        Console.log <- p2.size;
        Console.log <- p2.active;
        Console.log <- p2.flag;
        Console.log <- p2.offset;
    }
}
)kn", "Main::main", {"6", "123456", "true", "1", "-42"});

    // 312. Flexible main in contract (skipped as direct entry, inherited by concrete class)
    t.expectVmOutput("312. Flexible main inherited from contract", R"kn(
namespace test;

contract Runnable {
    main {
        Console.log <- "from-contract";
    }
}

class App {
    contract this public Runnable;
}
)kn", "", {"from-contract"});

    // 313. TcpSocket sendBytes/recvBytes typecheck with packed frame toBytes
    t.expectSema("313. TcpSocket sendBytes/recvBytes with packed frame", R"kn(
namespace test;
import kinet.net.TcpSocket;

*packed
frame Packet {
    field id: int;
    field active: bool;
}

class NetTest {
    main {
        try {
            sock = TcpSocket.connect <- "127.0.0.1", 9000;
            if sock.hasException { return; }
            p = new Packet { id = 7; active = true; };
            n = sock.sendBytes <- p.toBytes;
            if n.hasException { return; }
            buf = sock.recvBytes <- 5;
            if buf.hasException { return; }
            p2 = Packet.fromBytes <- buf;
            sock.close;
            Console.log <- n;
            Console.log <- p2.id;
            sock.suppress;
            n.suppress;
            buf.suppress;
        }
    }
}
)kn", false);

    return t.summary();
}

}

int main(int argc, char** argv) {
    bool useColor = true;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--no-color") useColor = false;
    }

    DiagnosticRenderer renderer(useColor);
    std::vector<LoadedUnit> coreUnits;
    std::vector<const Program*> coreProgs;
    if (!loadAllStdlib(std::filesystem::path(KINET_STDLIB_DIR), renderer, coreUnits, coreProgs)) {
        return EXIT_FAILURE;
    }

    return runTestSuite(coreProgs, useColor);
}
