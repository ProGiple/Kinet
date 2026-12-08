#pragma once

#include <string_view>

namespace kinet::core {

inline constexpr std::string_view kDefaultPropsKn = R"kn(props ProjectProps {
    prop targetMode {
        link -arg m: any;
        m = TargetMode.VM;
    }

    prop repositories {
        link -arg list: string[];
        list = [];
    }

    prop plugins {
        link -arg list: string[];
        list = [];
    }

    prop depends {
        link -arg list: string[];
        list = [];
    }

    prop entry {
        link -arg e: string;
        e = "App::main";
    }

    prop output {
        link -arg p: string;
        p = "build/app";
    }
}
)kn";

inline constexpr std::string_view kDefaultMainKn = R"kn(import kinet.core.Console;

*no-gc
class App {
    main {
        Console.log <- "Hello, Kinet!";
    }
}
)kn";

inline constexpr std::string_view kDefaultGitignore = R"(.kinet/
build/
*.kbc
)";

inline constexpr std::string_view kDefaultAgentsMd = R"(# Kinet Project Guide for AI Assistants

This project uses the **Kinet** programming language (`.kn` files).

## Essential Syntax Rules
- **Method calls NEVER use `()`**:
  - 0 args: `obj.method`
  - 1+ args: `obj.method <- arg1, arg2;`
  - Example: `Console.log <- "Hello $[name]";`
- **Parameters** are declared inside the method body with `-arg`:
  ```kinet
  public add (int) {
      -arg a: int;
      -arg b: int;
      return a + b;
  }
  ```
- **Variables**: `x: int = 10;` or `x := 10;` (mutable), `lock x := 10;` (immutable).
- **Nullable**: `s: string? = null;`.
- **Inheritance & Overrides**: `parent this public Base;`, `embody this MyContract;`, `public override toString (string) { ... }`.
- **Memory**: `safe` (GC, default), `scoped` (RAII), `manual` (`delete`), `arena <bytes> { ... }`, `*no-gc`.

## Useful CLI Commands
- `kn check src/main.kn` — verify types and syntax
- `kn run src/main.kn` — run on VM (or `--jit` / `--aot`)
- `kn install` — fetch `depends` / `plugins` from GitHub or `repositories`
- `kn doc <Name>` — inspect stdlib API docs (e.g. `kn doc Console`, `kn doc ArrayList`)
- `kn --explain <CODE>` — explain any compiler error code
)";

} // namespace kinet::core
