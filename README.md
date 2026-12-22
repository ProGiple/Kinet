# Kinet

A statically typed programming language with flow-call syntax (`<-`), tri-color memory management (`safe`, `scoped`, `manual`, `arena`), bit-packed frames (`*packed`, `bit[N]`, `sbit[N]`), and three execution backends (**VM**, **JIT**, and **LLVM AOT**).

> **Version:** `1.6.0` · **Docs:** Official documentation coming soon (see [Specification.md](Specification.md) in the meantime).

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
        packet = new Packet {
            size = 10,
            active = true,
            exists = true,
            index = -3
        };
        Console.log <- "size=$[packet.size], bytes=$[sizeOf(Packet)]";
    }
}
```

## Installation

Prebuilt binaries are published on [GitHub Releases](https://github.com/ProGiple/Kinet/releases).

### Linux
**Script (recommended):**
```bash
curl -fsSL https://raw.githubusercontent.com/ProGiple/Kinet/main/scripts/install.sh | bash
```

**Prebuilt archive:**
Download `kinet-<tag>-linux-x64.tar.gz` from [Releases](https://github.com/ProGiple/Kinet/releases), extract it, and add `bin/` to your `PATH`.

**Arch Linux (AUR):**
```bash
yay -S kinet
# or
paru -S kinet
```
*(PKGBUILD is located in [packaging/aur/PKGBUILD](packaging/aur/PKGBUILD).)*

### macOS (Apple Silicon)
Download `kinet-<tag>-macos-arm64.tar.gz` from [Releases](https://github.com/ProGiple/Kinet/releases), extract it, and add `bin/` to your `PATH` (or run `./scripts/install.sh`).

### Windows (x64)
Download `kinet-<tag>-windows-x64-setup.exe` from [Releases](https://github.com/ProGiple/Kinet/releases) and run the installer — it installs `kn.exe`, `stdlib`, sets `KINET_STDLIB_DIR`, and updates `PATH` automatically.

A portable `kinet-<tag>-windows-x64.zip` is also available.

### Build from Source
Requires CMake 3.20+, Ninja (or Make), OpenSSL, libsodium, libxcrypt (Linux), and a C++20 compiler.

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j
./build-release/kn_tests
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
- [VS Code Extension](tools/kinet-vscode)
- [AI Agent Guide](llms.txt)

## License

[MIT](LICENSE)
