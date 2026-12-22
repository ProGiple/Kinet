#!/usr/bin/env bash
set -euo pipefail

# Kinet Toolchain Installer (Linux / macOS)
# Usage:
#   ./scripts/install.sh [--prefix ~/.kinet] [--repo owner/kinet] [--no-path] [--vscode]
#   curl -fsSL https://raw.githubusercontent.com/<owner>/kinet/main/scripts/install.sh | bash

KINET_HOME="${KINET_HOME:-$HOME/.kinet}"
KINET_REPO="${KINET_REPO:-}"
MODIFY_PATH=1
INSTALL_VSCODE=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)
      KINET_HOME="$2"
      shift 2
      ;;
    --repo)
      KINET_REPO="$2"
      shift 2
      ;;
    --no-path)
      MODIFY_PATH=0
      shift
      ;;
    --vscode)
      INSTALL_VSCODE=1
      shift
      ;;
    -h|--help)
      cat <<EOF
Kinet Toolchain Installer
Options:
  --prefix <dir>   Install directory (default: \$HOME/.kinet)
  --repo <o/r>     GitHub repository for remote release/source install
  --no-path        Do not modify shell rc files or ~/.local/bin
  --vscode         Also link/install the VS Code extension if 'code' is available
EOF
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 1
      ;;
  esac
done

BIN_DIR="$KINET_HOME/bin"
STDLIB_DIR="$KINET_HOME/stdlib"
if [[ -z "$KINET_HOME" || "$KINET_HOME" == "/" ]]; then
  echo "[kinet] Error: unsafe KINET_HOME='$KINET_HOME'" >&2
  exit 1
fi
mkdir -p "$BIN_DIR"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." 2>/dev/null && pwd || true)"

install_from_local_repo() {
  local root="$1"
  local built_kn=""
  if [[ -x "$root/build/release/kn" ]]; then
    built_kn="$root/build/release/kn"
  elif [[ -x "$root/build/kn" ]]; then
    built_kn="$root/build/kn"
  else
    echo "[kinet] Building kn from source in $root..."
    cmake -S "$root" -B "$root/build/release" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$root/build/release" --target kn -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"
    built_kn="$root/build/release/kn"
  fi

  cp "$built_kn" "$BIN_DIR/kn"
  chmod +x "$BIN_DIR/kn"

  rm -rf "$STDLIB_DIR"
  cp -R "$root/stdlib" "$STDLIB_DIR"
  echo "[kinet] Installed kn -> $BIN_DIR/kn"
  echo "[kinet] Installed stdlib -> $STDLIB_DIR"
}

install_from_github() {
  local repo="$1"
  local os arch asset url tmpdir
  os="$(uname -s | tr '[:upper:]' '[:lower:]')"
  arch="$(uname -m)"
  case "$arch" in
    x86_64|amd64) arch="x64" ;;
    aarch64|arm64) arch="arm64" ;;
  esac

  tmpdir="$(mktemp -d)"
  trap 'rm -rf "$tmpdir"' EXIT

  asset="kinet-${os}-${arch}.tar.gz"
  url="https://github.com/${repo}/releases/latest/download/${asset}"

  echo "[kinet] Checking GitHub Release: $url"
  if command -v curl >/dev/null 2>&1 && curl -fsSL "$url" -o "$tmpdir/$asset" 2>/dev/null; then
    tar -xzf "$tmpdir/$asset" -C "$tmpdir"
    if [[ -x "$tmpdir/bin/kn" ]]; then
      cp "$tmpdir/bin/kn" "$BIN_DIR/kn"
    elif [[ -x "$tmpdir/kn" ]]; then
      cp "$tmpdir/kn" "$BIN_DIR/kn"
    else
      echo "[kinet] Error: 'kn' binary not found in release archive." >&2
      exit 1
    fi
    chmod +x "$BIN_DIR/kn"
    if [[ -d "$tmpdir/stdlib" ]]; then
      rm -rf "$STDLIB_DIR"
      cp -R "$tmpdir/stdlib" "$STDLIB_DIR"
    fi
    echo "[kinet] Installed prebuilt release into $KINET_HOME"
    return 0
  fi

  echo "[kinet] Prebuilt release not found; cloning and building from https://github.com/${repo}.git..."
  git clone --depth 1 "https://github.com/${repo}.git" "$tmpdir/src"
  install_from_local_repo "$tmpdir/src"
}

if [[ -n "$REPO_ROOT" && -f "$REPO_ROOT/CMakeLists.txt" && -d "$REPO_ROOT/stdlib/kinet" ]]; then
  install_from_local_repo "$REPO_ROOT"
elif [[ -n "$KINET_REPO" ]]; then
  install_from_github "$KINET_REPO"
else
  echo "[kinet] Error: run inside the Kinet repository or pass --repo <owner/kinet>." >&2
  exit 1
fi

if [[ "$MODIFY_PATH" -eq 1 ]]; then
  mkdir -p "$HOME/.local/bin"
  ln -sf "$BIN_DIR/kn" "$HOME/.local/bin/kn"

  for rc in "$HOME/.bashrc" "$HOME/.zshrc"; do
    if [[ -f "$rc" ]] && ! grep -q "$BIN_DIR" "$rc" 2>/dev/null; then
      printf '\n# Kinet toolchain\nexport PATH="%s:$PATH"\n' "$BIN_DIR" >> "$rc"
    fi
  done
  echo "[kinet] Linked $HOME/.local/bin/kn -> $BIN_DIR/kn"
fi

if [[ "$INSTALL_VSCODE" -eq 1 && -n "$REPO_ROOT" && -d "$REPO_ROOT/tools/kinet-vscode" ]]; then
  mkdir -p "$HOME/.vscode/extensions"
  ln -sfn "$REPO_ROOT/tools/kinet-vscode" "$HOME/.vscode/extensions/kinet-lang"
  echo "[kinet] Linked VS Code extension -> $HOME/.vscode/extensions/kinet-lang"
fi

echo ""
echo "[kinet] Done! Run:"
echo "  kn version"
echo "  kn init my-first-app"
