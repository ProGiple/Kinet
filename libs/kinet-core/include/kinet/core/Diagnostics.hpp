#pragma once

#include "kinet/core/Span.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace kinet::core {

enum class DiagSeverity : uint8_t {
    Error,
    Warning,
    Note
};

enum class DiagMode : uint8_t {
    Compact,
    Normal,
    Learn
};

struct Diagnostic {
    DiagSeverity severity = DiagSeverity::Error;
    std::string code{};
    std::string message{};
    std::string hint{};
    std::string explanation{};
    std::string suggestion{};
    std::string contextLabel{};
    std::string filename = "<input>";
    Span span{};
    std::optional<Span> secondarySpan{};
    std::string secondaryLabel{};
    std::vector<std::string> stackTrace{};
};

struct PhaseTiming {
    std::string name{};
    double elapsedMs = 0.0;
    std::string detail{};
    bool ok = true;
};

inline size_t levenshteinDistance(std::string_view a, std::string_view b) {
    const size_t n = a.size();
    const size_t m = b.size();
    if (n == 0) return m;
    if (m == 0) return n;
    std::vector<size_t> prev(m + 1), cur(m + 1);
    for (size_t j = 0; j <= m; ++j) prev[j] = j;
    for (size_t i = 1; i <= n; ++i) {
        cur[0] = i;
        for (size_t j = 1; j <= m; ++j) {
            const size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
        }
        std::swap(prev, cur);
    }
    return prev[m];
}

class Ansi {
public:
    explicit Ansi(bool enabled = true) noexcept : enabled_(enabled) {}

    std::string_view reset()   const noexcept { return enabled_ ? "\033[0m" : ""; }
    std::string_view bold()    const noexcept { return enabled_ ? "\033[1m" : ""; }
    std::string_view dim()     const noexcept { return enabled_ ? "\033[2m" : ""; }
    std::string_view red()     const noexcept { return enabled_ ? "\033[38;5;203m" : ""; }
    std::string_view green()   const noexcept { return enabled_ ? "\033[38;5;114m" : ""; }
    std::string_view yellow()  const noexcept { return enabled_ ? "\033[38;5;221m" : ""; }
    std::string_view cyan()    const noexcept { return enabled_ ? "\033[38;5;81m" : ""; }
    std::string_view magenta() const noexcept { return enabled_ ? "\033[38;5;177m" : ""; }
    std::string_view blue()    const noexcept { return enabled_ ? "\033[38;5;75m" : ""; }
    std::string_view gray()    const noexcept { return enabled_ ? "\033[38;5;244m" : ""; }

private:
    bool enabled_ = true;
};

class DiagnosticRenderer {
public:
    explicit DiagnosticRenderer(bool useColor = true, DiagMode mode = DiagMode::Normal) noexcept
        : c_(useColor), mode_(mode) {}

    void setMode(DiagMode mode) noexcept { mode_ = mode; }
    DiagMode mode() const noexcept { return mode_; }

    std::string render(const Diagnostic& diag, std::string_view source) const {
        std::ostringstream out;

        std::string_view sevColor = c_.red();
        std::string_view sevLabel = "error";
        if (diag.severity == DiagSeverity::Warning) {
            sevColor = c_.yellow();
            sevLabel = "warning";
        } else if (diag.severity == DiagSeverity::Note) {
            sevColor = c_.cyan();
            sevLabel = "note";
        }

        const uint32_t lineNo = std::max<uint32_t>(1, diag.span.line);
        const uint32_t colNo = std::max<uint32_t>(1, diag.span.column);

        if (mode_ == DiagMode::Compact) {
            out << c_.cyan() << diag.filename << ":" << lineNo << ":" << colNo << c_.reset() << ": "
                << c_.bold() << sevColor << sevLabel;
            if (!diag.code.empty()) out << "[" << diag.code << "]";
            out << c_.reset() << ": " << diag.message << "\n";
            return out.str();
        }

        out << c_.bold() << sevColor << sevLabel;
        if (!diag.code.empty()) {
            out << "[" << diag.code << "]";
        }
        out << c_.reset() << c_.bold() << ": " << diag.message << c_.reset() << "\n";

        uint32_t maxLine = lineNo + 1;
        if (diag.secondarySpan) maxLine = std::max(maxLine, diag.secondarySpan->line);
        const size_t gutterWidth = std::to_string(maxLine).size();
        const std::string pad(gutterWidth, ' ');

        out << c_.blue() << pad << " ╭─▶ " << c_.reset()
            << c_.cyan() << diag.filename << ":" << lineNo << ":" << colNo << c_.reset();
        if (!diag.contextLabel.empty()) {
            out << c_.gray() << " (" << diag.contextLabel << ")" << c_.reset();
        }
        out << "\n";

        if (!source.empty()) {
            const uint32_t totalLines = countLines(source);
            out << c_.blue() << pad << " │" << c_.reset() << "\n";

            if (lineNo > 1) {
                const std::string_view prevLine = extractLine(source, lineNo - 1);
                out << c_.gray() << std::setw(static_cast<int>(gutterWidth)) << (lineNo - 1)
                    << c_.blue() << " │ " << c_.reset() << c_.dim() << prevLine << c_.reset() << "\n";
            }

            const std::string_view srcLine = extractLine(source, lineNo);
            out << c_.blue() << std::setw(static_cast<int>(gutterWidth)) << lineNo
                << " │ " << c_.reset() << srcLine << "\n";

            const size_t caretOffset = (colNo > 0) ? static_cast<size_t>(colNo - 1) : 0;
            const size_t caretLen = std::max<size_t>(1, std::min<size_t>(
                diag.span.length > 0 ? diag.span.length : 1,
                srcLine.size() > caretOffset ? (srcLine.size() - caretOffset) : 1));

            out << c_.blue() << pad << " │ " << c_.reset();
            for (size_t i = 0; i < caretOffset; ++i) {
                out << ((i < srcLine.size() && srcLine[i] == '\t') ? '\t' : ' ');
            }
            out << c_.bold() << sevColor;
            for (size_t i = 0; i < caretLen; ++i) out << '^';
            out << " " << diag.message << c_.reset() << "\n";

            if (lineNo < totalLines) {
                const std::string_view nextLine = extractLine(source, lineNo + 1);
                out << c_.gray() << std::setw(static_cast<int>(gutterWidth)) << (lineNo + 1)
                    << c_.blue() << " │ " << c_.reset() << c_.dim() << nextLine << c_.reset() << "\n";
            }

            if (diag.secondarySpan && diag.secondarySpan->line > 0 && diag.secondarySpan->line != lineNo) {
                const uint32_t secLine = diag.secondarySpan->line;
                const uint32_t secCol = std::max<uint32_t>(1, diag.secondarySpan->column);
                const std::string_view secText = extractLine(source, secLine);
                out << c_.blue() << pad << " ⋮" << c_.reset() << "\n";
                out << c_.blue() << std::setw(static_cast<int>(gutterWidth)) << secLine
                    << " │ " << c_.reset() << secText << "\n";
                out << c_.blue() << pad << " │ " << c_.reset();
                const size_t secOff = static_cast<size_t>(secCol - 1);
                const size_t secLen = std::max<size_t>(1, std::min<size_t>(
                    diag.secondarySpan->length > 0 ? diag.secondarySpan->length : 1,
                    secText.size() > secOff ? (secText.size() - secOff) : 1));
                for (size_t i = 0; i < secOff; ++i) {
                    out << ((i < secText.size() && secText[i] == '\t') ? '\t' : ' ');
                }
                out << c_.cyan();
                for (size_t i = 0; i < secLen; ++i) out << '~';
                if (!diag.secondaryLabel.empty()) out << " " << diag.secondaryLabel;
                out << c_.reset() << "\n";
            }
        }

        if (!diag.stackTrace.empty()) {
            out << c_.blue() << pad << " │ " << c_.reset()
                << c_.bold() << c_.magenta() << "stack trace:" << c_.reset() << "\n";
            for (size_t i = 0; i < diag.stackTrace.size(); ++i) {
                out << c_.blue() << pad << " │   " << c_.reset()
                    << c_.gray() << "#" << i << " " << c_.reset()
                    << diag.stackTrace[i] << "\n";
            }
        }

        const std::string exp = diag.explanation.empty() ? inferExplanation(diag.message) : diag.explanation;
        const std::string sug = !diag.suggestion.empty() ? diag.suggestion
                              : (!diag.hint.empty() ? diag.hint : inferHint(diag.message));

        if (mode_ == DiagMode::Learn && !exp.empty()) {
            out << c_.blue() << pad << " │ " << c_.reset() << "\n";
            out << c_.blue() << pad << " │ " << c_.reset()
                << c_.bold() << c_.cyan() << "EXPLANATION" << c_.reset() << "\n";
            out << c_.blue() << pad << " │   " << c_.reset() << exp << "\n";
        }

        if (!sug.empty()) {
            out << c_.blue() << pad << " ╰─ " << c_.reset()
                << c_.bold() << c_.green() << (mode_ == DiagMode::Learn ? "SUGGESTION" : "hint") << c_.reset()
                << ": " << sug << "\n";
        } else {
            out << c_.blue() << pad << " ╰───" << c_.reset() << "\n";
        }

        if (mode_ == DiagMode::Learn && !diag.code.empty()) {
            out << c_.gray() << pad << "    run `kn --explain " << diag.code << "` for full reference"
                << c_.reset() << "\n";
        }

        return out.str();
    }

    std::string renderPipelineBanner(std::string_view targetName,
                                     const std::vector<PhaseTiming>& phases,
                                     bool debugMode = false) const {
        std::ostringstream out;
        double totalMs = 0.0;
        for (const auto& p : phases) totalMs += p.elapsedMs;

#ifndef KINET_VERSION
#define KINET_VERSION "1.0.0"
#endif

        const std::string targetLabel = (targetName.size() > 15)
            ? (std::string(targetName.substr(0, 13)) + "..")
            : std::string(targetName);
        out << c_.bold() << c_.magenta() << "╭──────────────────────────────────────────────────────────╮\n"
            << "│" << c_.reset() << c_.bold() << c_.cyan() << "  ⚡ KINET COMPILER & VM" << c_.reset()
            << c_.gray() << "  v" << KINET_VERSION << "  " << (debugMode ? "[DEBUG] " : "        ")
            << "target: " << std::left << std::setw(15) << targetLabel << std::right
            << c_.bold() << c_.magenta() << "│\n"
            << "├──────────────────────────────────────────────────────────┤" << c_.reset() << "\n";

        for (const auto& p : phases) {
            out << c_.magenta() << "│ " << c_.reset()
                << (p.ok ? c_.green() : c_.red()) << (p.ok ? "● " : "✖ ") << c_.reset()
                << c_.bold() << std::left << std::setw(7) << p.name << std::right << c_.reset()
                << c_.gray() << " │ " << c_.reset()
                << std::left << std::setw(31) << p.detail.substr(0, 31) << std::right
                << c_.cyan() << std::setw(8) << std::fixed << std::setprecision(2) << p.elapsedMs << " ms "
                << c_.magenta() << "│" << c_.reset() << "\n";
        }

        out << c_.magenta() << "╰──────────────────────────────────────────────────────────╯" << c_.reset()
            << " " << c_.dim() << "total " << std::fixed << std::setprecision(2) << totalMs << " ms"
            << c_.reset() << "\n";
        return out.str();
    }

    static std::string explainCode(std::string_view code) {
        if (code == "E0000") {
            return "E0000 (I/O Error): Failed to open a Kinet source file or stdlib module.\n"
                   "Check the file path, permissions, and that KINET_STDLIB_DIR points to stdlib/.";
        }
        if (code == "E0001") {
            return "E0001 (Lexical Error): Unexpected character or unterminated literal/comment.\n"
                   "Verify string quotes, multiline `\"\"\"...\"\"\"` delimiters, and block comments `/* ... */`.";
        }
        if (code == "E1001") {
            return "E1001 (Syntax Error): Unexpected token while parsing Kinet grammar.\n"
                   "Remember: method calls never use `()` — use `method <- arg1, arg2;` or bare `method`.";
        }
        if (code == "E2001") {
            return "E2001 (Semantic / Type Error): Type mismatch, memory-color violation, exhaustiveness failure,\n"
                   "or unhandled check-required exception. Run with `--diag=learn` for inline explanations.";
        }
        if (code == "E3001") {
            return "E3001 (IR Codegen Error): Validated AST node could not be lowered to register bytecode.";
        }
        if (code == "E4001") {
            return "E4001 (VM Runtime Error): Unhandled runtime trap (require/ensure failure, out-of-bounds,\n"
                   "division by zero, illegal free, or null dereference). Inspect the attached stack trace.";
        }
        return "Unknown diagnostic code '" + std::string(code) + "'. Known codes: E0000, E0001, E1001, E2001, E3001, E4001.";
    }

    static std::string inferExplanation(std::string_view message) {
        if (message.find("Negative exponent in integer power") != std::string_view::npos) {
            return "Integer exponentiation (`a ** b`) requires a non-negative exponent (`b >= 0`). Note that `**` is right-associative (`a ** b ** c` = `a ** (b ** c)`) and signed 64-bit integer overflow wraps into negative values.";
        }
        if (message.find("division by zero") != std::string_view::npos ||
            message.find("Divide by zero") != std::string_view::npos ||
            message.find("ArithmeticException") != std::string_view::npos) {
            return "An arithmetic trap occurred (integer division/modulo by zero or signed overflow).";
        }
        if (message.find("StackOverflowError") != std::string_view::npos ||
            message.find("stack overflow") != std::string_view::npos ||
            message.find("call depth") != std::string_view::npos) {
            return "The call stack exceeded its maximum depth, usually due to unbounded recursion.";
        }
        if (message.find("OutOfMemoryError") != std::string_view::npos) {
            return "The VM could not allocate enough memory for an object or array.";
        }
        if (message.find("RequireMaskThrownException") != std::string_view::npos ||
            message.find("EnsureMaskThrownException") != std::string_view::npos) {
            return "A `require` or `ensure` contract condition evaluated to `false` at runtime.";
        }
        if (message.find("IllegalStateException") != std::string_view::npos ||
            message.find("PhaseConflictException") != std::string_view::npos) {
            return "An object was used in an invalid runtime state or lifecycle phase.";
        }
        if (message.find("Double free") != std::string_view::npos ||
            message.find("Use after free") != std::string_view::npos ||
            message.find("invalid free") != std::string_view::npos) {
            return "A `manual` or `scoped` heap object was freed more than once or accessed after `delete`.";
        }
        if (message.find("IOException") != std::string_view::npos ||
            message.find("HttpException") != std::string_view::npos) {
            return "An I/O or network operation failed at runtime.";
        }
        if (message.find("NumberFormatException") != std::string_view::npos) {
            return "Enter a valid numeric token (or read as string via `Console.read` / `Scanner.next` first).";
        }
        if (message.find("FormatException") != std::string_view::npos) {
            return "Enter a valid boolean value: `true`, `false`, `1`, or `0`.";
        }
        if (message.find("IndexOutOfBoundsException") != std::string_view::npos) {
            return "Check collection/array bounds (`0 ..< arr.len`) before indexing.";
        }
        if (message.find("NullPointerException") != std::string_view::npos) {
            return "Check for `null` with `if obj != null { ... }` or use null-safe `obj?member` / `??`.";
        }
        if (message.find("cannot use '()'") != std::string_view::npos) {
            return "In Kinet, parentheses `()` are reserved for grouping, tuples, and return type lists. Method arguments flow via `<-`.";
        }
        if (message.find("non-GC object to 'safe'") != std::string_view::npos ||
            message.find("Cannot move 'safe'") != std::string_view::npos) {
            return "Kinet enforces strict three-color memory isolation (`safe` GC heap vs `scoped`/`manual` owned heap). Crossing colors requires explicit `copy`.";
        }
        if (message.find("scoped class") != std::string_view::npos) {
            return "A `scoped class` owns deterministic resources with a `destructor` and is forbidden from escaping into GC-managed (`safe`) memory.";
        }

        if (message.find("chain field") != std::string_view::npos) {
            return "A `chain field` must alias an existing field with exact matching type, memory color, and `lock` status: `chain field x = Base.x;`.";
        }
        if (message.find("Non-exhaustive 'when'") != std::string_view::npos) {
            return "When matching a `sealed` hierarchy or `enum` without an `other` branch, every subtype or enum variant must be handled.";
        }
        if (message.find("Unreachable 'when' branch") != std::string_view::npos) {
            return "Kinet evaluates `when` branches strictly top-to-bottom. A branch after `other` or duplicating an earlier unguarded pattern can never execute.";
        }
        if (message.find("Family Tree") != std::string_view::npos || message.find("diamond") != std::string_view::npos) {
            return "Kinet uses Family Tree extending: a class may inherit from multiple independent classes, but two parent classes cannot share a common class ancestor. Extract shared API into a `contract`.";
        }
        if (message.find("full-split") != std::string_view::npos) {
            return "With `*full-split`, the number of unpacking targets must exactly match the tuple arity so no trailing sub-tuple is silently formed.";
        }
        if (message.find("Unhandled check-required exception") != std::string_view::npos) {
            return "`CheckedException` subclasses and exceptions marked `*check-require` must be explicitly handled in `try` or propagated via `T~`.";
        }
        if (message.find("arena") != std::string_view::npos || message.find("Arena") != std::string_view::npos) {
            return "Objects allocated inside `arena <size> { ... }` are bulk-freed on exit. Moving them out requires explicit `copy` or ownership transfer (`move`) into an outer `scoped`/`manual` variable.";
        }
        if (message.find("*packed") != std::string_view::npos || message.find("bit[") != std::string_view::npos) {
            return "`*packed` frames pack scalar integers, `bool`, `bit[N]`, and `sbit[N]` (1..64 bits) linearly without padding. Strings and reference fields are forbidden.";
        }
        if (message.find("provided") != std::string_view::npos || message.find("provide") != std::string_view::npos) {
            return "`provided` arguments are injected implicitly from an enclosing `provide { ... }` block or parent `provided`/`*auto-providing` method.";
        }
        if (message.find("Phase") != std::string_view::npos || message.find("phase") != std::string_view::npos) {
            return "Kinet tracks object lifecycle phases statically (`Obj@Phase`). Every method call must match the allowed entry phase, loops must preserve phase invariants, and `scoped` phased objects must reach a terminal phase before leaving scope.";
        }
        return {};
    }

    static std::string inferHint(std::string_view message) {
        if (message.find("Negative exponent in integer power") != std::string_view::npos) {
            return "Ensure the exponent is >= 0 (use `double` `Math.pow` for negative exponents, or parenthesize `(a ** b) ** c` and guard against `int` overflow in `a ** b ** c`).";
        }
        if (message.find("division by zero") != std::string_view::npos ||
            message.find("Divide by zero") != std::string_view::npos ||
            message.find("ArithmeticException") != std::string_view::npos) {
            return "Check that the divisor is non-zero (`if divisor != 0`) before `/` or `%`.";
        }
        if (message.find("StackOverflowError") != std::string_view::npos ||
            message.find("stack overflow") != std::string_view::npos ||
            message.find("call depth") != std::string_view::npos) {
            return "Verify the recursion base case and ensure recursive calls make progress toward termination.";
        }
        if (message.find("OutOfMemoryError") != std::string_view::npos) {
            return "Check array/collection sizes for negative or huge values, or release `manual` allocations.";
        }
        if (message.find("RequireMaskThrownException") != std::string_view::npos ||
            message.find("EnsureMaskThrownException") != std::string_view::npos) {
            return "Check the arguments or postconditions against the method's `require` / `ensure` clauses.";
        }
        if (message.find("IllegalStateException") != std::string_view::npos ||
            message.find("PhaseConflictException") != std::string_view::npos) {
            return "Ensure the object is in the required state/phase before invoking this operation.";
        }
        if (message.find("Double free") != std::string_view::npos ||
            message.find("Use after free") != std::string_view::npos ||
            message.find("invalid free") != std::string_view::npos) {
            return "Avoid calling `delete` twice on the same `manual` pointer or reading it after `delete`.";
        }
        if (message.find("IOException") != std::string_view::npos) {
            return "Verify the file path and permissions, or handle `T~` / `try` around the I/O call.";
        }
        if (message.find("HttpException") != std::string_view::npos) {
            return "Verify the URL, port, and network connectivity, or handle `HttpResponse~`.";
        }
        if (message.find("NumberFormatException") != std::string_view::npos) {
            return "Enter a valid numeric token (or read as string via `Console.read` / `Scanner.next` first).";
        }
        if (message.find("FormatException") != std::string_view::npos) {
            return "Enter a valid boolean value: `true`, `false`, `1`, or `0`.";
        }
        if (message.find("IndexOutOfBoundsException") != std::string_view::npos) {
            return "Check collection/array bounds (`0 ..< arr.len`) before indexing.";
        }
        if (message.find("NullPointerException") != std::string_view::npos) {
            return "Check for `null` with `if obj != null { ... }` or use null-safe `obj?member` / `??`.";
        }
        if (message.find("cannot use '()'") != std::string_view::npos) {
            return "Use flow-call syntax: `method <- arg1, arg2;` or omit `()` for zero-argument calls.";
        }
        if (message.find("Cannot pass non-GC object to 'safe'") != std::string_view::npos ||
            message.find("Cannot assign non-GC object to 'safe'") != std::string_view::npos) {
            return "Use explicit `copy` to clone across memory colors, or mark the method `*no-gc` to borrow via `link`.";
        }
        if (message.find("Cannot move 'safe'") != std::string_view::npos) {
            return "Wrap the value with `copy` before moving it into a `scoped` variable.";
        }
        if (message.find("scoped class") != std::string_view::npos) {
            return "Declare the variable as `scoped` (or inside a `*no-gc` method where `scoped` is the default).";
        }
        if (message.find("use explicit 'as'") != std::string_view::npos) {
            return "Kinet forbids implicit numeric widening between variables. Cast explicitly: `a as double`.";
        }
        if (message.find("Cannot assign to 'lock'") != std::string_view::npos ||
            message.find("Cannot modify 'lock'") != std::string_view::npos) {
            return "Remove `lock` (or the mark that sets `isLock`) if mutation is intended.";
        }
        if (message.find("Unhandled") != std::string_view::npos &&
            message.find("exception") != std::string_view::npos) {
            return "Handle the exception inside a `try ex { ... }` block or propagate it via `Exceptional<T>` (`T~`).";
        }
        if (message.find("Required check missing") != std::string_view::npos) {
            return "Inspect the variable in `if` / `try` or handle it (`.hasException`, `.get`, `.suppress`, `.print`, `.throw`) before leaving scope.";
        }
        if (message.find("Ambiguous type") != std::string_view::npos) {
            return "Add an explicit `import pkg.File#!Type;` to disambiguate wildcard imports.";
        }
        if (message.find("Family Tree") != std::string_view::npos || message.find("diamond") != std::string_view::npos) {
            return "Turn the shared base class into a `contract` (diamond inheritance is allowed for contracts).";
        }
        if (message.find("chain field") != std::string_view::npos) {
            return "A `chain field` must alias an existing field with exact matching type, memory color, and `lock` status: `chain field x = Base.x;`.";
        }
        if (message.find("Non-exhaustive 'when'") != std::string_view::npos) {
            return "Add the missing case(s) or a fallback `other { ... };` branch.";
        }
        return {};
    }

private:
    static uint32_t countLines(std::string_view source) noexcept {
        uint32_t lines = 1;
        for (char c : source) {
            if (c == '\n') ++lines;
        }
        return lines;
    }

    static std::string_view extractLine(std::string_view source, uint32_t targetLine) noexcept {
        uint32_t curLine = 1;
        for (size_t i = 0; i < source.size(); ++i) {
            if (curLine == targetLine) {
                size_t end = source.find('\n', i);
                if (end == std::string_view::npos) end = source.size();
                if (end > i && source[end - 1] == '\r') --end;
                return source.substr(i, end - i);
            }
            if (source[i] == '\n') ++curLine;
        }
        return {};
    }

    Ansi c_;
    DiagMode mode_ = DiagMode::Normal;
};

}
