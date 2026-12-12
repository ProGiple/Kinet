# Kinet Development Roadmap

## Completed (Stages 1 – 7, 193/193 tests passing)
- **Frontend & Core:** Lexer, Pratt Parser, `props.kn` loader (`maxStructuresPerFile`, `disableGC`), `import` (`*`, `#`), strict numeric typing, `as` smart-casting, prohibition of variable shadowing.
- **OOP & Type System:** Family Tree extending (no class diamonds + secondary base vtable specialization), `chain field`, `contract`, `embody`, `sealed`, `lambda-contract`, `template` (duck typing), `enum`, `frame` algebra (`+`/`-`), `*packed` frames (`bit[N]`/`sbit[N]` + `sizeOf`), zero-alloc union types (`||`), `when`/`that` exhaustiveness, `provide`/`provided`/`*auto-providing`, compile-time `phase` & atomic `shared phase` (`PhaseCas`).
- **Memory & Exceptions:** Tri-color incremental Mark-and-Sweep GC + `SlabAllocator`, chunked `arena` + escape analysis, stack-unwinding `throw`/`try` + LIFO `defer` (`always`/`return`/`exception`) + zero-alloc `Exceptional<T>` (`T~`), 24B SSO/Static/Heap `StringFrame` + `$[expr]` interpolation.
- **Compiler & Metaprogramming:** AST constant folding, dead branch elimination, static `arena` pre-sizing, peephole bytecode optimizer (jump-threading + dead-code elimination), binary `.kbc` serializer (`kn build` / `kn run file.kbc`), `lazy` methods (`Lazy<T>`) & `lazy class-manage` locals, `mark-processor` with child target navigation, lambda AST templates, meta-mark composition, `compileFinish`, unified `ReflectTarget`/`TypeMeta`/`FieldMeta`/`MethodMeta`/`ParamMeta` reflection, runtime `Class`/`Types`, typed builders (`CompileArgument`, `methodBuilder`, `fieldBuilder`, `constructorBuilder`, `destructorBuilder`, `classBuilder`), return-type auto-inference, and in-place AST mutations.
- **v0.6.2 Perf & Ergonomics:** Fast VM dispatch (`ip` pointer + fixed `std::array<CallFrame, kMaxCallDepth>` + single-pass processor validation), atomic-refcounted CoW heap strings (`StringFrame`), cascade operator `..`, flow-sensitive `!= null` / `== null` narrowing (including `&&` chains & `else`), value-handle color ergonomics for reflection/compile handles, and standard `*no-gc` `Functional.kn` contracts.

---

## Remaining Stages to v1.0

### Stage 6.1d — Unified Reflection Hierarchy & Typed Builders
- [x] **Shared Read-Only Contracts (`stdlib/kinet/core/Reflect.kn`):**
  - `ReflectTarget` (`name`, `hasMark`, `getMark`, `getMarks`, `markCount`).
  - `TypeMeta` (`fqn`, `namespaceName`, `fields`, `methods`, `constructors`, `parents`, `contracts`, `getField`, `getMethod`, `getMethods`, `isFrame`, `isContract`, `isEnum`, `isSealed`, `isPacked`, `isLock`, `isNoGc`, `sizeOf`).
  - `FieldMeta`, `MethodMeta`, `ParamMeta`.
- [x] **Runtime `Class` & `Types`:**
  - Extend `classOf(...)` to primitives (`int`, `long`, `double`, `bool`, `string`, `none`, `any`).
  - Type combinators on `Class`: `.nullable`, `.array`, `.exceptional`, `.exact`, `.or`, `.atPhase`, plus `Types.tuple`, `Types.bit`, `Types.sbit`.
  - Enums `Access`, `MemoryColor`, `DeferKind`.
- [x] **Typed Builders & `CompileArgument`:**
  - `CompileArgument` (`classOf(...)`, auto-naming `arg0`/`arg1` with collision avoidance, `defaultValue`, `lock`, `link`, `provided`, `memoryColor`, `.select <- method`).
  - `cls.methodBuilder` (`setName`, `setAccess`, `setUnifier`, `setNoGc`, `setOverrideFor`, `requirePhases`, `appendArguments`, `addRequire`, `body` with automatic return-type inference from all `return` statements, `.build.register`).
  - `cls.fieldBuilder` (`setName`, `setType`, `setAccess`, `setMemoryColor`, `setLock`, `setClassManage`, `setInitializer`, `aliasTo` for `chain field`, `addMark`, `.build.register`).
  - `cls.constructorBuilder` (instance + `constructBase` and `class-manage` static initializer) & `cls.destructorBuilder`.
  - Project-level builders in `compileFinish` (`CompileProject`): `classBuilder`, `frameBuilder`, `contractBuilder`, `lambdaContractBuilder`, `templateBuilder`, `enumBuilder`, plus `findClass`, `classesWithMark`, `subtypesOf`.
- [x] **In-Place Mutation:**
  - `method.appendArguments`, `method.addDefer`, `method.replaceBody`, `method.setReturnType`, `cls.removeField`, `cls.removeMethod`, `cls.addContract`, `cls.addParent`.

### Stage 6.2 — Concurrency & Multithreading
- [x] `scoped class Thread` (explicit `.start`, deterministic `join` in `destructor`, `*no-gc` execution without GC safepoints).
- [x] `Channel<T>` (thread-safe MPMC queue enforcing move semantics for `scoped` and `phase` objects + compile-time `use-after-move`).
- [x] `AtomicInt`, `AtomicBool`, `Shared<T>` (atomic ref-counted pointer for `*no-gc`), thread-safe `lazy class-manage` (`OnceLock`), `contract Lock` (`acquire`, `release`, `tryAcquire`), pure-Kinet `SpinLock`, and `*native` `MutexLock` (`std::mutex` with RAII destructor).
- [x] `Tasks.scope` (structured concurrency allowing safe zero-copy `link` borrows across child tasks) and `async` / `wait` (`Incoming<T>`).

### Stage 6.3a — `*runtime` Marks & `runtimeExecute`
- [x] Retention policy: persist `*runtime` mark field values in `.kbc` (`Serializer.hpp`); keep non-`*runtime` marks name-only without field values.
- [x] `runtimeExecute` bootstrap on `mark-processor`: validate `*runtime` mark + target overloads (`Class | RuntimeField | RuntimeMethod | RuntimeParam | ReflectTarget`), execute once at VM start (after `$module_init`, before `main`) ordered by `*order`.
- [x] Runtime mark queries & instantiation: `Types.classesWithMark`, `Class.fieldsWithMark`, `Class.methodsWithMark`, and target-typed `Class.newInstance` (`T?`) for registry/singleton patterns.

### Stage 6.3b — C/C++ FFI & `kn bind`
- [x] Direct plain C `.h`/`.c` parsing into Kinet without bridges (`import "header.h" from cpp;` / `extern "C"` + `RawPointer<T>` + `dlopen`/`dlsym` trampolines).
- [x] Automatic C++ (`.cpp`/`.hpp`) bridge generation via `kn bind` CLI command.

### Stage 6.3c — `kinet.io` & Generic `lambda-contract`
- [x] `kinet.io`: `scoped class File`, `FileReader`, `FileWriter` (`read`, `readAll`, `write`, `append`) with zero-alloc `Exceptional<T>` (`T~`) and `IOException`.
- [x] Generic `lambda-contract` specialization (`Predicate<T>`, `Consumer<T>`, `Supplier<T>`, `UnaryOp<T>`, `BinaryOp<T>`, `Function<T, R>` in `Functional.kn`).

### Stage 6.4a — Full Generic Monomorphization
- [x] Deep AST cloner & type-parameter substitution (`AstCloner.hpp`) for generic `class`, `frame`, `contract`, and `lambda-contract` declarations.
- [x] Monomorphize fields, constructors, methods, layouts, and vtables for concrete instantiations (`Box<int>`, `Box<string>`, `Pair<K, V>`, nested `Box<Pair<int, string>>`, `T[]`, `T?`) with zero collisions and zero leaks.

### Stage 6.4b — `kinet.net.http`
- [x] Non-blocking TCP/HTTP engine (`epoll`/`poll` + zero-copy parser over 24B `StringFrame`).
- [x] `scoped class HttpClient` (keep-alive pool) & `scoped class HttpServer` with reusable per-request `arena`.
- [x] Both routing styles: minimalist (`server.get <- "/ping", ([ctx] => { ... });`) and declarative controllers via `mark-processor` (`*controller`, `*get`, `*post`, `*path`, `*body`).

### Stage 6.5 — Core Standard Library & Release v1.0
- [x] `*native` mark (`Marks.kn`) for stdlib types/methods backed by native VM `HostCall`s.
- [x] `Console.read` (whitespace-delimited like `std::cin`), `Console.readLine` (`std::getline`), `Console.readInt`, `Console.readLong`, `Console.readDouble`, `Console.readBool` (whitespace-delimited).
- [x] `kinet.io`: `scoped class PrintWriter` (`print`, `println`, `flush`, `close`) & `scoped class Scanner` (`hasNext`, `next`, `nextLine`, `nextInt`, `nextLong`, `nextDouble`, `nextBool`, `close`) with auto-close in destructors.
- [x] Java-style standard library (`kinet.util` split into `Collections.kn`, `Math.kn`, `Time.kn`, `Json.kn`):
  - `Collections.kn`: 100% pure-Kinet collections (zero `*native`) over `new T[size]`, `hashCode`, `equals`, `Iterable<T>` & `Iterator<T>`: contracts `Collection<T>`, `List<T>`, `Set<T>`, `Queue<T>`, `Map<K, V>`; single-threaded `ArrayList<T>`, `HashSet<T>`, `HashMap<K, V>`, `ArrayDeque<T>`, `Stack<T>`; thread-safe `ConcurrentList<T>`, `ConcurrentSet<T>`, `ConcurrentMap<K, V>`, `ConcurrentQueue<T>` guarded by `MutexLock`.
  - `Math.kn`: constants (`PI`, `E`, `TAU`, `LN2`, `LN10`, `SQRT2`, `DEG_TO_RAD`, `RAD_TO_DEG`), pure-Kinet utilities (`abs*`, `min*`, `max*`, `clamp*`, `sign*`, `toRadians`, `toDegrees`, `lerp`, `isEven`, `isOdd`, `gcd`, `lcm`, `factorial`), and `*native` libm/RNG (`sqrt`, `cbrt`, `pow`, `exp`, `log*`, `floor`, `ceil`, `round`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `hypot`, `random`).
  - `Time.kn`: pure-Kinet `Duration`, `Instant`, `Stopwatch` + `*native` clock/sleep (`Time.nowMillis`, `Time.nowNanos`, `Time.sleepMillis`).
  - `Json.kn`: 100% pure-Kinet recursive-descent JSON validator/scanner/escaper (`JsonType`, `Json.isValid`, `Json.getString`, `Json.getInt`, `Json.getBool`, `Json.escape`) over `string` (`charAt`, `charCodeAt`, `substring`, `indexOf`, `startsWith`, `endsWith`, `trim`).

### Stage 7 (v1.0) — Dual JIT + AOT Backend
- [x] Extract `libkinet-rt` C-ABI runtime (`libs/kinet-rt`) + native x86-64 JIT (`JitEngine`) + LLVM IR `.ll` AOT compiler & standalone ELF builder (`LlvmAotEmitter`) selectable via `props.kn` (`targetMode = TargetMode.VM | TargetMode.JIT | TargetMode.AOT`) and CLI flags (`--vm`, `--jit`, `--aot`, `--emit-llvm`, `kn build --aot`).
- [x] CMake presets (`CMakePresets.json`: `debug`, `release`, `relwithdebinfo`) and first standalone Kinet console app (`examples/kinet_cli_app.kn`).

---

## Releases v1.4.0 – v1.5.0

### Ergonomics, Memory & FFI (v1.4.0 – v1.5.0)
- [x] **Advisory `*no-gc` & Direct `scoped` Allocation:** Removed global `disableGC` flag; `*no-gc` now acts as an advisory lint (`noGcLint = true`) emitting warnings instead of blocking GC calls, while `equals`/`hashCode`/`toString` and `lambda-contract` calls are permitted inside `*no-gc`. `scoped x = new SafeClass;` allocates directly via `NewObjOwned` without touching the GC heap.
- [x] **Thread-Safe GC:** `VmHeap` protects allocations with `heapMutex_` and traces active thread stacks (`activeCtxs_`), allowing `safe` objects and closures across threads alongside zero-GC `Thread.spawnNoGc` / `arena`.
- [x] **Mutable Lambda Capture:** Local variables captured and mutated across one or more lambdas automatically share a boxed mutable cell without manual wrapper classes.
- [x] **`extern "C"` Constant Library Paths:** `extern "C" [LIB_CONST]` resolves `lock` string constant fields at compile time.
- [x] **Stdlib Updates:** Overloaded `Math.abs`/`min`/`max`/`clamp`/`sign` across numeric types and added `stdlib/kinet/util/Events.kn` (`Event`, `CancellableEvent`, `EventPriority`, `EventListener<E>`, `EventManager`).

### Packaging & Dependency Management (v1.5.0)
- [x] **Extended `props.kn`:** Added `name`, `version`, `kinetVersion`, `kind` (`ProjectKind.App | Library | Plugin`), `resources`, `nativeLibs`, `optLevel`, `gcThreshold`, and `noGcLint`.
- [x] **`.kar` Archives (`KarArchive.hpp`) & `kinet-std.kar`:** `kn pack` bundles `META-INF/manifest.json`, `classes.kbc`, `sources/`, `resources/`, and `native/<os>-<arch>/` into portable `.kar` archives; `kn pack --stdlib` produces immutable `~/.kinet/lib/kinet-std.kar`; `kn run app.kar` executes directly from `classes.kbc`.
- [x] **Smart Package Resolver (`PackageFetcher.hpp`):** `.m2`-style local cache (`~/.kinet/repo/`), `kn pack --install`, automatic resolution for trusted `ProGiple/*` GitHub packages (with cached `trusted.txt` registry), and explicit `prop repositories` enforcement for untrusted sources.