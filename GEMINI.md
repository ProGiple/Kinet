# Kinet Compiler & VM — Project Rules

## Build & Test
- Standard: C++20 (`-std=c++20 -O2 -Wall -Wextra -Wpedantic`, 0 warnings allowed).
- Build CLI binary (`build/kn`):
  ```bash
  g++ -std=c++20 -O2 -Wall -Wextra -Wpedantic \
    -Ilibs/kinet-core/include -Ilibs/kinet-frontend/include \
    -Ilibs/kinet-sema/include -Ilibs/kinet-ir/include -Ilibs/kinet-vm/include \
    -DKINET_STDLIB_DIR="$(pwd)/stdlib" \
    libs/kinet-frontend/src/Lexer.cpp libs/kinet-frontend/src/Parser.cpp \
    libs/kinet-sema/src/TypeChecker.cpp libs/kinet-ir/src/Compiler.cpp \
    libs/kinet-vm/src/Vm.cpp apps/kinet-cli/src/main.cpp -o build/kn
  ```
- Compile & run full test suite (`tests/main.cpp` -> `build/kn_tests`, currently 178/178 passing):
  ```bash
  g++ -std=c++20 -O2 -Wall -Wextra -Wpedantic \
    -Ilibs/kinet-core/include -Ilibs/kinet-frontend/include \
    -Ilibs/kinet-sema/include -Ilibs/kinet-ir/include -Ilibs/kinet-vm/include \
    -DKINET_STDLIB_DIR="$(pwd)/stdlib" \
    libs/kinet-frontend/src/Lexer.cpp libs/kinet-frontend/src/Parser.cpp \
    libs/kinet-sema/src/TypeChecker.cpp libs/kinet-ir/src/Compiler.cpp \
    libs/kinet-vm/src/Vm.cpp tests/main.cpp -o build/kn_tests && ./build/kn_tests
  ```
- Mandatory check after every task: all existing + new tests pass, `liveOwnedAfterRun == 0` (zero leaks), zero compiler warnings.

## Architecture & Language Invariants
- **Flow call syntax:** Method calls NEVER use `()`. Arguments are passed via `obj.method <- a, b;`, zero-arg calls are bare `obj.method`. Parentheses `()` are strictly for grouping, tuples, return type lists, lambdas, and `classOf` / `wordOf` / `nameOf` / `sizeOf`.
- **Three-color memory + `*no-gc`:**
  - `safe` — incremental tri-color Mark-and-Sweep GC + Go-style `SlabAllocator` + Stack Maps (`refRegSlots`, `unionRegSlots`, `refFieldMask`).
  - `scoped` — deterministic RAII destructor + reverse-order `scoped field` cleanup + move semantics.
  - `manual` — explicit `delete`.
  - `arena <size> { ... }` — chunked bump-pointer allocator with escape analysis (`copy` to `safe`, `PromoteArenaObj` move to `scoped`/`manual`/`return`).
  - Inside `*no-gc`, zero GC allocations or safepoints are permitted.
- **No hardcoded marks:** All marks (`*no-gc`, `*packed`, `*setter`, `*full-split`, `*auto-providing`, `*check-require`, `*async-thread`) are implemented in `stdlib/kinet/core/Processors.kn` via `mark-processor`, never hardcoded by string name in `TypeChecker` or `Compiler`.
- **Unified Reflection & Typed Builders (Stage 6.1d+):**
  - Read-only contracts (`ReflectTarget`, `TypeMeta`, `FieldMeta`, `MethodMeta`, `ParamMeta`) are shared between runtime `Class` and compile-time `CompileClass` / `CompileField` / `CompileMethod` / `CompileParam`.
  - Code generation uses `classOf(...)` type objects, `CompileArgument`, typed builders (`methodBuilder`, `fieldBuilder`, `constructorBuilder`, `destructorBuilder`, `classBuilder`), and lambda AST templates (`CodeBlock`, `CodePredicate`, `CodeExpr`) instead of raw code strings.
  - Inside template lambdas, `arg.select <- method` and `field.select <- method` compile directly to local/field register accesses with zero runtime reflection overhead.