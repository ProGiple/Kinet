# Kinet Language Support for VS Code & Antigravity IDE

Provides syntax highlighting, custom `.kn` / `props.kn` file icons, snippets, live `kn check` diagnostics, stdlib/workspace IntelliSense with auto-imports, hover info, go-to-definition, and run/build commands.

## Local Installation (Symlink)

### Antigravity IDE
```bash
mkdir -p ~/.antigravity/extensions
ln -s /home/progiple/CLionProjects/Kinet/tools/kinet-vscode ~/.antigravity/extensions/kinet-lang
```

### VS Code
```bash
mkdir -p ~/.vscode/extensions
ln -s /home/progiple/CLionProjects/Kinet/tools/kinet-vscode ~/.vscode/extensions/kinet-lang
```

Reload the IDE window (`Developer: Reload Window`), and optionally select **Kinet File Icons** in **File Icon Theme** to activate the custom `.kn` and `props.kn` icons.

## Settings
- `kinet.compilerPath` — path to `kn` (auto-detected from `build/release/kn`, `build/kn`, or `PATH`).
- `kinet.stdlibPath` — path to `stdlib/` (auto-detected from workspace).
- `kinet.autoCheckOnSave` — run `kn check` automatically while editing/saving (default `true`).
- `kinet.autoImportStyle` — `"explicit"` (`import pkg.Type;`) or `"wildcard"` (`import pkg.*;`).
