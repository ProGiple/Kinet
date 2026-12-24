# Kinet

A statically typed programming language with flow-call syntax (`<-`), tri-color memory management (`safe`, `scoped`, `manual`, `arena`), bit-packed frames (`*packed`, `bit[N]`, `sbit[N]`), and three execution backends (**VM**, **JIT**, and **LLVM AOT**).

> **Version:** `1.7.0` · **Docs:** Official documentation coming soon (see [Specification.md](Specification.md) in the meantime).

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
**One-line install (recommended):**
```bash
curl -fsSL https://raw.githubusercontent.com/ProGiple/Kinet/main/scripts/install.sh | bash
```

**From a local clone:**
```bash
./scripts/install.sh           # uses existing build-release/kn or builds from source
./scripts/install.sh --vscode  # also links the VS Code extension
```

**Arch Linux (`PKGBUILD`):**
```bash
git clone https://github.com/ProGiple/Kinet.git
cd Kinet/packaging/aur && makepkg -si
```
*(When AUR registrations are open, `yay -S kinet` / `paru -S kinet` apply.)*

**Prebuilt archive:**
Download `kinet-<tag>-linux-x64.tar.gz` or `kinet-<tag>-linux-arm64.tar.gz` from [Releases](https://github.com/ProGiple/Kinet/releases), extract it, and add `bin/` to your `PATH`.

### macOS (Apple Silicon / Intel)
**One-line install (recommended):**
```bash
curl -fsSL https://raw.githubusercontent.com/ProGiple/Kinet/main/scripts/install.sh | bash
```
If no prebuilt archive matches your architecture, the script automatically clones and builds from source (with Homebrew OpenSSL detection).

**Prebuilt archive (Apple Silicon):**
Download `kinet-<tag>-macos-arm64.tar.gz` from [Releases](https://github.com/ProGiple/Kinet/releases), extract it, and add `bin/` to your `PATH`.

### Windows (x64 / ARM64)
**One-line PowerShell install (recommended):**
```powershell
irm https://raw.githubusercontent.com/ProGiple/Kinet/main/scripts/install.ps1 | iex
```

**Setup installer:**
Download `kinet-<tag>-windows-x64-setup.exe` or `kinet-<tag>-windows-arm64-setup.exe` from [Releases](https://github.com/ProGiple/Kinet/releases) and run the installer — it installs `kn.exe`, bundled runtime DLLs, `stdlib`, sets `KINET_STDLIB_DIR`, and updates `PATH` automatically.

Portable `kinet-<tag>-windows-x64.zip` and `kinet-<tag>-windows-arm64.zip` archives are also available.

### Interactive Setup Wizard & Multi-Version Support
Both `scripts/install.sh` (Linux/macOS) and `scripts/install.ps1` (Windows) launch an interactive step-by-step wizard:
1. Pick a version from GitHub Releases (latest 5 shown, scroll with **↑/↓** for older releases, or build from source).
2. Choose the base install directory (default: `~/.kinet`).
3. Choose whether to set it as the active `current` version and update `PATH` / `KINET_STDLIB_DIR`.
4. Confirm and install.

Each version is stored side-by-side in `<KINET_HOME>/versions/<version>/` (similar to JDK installations), with `<KINET_HOME>/current` pointing to the active version.

**Manage versions & script options:**
- List installed versions: `--list` / `-List`
- Switch active version: `--use <ver>` / `-Use <ver>`
- Custom prefix: `--prefix <dir>` / `-Prefix <dir>` (default: `~/.kinet`)
- Specific tag: `--version v1.7.0` / `-Version v1.7.0`
- Force source build: `--source` / `-Source`
- Keep previous active version: `--no-activate` / `-NoActivate`
- Skip interactive wizard: `--yes` / `-Yes`
- Skip PATH / rc edits: `--no-path` / `-NoPath`
- Uninstall one or all versions: `--uninstall [<ver>]` / `-Uninstall [<ver>]`

The Windows `.exe` installer (`packaging/windows/kinet.iss`) also installs side-by-side into `Kinet\versions\<ver>\` and lets you choose the directory and whether to update the active `current` junction and `PATH`.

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
kn install             # fetch & cache Git dependencies declared in props.kn
kn pack                # bundle project into a portable .kar archive
kn check src/main.kn   # type-check and verify
kn run src/main.kn     # run on VM (add --jit or --aot)
kn build src/main.kn   # compile
kn doc Console         # inspect stdlib API docs
kn lsp                 # start the built-in LSP server
kn keywords            # print lexer keywords & primitive types
```

## Dependencies & Git Repositories (`props.kn`)

Kinet supports local paths, `.kar` archives, GitHub shorthands (`github:owner/repo@ref`, `gh:owner/repo@ref`, `owner/repo@ref`), and full Git/HTTPS/SSH URLs in `props.kn`:
- Dependencies are cached in `~/.kinet/repo/` (override with `KINET_REPO_DIR`).
- **Trusted prefixes** (`ProGiple/*` plus entries fetched from `ProGiple/kinet-registry/main/trusted.txt`, cached in `~/.kinet/trusted_cache.txt`) can be resolved **without** explicitly listing them in `prop repositories`.
- Any other remote Git dependency must be explicitly allowed in `prop repositories` in `props.kn` (otherwise `kn install` / build rejects it as untrusted).
- Run `kn install` (or `kn install --update`) to download or update all declared dependencies.

## Links

- [Language Specification](Specification.md)
- [Roadmap](ROADMAP.md)
- [VS Code Extension](tools/kinet-vscode)
- [AI Agent Guide](llms.txt)

## License

[MIT](LICENSE)
