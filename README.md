# Kinet

A modern statically typed programming language with flow-call syntax (`<-`), tri-color memory management (`safe`, `scoped`, `manual`, `arena`), packed bit-level frames (`*packed`, `bit[N]`, `sbit[N]`), and three execution backends (**VM**, **JIT**, and **LLVM AOT**).

> **Version:** `1.6.0` · **Docs:** Official documentation link coming soon (see [Specification.md](Specification.md) in the meantime).

## Quick Example

```kinet
import kinet.core.Console;

*packed
frame Packet {
    field size: int;
    field active: bool;
    field exists: bit[1];
    field index: sbit[12];
}

*no-gc
class App {
    main {
        p := new Packet {
            size = 10,
            active = true,
            exists = 1,
            index = -3
        };
        Console.log <- "size=$[p.size], bytes=$[sizeOf(Packet)]";
    }
}
```

## Build & Install

Requires CMake 3.20+, Ninja (or Make), and a C++20 compiler.

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j
./build-release/kn_tests
```

Or use the installer script:

```bash
./scripts/install.sh
```

## CLI

```bash
kn init                # scaffold a new project (props.kn + src/main.kn)
kn check src/main.kn   # type-check and verify
kn run src/main.kn     # run on VM (add --jit or --aot)
kn build src/main.kn   # compile
kn doc Console         # inspect stdlib API docs
kn lsp                 # start the built-in LSP server
kn keywords            # print lexer keywords & primitive types
```

## Links

- [Language Specification](Specification.md)
- [Roadmap](ROADMAP.md)
- [IDE Support — VS Code](tools/kinet-vscode)
- [AI Agent Guide](llms.txt)

## License

[MIT](LICENSE)
