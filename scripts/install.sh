#!/usr/bin/env bash
set -euo pipefail

# Kinet Toolchain Installer & Version Manager (Linux / macOS)
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/ProGiple/Kinet/main/scripts/install.sh | bash
#   ./scripts/install.sh [options]

KINET_HOME="${KINET_HOME:-$HOME/.kinet}"
KINET_REPO="${KINET_REPO:-ProGiple/Kinet}"
KINET_VERSION="${KINET_VERSION:-}"
FORCE_SOURCE=0
MODIFY_PATH=1
ACTIVATE=1
INSTALL_VSCODE=0
ASSUME_YES=0
ACTION="install"
ACTION_ARG=""
VERSION_EXPLICIT=0
PREFIX_EXPLICIT=0
NO_PATH_EXPLICIT=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)
      KINET_HOME="$2"
      PREFIX_EXPLICIT=1
      shift 2
      ;;
    --repo)
      KINET_REPO="$2"
      shift 2
      ;;
    --version)
      KINET_VERSION="$2"
      VERSION_EXPLICIT=1
      shift 2
      ;;
    --source)
      FORCE_SOURCE=1
      VERSION_EXPLICIT=1
      shift
      ;;
    --no-path)
      MODIFY_PATH=0
      NO_PATH_EXPLICIT=1
      shift
      ;;
    --no-activate)
      ACTIVATE=0
      shift
      ;;
    --vscode)
      INSTALL_VSCODE=1
      shift
      ;;
    -y|--yes)
      ASSUME_YES=1
      shift
      ;;
    --list)
      ACTION="list"
      shift
      ;;
    --use)
      ACTION="use"
      ACTION_ARG="$2"
      shift 2
      ;;
    --uninstall)
      ACTION="uninstall"
      if [[ $# -ge 2 && "${2:0:1}" != "-" ]]; then
        ACTION_ARG="$2"
        shift 2
      else
        shift
      fi
      ;;
    -h|--help)
      cat <<EOF
Kinet Toolchain Installer & Version Manager (Linux / macOS)
Options:
  --prefix <dir>       Base install directory (default: \$HOME/.kinet)
  --repo <o/r>         GitHub repository (default: ProGiple/Kinet)
  --version <tag>      Specific release tag to install (e.g. v1.7.0)
  --source             Build from source instead of downloading a prebuilt release
  --no-path            Do not modify shell rc files or ~/.local/bin
  --no-activate        Install side-by-side without switching 'current'
  --vscode             Link the VS Code extension when installing from a local repo
  -y, --yes            Skip interactive setup wizard and use defaults
  --list               List installed Kinet versions
  --use <ver>          Switch active 'current' version to an installed version
  --uninstall [<ver>]  Remove a specific version, or all versions if omitted
EOF
      exit 0
      ;;
    *)
      echo "[kinet] Unknown option: $1" >&2
      exit 1
      ;;
  esac
done

normalize_ver() {
  local v="$1"
  v="${v#v}"
  v="${v#V}"
  echo "$v"
}

validate_home() {
  if [[ -z "$KINET_HOME" || "$KINET_HOME" == "/" ]]; then
    echo "[kinet] Error: unsafe KINET_HOME='$KINET_HOME'" >&2
    exit 1
  fi
}

expand_path() {
  local p="$1"
  case "$p" in
    "~") echo "$HOME" ;;
    "~/"*) echo "$HOME/${p:2}" ;;
    *) echo "$p" ;;
  esac
}

validate_home

# Colors (disabled if NO_COLOR is set or tty unavailable)
if [[ -z "${NO_COLOR:-}" && ( -t 1 || -w /dev/tty ) ]]; then
  C_RESET=$'\033[0m'
  C_BOLD=$'\033[1m'
  C_DIM=$'\033[2m'
  C_CYAN=$'\033[36m'
  C_GREEN=$'\033[32m'
  C_YELLOW=$'\033[33m'
else
  C_RESET="" C_BOLD="" C_DIM="" C_CYAN="" C_GREEN="" C_YELLOW=""
fi

has_tty() {
  [[ "$ASSUME_YES" -eq 0 ]] && ( : </dev/tty ) 2>/dev/null && ( : >/dev/tty ) 2>/dev/null
}

update_current_link() {
  local ver="$1"
  local target="$KINET_HOME/versions/$ver"
  if [[ ! -d "$target" ]]; then
    echo "[kinet] Error: version '$ver' is not installed in $KINET_HOME/versions" >&2
    exit 1
  fi
  ln -sfn "$target" "$KINET_HOME/current"
  echo "[kinet] Active version set to ${C_GREEN}${ver}${C_RESET} ($KINET_HOME/current -> $target)"
}

update_shell_path() {
  local cur_bin="$KINET_HOME/current/bin"
  local cur_stdlib="$KINET_HOME/current/stdlib"
  mkdir -p "$HOME/.local/bin"
  if [[ -x "$cur_bin/kn" ]]; then
    ln -sf "$cur_bin/kn" "$HOME/.local/bin/kn"
  fi
  for rc in "$HOME/.bashrc" "$HOME/.zshrc" "$HOME/.profile"; do
    if [[ -f "$rc" ]]; then
      if ! grep -q "KINET_HOME=" "$rc" 2>/dev/null; then
        cat >> "$rc" <<EOF

# Kinet toolchain
export KINET_HOME="$KINET_HOME"
export KINET_STDLIB_DIR="\$KINET_HOME/current/stdlib"
export PATH="\$KINET_HOME/current/bin:\$PATH"
EOF
      fi
    fi
  done
  echo "[kinet] Linked $HOME/.local/bin/kn -> $cur_bin/kn"
}

list_installed() {
  local versions_dir="$KINET_HOME/versions"
  local active=""
  if [[ -L "$KINET_HOME/current" ]]; then
    active="$(basename "$(readlink "$KINET_HOME/current")")"
  fi
  echo "${C_BOLD}Installed Kinet versions in $KINET_HOME/versions:${C_RESET}"
  if [[ ! -d "$versions_dir" ]]; then
    echo "  (none)"
    return 0
  fi
  local count=0
  for d in "$versions_dir"/*; do
    [[ -d "$d" ]] || continue
    local name
    name="$(basename "$d")"
    if [[ "$name" == "$active" ]]; then
      echo "  ${C_GREEN}* $name${C_RESET} (active)"
    else
      echo "    $name"
    fi
    count=$((count + 1))
  done
  if [[ "$count" -eq 0 ]]; then
    echo "  (none)"
  fi
}

if [[ "$ACTION" == "list" ]]; then
  list_installed
  exit 0
fi

if [[ "$ACTION" == "use" ]]; then
  target_ver="$(normalize_ver "$ACTION_ARG")"
  update_current_link "$target_ver"
  if [[ "$MODIFY_PATH" -eq 1 ]]; then
    update_shell_path
  fi
  exit 0
fi

if [[ "$ACTION" == "uninstall" ]]; then
  if [[ -n "$ACTION_ARG" ]]; then
    target_ver="$(normalize_ver "$ACTION_ARG")"
    rm -rf "$KINET_HOME/versions/$target_ver"
    echo "[kinet] Removed version $target_ver from $KINET_HOME/versions"
    if [[ -L "$KINET_HOME/current" && "$(basename "$(readlink "$KINET_HOME/current")")" == "$target_ver" ]]; then
      rm -f "$KINET_HOME/current"
      echo "[kinet] Cleared active 'current' link (was pointing to $target_ver)"
    fi
  else
    rm -rf "$KINET_HOME/versions" "$KINET_HOME/current" "$KINET_HOME/bin/kn" "$KINET_HOME/stdlib"
    if [[ -L "$HOME/.local/bin/kn" ]]; then
      rm -f "$HOME/.local/bin/kn"
    fi
    echo "[kinet] Removed Kinet versions from $KINET_HOME"
  fi
  exit 0
fi

SCRIPT_SOURCE="${BASH_SOURCE[0]:-}"
SCRIPT_DIR=""
REPO_ROOT=""
if [[ -n "$SCRIPT_SOURCE" && -f "$SCRIPT_SOURCE" ]]; then
  SCRIPT_DIR="$(cd "$(dirname "$SCRIPT_SOURCE")" && pwd)"
  REPO_ROOT="$(cd "$SCRIPT_DIR/.." 2>/dev/null && pwd || true)"
fi

IS_LOCAL_REPO=0
if [[ -n "$REPO_ROOT" && -f "$REPO_ROOT/CMakeLists.txt" && -d "$REPO_ROOT/stdlib/kinet" ]]; then
  IS_LOCAL_REPO=1
fi

detect_os() {
  local raw
  raw="$(uname -s | tr '[:upper:]' '[:lower:]')"
  case "$raw" in
    darwin) echo "macos" ;;
    linux) echo "linux" ;;
    *) echo "$raw" ;;
  esac
}

detect_arch() {
  local raw
  raw="$(uname -m)"
  case "$raw" in
    x86_64|amd64) echo "x64" ;;
    aarch64|arm64) echo "arm64" ;;
    *) echo "$raw" ;;
  esac
}

cpu_count() {
  nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4
}

# Fetch up to 30 GitHub releases as lines: "<tag>"
fetch_release_tags() {
  local repo="$1"
  command -v curl >/dev/null 2>&1 || return 0
  local json
  json="$(curl -fsSL --max-time 8 "https://api.github.com/repos/${repo}/releases?per_page=30" 2>/dev/null || true)"
  if [[ -z "$json" ]]; then
    return 0
  fi
  if command -v python3 >/dev/null 2>&1; then
    printf '%s' "$json" | python3 -c '
import json, sys
try:
    data = json.load(sys.stdin)
    if isinstance(data, list):
        for r in data:
            tag = r.get("tag_name")
            if tag and not r.get("draft", False):
                print(tag)
except Exception:
    pass
' 2>/dev/null || true
  else
    printf '%s' "$json" \
      | tr ',' '\n' \
      | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' \
      | head -n 30
  fi
}

# Interactive scrollable menu reading from /dev/tty
# Args: title, output_var_name, item1, item2, ...
select_menu() {
  local title="$1"
  local _out_var="$2"
  shift 2
  local items=("$@")
  local count="${#items[@]}"
  local window=5
  local selected=0
  local offset=0
  local rendered_lines=0

  cleanup_cursor() {
    printf '\033[?25h' >/dev/tty 2>/dev/null || true
  }
  trap cleanup_cursor RETURN INT TERM

  printf '\033[?25l' >/dev/tty

  while true; do
    if [[ "$rendered_lines" -gt 0 ]]; then
      printf '\033[%dA' "$rendered_lines" >/dev/tty
    fi
    rendered_lines=0

    printf '\r\033[K%s%s%s\n' "$C_BOLD" "$title" "$C_RESET" >/dev/tty
    rendered_lines=$((rendered_lines + 1))

    if [[ "$offset" -gt 0 ]]; then
      printf '\r\033[K  %s↑ %d more above%s\n' "$C_DIM" "$offset" "$C_RESET" >/dev/tty
    else
      printf '\r\033[K\n' >/dev/tty
    fi
    rendered_lines=$((rendered_lines + 1))

    local end=$((offset + window))
    if [[ "$end" -gt "$count" ]]; then end="$count"; fi
    local i
    for ((i = offset; i < end; i++)); do
      if [[ "$i" -eq "$selected" ]]; then
        printf '\r\033[K  %s❯ %s%s\n' "$C_CYAN$C_BOLD" "${items[$i]}" "$C_RESET" >/dev/tty
      else
        printf '\r\033[K    %s\n' "${items[$i]}" >/dev/tty
      fi
      rendered_lines=$((rendered_lines + 1))
    done

    local below=$((count - end))
    if [[ "$below" -gt 0 ]]; then
      printf '\r\033[K  %s↓ %d more below%s\n' "$C_DIM" "$below" "$C_RESET" >/dev/tty
    else
      printf '\r\033[K\n' >/dev/tty
    fi
    rendered_lines=$((rendered_lines + 1))

    printf '\r\033[K%s(Use ↑/↓ to move, Enter to select, q to cancel)%s\n' "$C_DIM" "$C_RESET" >/dev/tty
    rendered_lines=$((rendered_lines + 1))

    local key rest
    IFS= read -rsn1 key </dev/tty || key=""
    case "$key" in
      $'\x1b')
        IFS= read -rsn2 -t 0.1 rest </dev/tty || rest=""
        case "$rest" in
          "[A"|"OA")
            if [[ "$selected" -gt 0 ]]; then
              selected=$((selected - 1))
              if [[ "$selected" -lt "$offset" ]]; then offset="$selected"; fi
            fi
            ;;
          "[B"|"OB")
            if [[ "$selected" -lt $((count - 1)) ]]; then
              selected=$((selected + 1))
              if [[ "$selected" -ge $((offset + window)) ]]; then
                offset=$((selected - window + 1))
              fi
            fi
            ;;
        esac
        ;;
      k|K)
        if [[ "$selected" -gt 0 ]]; then
          selected=$((selected - 1))
          if [[ "$selected" -lt "$offset" ]]; then offset="$selected"; fi
        fi
        ;;
      j|J)
        if [[ "$selected" -lt $((count - 1)) ]]; then
          selected=$((selected + 1))
          if [[ "$selected" -ge $((offset + window)) ]]; then
            offset=$((selected - window + 1))
          fi
        fi
        ;;
      ""|$'\n'|$'\r')
        printf -v "$_out_var" '%s' "$selected"
        return 0
        ;;
      q|Q)
        echo "" >/dev/tty
        echo "[kinet] Cancelled." >/dev/tty
        exit 0
        ;;
    esac
  done
}

# Interactive multi-select checkbox menu reading from /dev/tty
# Uses global EXISTING_LABELS / EXISTING_VERS arrays and fills VERSIONS_TO_REMOVE
select_multi_menu() {
  local title="$1"
  local count="${#EXISTING_VERS[@]}"
  local checked=()
  local i
  for ((i = 0; i < count; i++)); do
    checked+=("0")
  done
  local window=7
  local selected=0
  local offset=0
  local rendered_lines=0

  cleanup_cursor_multi() {
    printf '\033[?25h' >/dev/tty 2>/dev/null || true
  }
  trap cleanup_cursor_multi RETURN INT TERM

  printf '\033[?25l' >/dev/tty

  while true; do
    if [[ "$rendered_lines" -gt 0 ]]; then
      printf '\033[%dA' "$rendered_lines" >/dev/tty
    fi
    rendered_lines=0

    printf '\r\033[K%s%s%s\n' "$C_BOLD" "$title" "$C_RESET" >/dev/tty
    rendered_lines=$((rendered_lines + 1))

    if [[ "$offset" -gt 0 ]]; then
      printf '\r\033[K  %s↑ %d more above%s\n' "$C_DIM" "$offset" "$C_RESET" >/dev/tty
    else
      printf '\r\033[K\n' >/dev/tty
    fi
    rendered_lines=$((rendered_lines + 1))

    local end=$((offset + window))
    if [[ "$end" -gt "$count" ]]; then end="$count"; fi
    for ((i = offset; i < end; i++)); do
      local mark="[ ]"
      if [[ "${checked[$i]}" -eq 1 ]]; then mark="${C_YELLOW}[x]${C_RESET}"; fi
      if [[ "$i" -eq "$selected" ]]; then
        printf '\r\033[K  %s❯%s %s %s%s%s\n' "$C_CYAN$C_BOLD" "$C_RESET" "$mark" "$C_CYAN$C_BOLD" "${EXISTING_LABELS[$i]}" "$C_RESET" >/dev/tty
      else
        printf '\r\033[K    %s %s\n' "$mark" "${EXISTING_LABELS[$i]}" >/dev/tty
      fi
      rendered_lines=$((rendered_lines + 1))
    done

    local below=$((count - end))
    if [[ "$below" -gt 0 ]]; then
      printf '\r\033[K  %s↓ %d more below%s\n' "$C_DIM" "$below" "$C_RESET" >/dev/tty
    else
      printf '\r\033[K\n' >/dev/tty
    fi
    rendered_lines=$((rendered_lines + 1))

    printf '\r\033[K%s(↑/↓ move, Space toggle, a toggle all, Enter confirm, q cancel)%s\n' "$C_DIM" "$C_RESET" >/dev/tty
    rendered_lines=$((rendered_lines + 1))

    local key rest
    IFS= read -rsn1 key </dev/tty || key=""
    case "$key" in
      $'\x1b')
        IFS= read -rsn2 -t 0.1 rest </dev/tty || rest=""
        case "$rest" in
          "[A"|"OA")
            if [[ "$selected" -gt 0 ]]; then
              selected=$((selected - 1))
              if [[ "$selected" -lt "$offset" ]]; then offset="$selected"; fi
            fi
            ;;
          "[B"|"OB")
            if [[ "$selected" -lt $((count - 1)) ]]; then
              selected=$((selected + 1))
              if [[ "$selected" -ge $((offset + window)) ]]; then
                offset=$((selected - window + 1))
              fi
            fi
            ;;
        esac
        ;;
      k|K)
        if [[ "$selected" -gt 0 ]]; then
          selected=$((selected - 1))
          if [[ "$selected" -lt "$offset" ]]; then offset="$selected"; fi
        fi
        ;;
      j|J)
        if [[ "$selected" -lt $((count - 1)) ]]; then
          selected=$((selected + 1))
          if [[ "$selected" -ge $((offset + window)) ]]; then
            offset=$((selected - window + 1))
          fi
        fi
        ;;
      " ")
        if [[ "${checked[$selected]}" -eq 1 ]]; then
          checked[$selected]="0"
        else
          checked[$selected]="1"
        fi
        ;;
      a|A)
        local any_unchecked=0
        for ((i = 0; i < count; i++)); do
          if [[ "${checked[$i]}" -eq 0 ]]; then any_unchecked=1; break; fi
        done
        for ((i = 0; i < count; i++)); do
          checked[$i]="$any_unchecked"
        done
        ;;
      ""|$'\n'|$'\r')
        VERSIONS_TO_REMOVE=()
        for ((i = 0; i < count; i++)); do
          if [[ "${checked[$i]}" -eq 1 ]]; then
            VERSIONS_TO_REMOVE+=("${EXISTING_VERS[$i]}")
          fi
        done
        return 0
        ;;
      q|Q)
        echo "" >/dev/tty
        echo "[kinet] Cancelled." >/dev/tty
        exit 0
        ;;
    esac
  done
}

EXISTING_VERS=()
EXISTING_LABELS=()
VERSIONS_TO_REMOVE=()

detect_existing_versions() {
  EXISTING_VERS=()
  EXISTING_LABELS=()
  local active=""
  if [[ -L "$KINET_HOME/current" ]]; then
    active="$(basename "$(readlink "$KINET_HOME/current")")"
  fi
  if [[ -d "$KINET_HOME/versions" ]]; then
    local d name
    for d in "$KINET_HOME/versions"/*; do
      [[ -d "$d" ]] || continue
      name="$(basename "$d")"
      EXISTING_VERS+=("$name")
      if [[ "$name" == "$active" ]]; then
        EXISTING_LABELS+=("$name (active)")
      else
        EXISTING_LABELS+=("$name")
      fi
    done
  fi
  if [[ -f "$KINET_HOME/bin/kn" || -L "$KINET_HOME/bin/kn" ]]; then
    EXISTING_VERS+=("__legacy__")
    EXISTING_LABELS+=("Legacy install ($KINET_HOME/bin/kn)")
  fi
}

remove_selected_versions() {
  if [[ "${#VERSIONS_TO_REMOVE[@]}" -eq 0 ]]; then
    return 0
  fi
  local active=""
  if [[ -L "$KINET_HOME/current" ]]; then
    active="$(basename "$(readlink "$KINET_HOME/current")")"
  fi
  local v
  for v in "${VERSIONS_TO_REMOVE[@]}"; do
    if [[ "$v" == "__legacy__" ]]; then
      rm -rf "$KINET_HOME/bin/kn" "$KINET_HOME/stdlib"
      echo "[kinet] Removed legacy install from $KINET_HOME"
    else
      rm -rf "$KINET_HOME/versions/$v"
      echo "[kinet] Removed version '$v' from $KINET_HOME/versions"
      if [[ "$v" == "$active" ]]; then
        rm -f "$KINET_HOME/current"
        active=""
      fi
    fi
  done
}

prompt_line() {
  local prompt="$1"
  local default_val="$2"
  local _out_var="$3"
  local input=""
  printf '%s [%s]: ' "$prompt" "$default_val" >/dev/tty
  IFS= read -r input </dev/tty || input=""
  if [[ -z "$input" ]]; then
    printf -v "$_out_var" '%s' "$default_val"
  else
    printf -v "$_out_var" '%s' "$input"
  fi
}

prompt_yes_no() {
  local prompt="$1"
  local default_yes="$2" # 1 or 0
  local hint="y/N"
  if [[ "$default_yes" -eq 1 ]]; then hint="Y/n"; fi
  local input=""
  printf '%s [%s]: ' "$prompt" "$hint" >/dev/tty
  IFS= read -r input </dev/tty || input=""
  input="$(printf '%s' "$input" | tr '[:upper:]' '[:lower:]')"
  if [[ -z "$input" ]]; then
    [[ "$default_yes" -eq 1 ]]
    return $?
  fi
  [[ "$input" == "y" || "$input" == "yes" ]]
}

# Interactive Setup Wizard
run_wizard() {
  echo "" >/dev/tty
  echo "${C_BOLD}${C_CYAN}=== Kinet Setup Wizard ===${C_RESET}" >/dev/tty
  echo "" >/dev/tty

  # Step 1: Select version
  if [[ "$VERSION_EXPLICIT" -eq 0 ]]; then
    local tags=()
    local labels=()
    local values=()

    if [[ "$IS_LOCAL_REPO" -eq 1 ]]; then
      labels+=("Local repository build (this checkout)")
      values+=("__local__")
    fi

    echo "${C_DIM}Fetching available releases from github.com/${KINET_REPO}...${C_RESET}" >/dev/tty
    local line
    while IFS= read -r line; do
      [[ -n "$line" ]] && tags+=("$line")
    done < <(fetch_release_tags "$KINET_REPO")

    local idx=0
    for line in "${tags[@]}"; do
      if [[ "$idx" -eq 0 ]]; then
        labels+=("$line (latest)")
      else
        labels+=("$line")
      fi
      values+=("$line")
      idx=$((idx + 1))
    done

    labels+=("Build from source (main branch)")
    values+=("__source__")

    local pick=0
    select_menu "Step 1/4: Select Kinet version to install:" pick "${labels[@]}"
    local chosen="${values[$pick]}"
    echo "${C_GREEN}Selected:${C_RESET} ${labels[$pick]}" >/dev/tty
    echo "" >/dev/tty

    if [[ "$chosen" == "__local__" ]]; then
      FORCE_SOURCE=0
      KINET_VERSION="local"
    elif [[ "$chosen" == "__source__" ]]; then
      FORCE_SOURCE=1
      KINET_VERSION=""
      IS_LOCAL_REPO=0
    else
      FORCE_SOURCE=0
      KINET_VERSION="$chosen"
      IS_LOCAL_REPO=0
    fi
  fi

  # Step 2: Select install directory
  if [[ "$PREFIX_EXPLICIT" -eq 0 ]]; then
    local chosen_home=""
    prompt_line "${C_BOLD}Step 2/4: Install directory${C_RESET}" "$KINET_HOME" chosen_home
    KINET_HOME="$(expand_path "$chosen_home")"
    validate_home
    echo "" >/dev/tty
  fi

  # Optional step: detect existing Kinet installations and offer cleanup
  detect_existing_versions
  if [[ "${#EXISTING_VERS[@]}" -gt 0 ]]; then
    local cleanup_pick=0
    local cleanup_opts=(
      "Keep existing versions (do nothing)"
      "Remove all existing versions (${#EXISTING_VERS[@]} found)"
      "Select specific versions to uninstall"
    )
    select_menu "Existing Kinet detected in $KINET_HOME. Clean up?" cleanup_pick "${cleanup_opts[@]}"
    echo "${C_GREEN}Cleanup:${C_RESET} ${cleanup_opts[$cleanup_pick]}" >/dev/tty
    case "$cleanup_pick" in
      1)
        VERSIONS_TO_REMOVE=("${EXISTING_VERS[@]}")
        ;;
      2)
        echo "" >/dev/tty
        select_multi_menu "Select versions to uninstall:"
        if [[ "${#VERSIONS_TO_REMOVE[@]}" -gt 0 ]]; then
          echo "${C_YELLOW}Will remove:${C_RESET} ${VERSIONS_TO_REMOVE[*]/__legacy__/legacy}" >/dev/tty
        else
          echo "${C_DIM}No versions selected for removal.${C_RESET}" >/dev/tty
        fi
        ;;
    esac
    echo "" >/dev/tty
  fi

  # Step 3: Active version & PATH options
  if [[ "$NO_PATH_EXPLICIT" -eq 0 ]]; then
    if prompt_yes_no "${C_BOLD}Step 3/4: Set this version as active ('current')?${C_RESET}" 1; then
      ACTIVATE=1
    else
      ACTIVATE=0
    fi

    if [[ "$ACTIVATE" -eq 1 ]]; then
      if prompt_yes_no "Update PATH & KINET_STDLIB_DIR (shell rc & ~/.local/bin/kn)?" 1; then
        MODIFY_PATH=1
      else
        MODIFY_PATH=0
      fi
    else
      MODIFY_PATH=0
    fi

    if [[ "$IS_LOCAL_REPO" -eq 1 && -d "$REPO_ROOT/tools/kinet-vscode" ]]; then
      if prompt_yes_no "Link VS Code extension?" 0; then
        INSTALL_VSCODE=1
      fi
    fi
    echo "" >/dev/tty
  fi

  # Step 4: Summary & confirm
  local ver_label="$KINET_VERSION"
  if [[ -z "$ver_label" ]]; then
    if [[ "$FORCE_SOURCE" -eq 1 ]]; then ver_label="source (main)"; else ver_label="latest release"; fi
  fi
  echo "${C_BOLD}Step 4/4: Ready to install${C_RESET}" >/dev/tty
  echo "  Version:      $ver_label" >/dev/tty
  echo "  Base dir:     $KINET_HOME" >/dev/tty
  if [[ "${#VERSIONS_TO_REMOVE[@]}" -gt 0 ]]; then
    echo "  Will remove:  ${VERSIONS_TO_REMOVE[*]/__legacy__/legacy}" >/dev/tty
  fi
  echo "  Set active:   $([[ "$ACTIVATE" -eq 1 ]] && echo "yes" || echo "no")" >/dev/tty
  echo "  Update PATH:  $([[ "$MODIFY_PATH" -eq 1 ]] && echo "yes" || echo "no")" >/dev/tty
  echo "" >/dev/tty
  if ! prompt_yes_no "Proceed with installation?" 1; then
    echo "[kinet] Cancelled." >/dev/tty
    exit 0
  fi
  echo "" >/dev/tty
  remove_selected_versions
}

if has_tty && [[ "$VERSION_EXPLICIT" -eq 0 || "$PREFIX_EXPLICIT" -eq 0 ]]; then
  run_wizard
fi

install_from_local_repo() {
  local root="$1"
  local ver_name="$2"
  local dest="$KINET_HOME/versions/$ver_name"
  local built_kn=""

  if [[ "$FORCE_SOURCE" -eq 0 ]]; then
    for candidate in \
      "$root/build-release/kn" \
      "$root/build/release/kn" \
      "$root/build/kn"; do
      if [[ -x "$candidate" ]]; then
        built_kn="$candidate"
        break
      fi
    done
  fi

  if [[ -z "$built_kn" ]]; then
    echo "[kinet] Building kn from source in $root..."
    local cmake_args=("-S" "$root" "-B" "$root/build-release" "-DCMAKE_BUILD_TYPE=Release")
    if command -v ninja >/dev/null 2>&1; then
      cmake_args+=("-G" "Ninja")
    fi
    if [[ "$(uname -s)" == "Darwin" ]] && command -v brew >/dev/null 2>&1; then
      local openssl_prefix
      openssl_prefix="$(brew --prefix openssl 2>/dev/null || true)"
      if [[ -n "$openssl_prefix" ]]; then
        cmake_args+=("-DOPENSSL_ROOT_DIR=${openssl_prefix}")
      fi
    fi
    cmake "${cmake_args[@]}"
    cmake --build "$root/build-release" --target kn -j"$(cpu_count)"
    built_kn="$root/build-release/kn"
  fi

  mkdir -p "$dest/bin"
  cp "$built_kn" "$dest/bin/kn"
  chmod +x "$dest/bin/kn"
  rm -rf "$dest/stdlib"
  cp -R "$root/stdlib" "$dest/stdlib"
  echo "[kinet] Installed version '$ver_name' -> $dest"
  INSTALLED_VER="$ver_name"
}

resolve_latest_tag() {
  local repo="$1"
  fetch_release_tags "$repo" | head -n 1
}

INSTALLED_VER=""
TMPDIR_INSTALL=""
cleanup_tmp() {
  if [[ -n "${TMPDIR_INSTALL:-}" ]]; then
    rm -rf "$TMPDIR_INSTALL"
  fi
}
trap cleanup_tmp EXIT

has_missing_shared_libs() {
  local bin="$1"
  if [[ "$(uname -s)" != "Linux" ]] || ! command -v ldd >/dev/null 2>&1; then
    return 1
  fi
  ldd "$bin" 2>/dev/null | grep -q "not found"
}

install_from_github() {
  local repo="$1"
  local os arch tag asset url
  os="$(detect_os)"
  arch="$(detect_arch)"

  TMPDIR_INSTALL="$(mktemp -d)"

  if [[ "$FORCE_SOURCE" -eq 0 ]] && command -v curl >/dev/null 2>&1; then
    tag="$KINET_VERSION"
    if [[ -z "$tag" ]]; then
      tag="$(resolve_latest_tag "$repo" || true)"
    fi

    local candidates=()
    if [[ -n "$tag" ]]; then
      candidates+=("https://github.com/${repo}/releases/download/${tag}/kinet-${tag}-${os}-${arch}.tar.gz")
      candidates+=("https://github.com/${repo}/releases/download/${tag}/kinet-${os}-${arch}.tar.gz")
    fi
    candidates+=("https://github.com/${repo}/releases/latest/download/kinet-${os}-${arch}.tar.gz")

    for url in "${candidates[@]}"; do
      asset="$(basename "$url")"
      echo "[kinet] Checking GitHub Release: $url"
      if curl -fsSL "$url" -o "$TMPDIR_INSTALL/$asset" 2>/dev/null; then
        mkdir -p "$TMPDIR_INSTALL/extract"
        tar -xzf "$TMPDIR_INSTALL/$asset" -C "$TMPDIR_INSTALL/extract"

        local found_kn
        found_kn="$(find "$TMPDIR_INSTALL/extract" -maxdepth 3 -type f -name kn | head -n 1 || true)"
        if [[ -z "$found_kn" ]]; then
          echo "[kinet] Error: 'kn' binary not found in release archive." >&2
          exit 1
        fi

        local ver_name
        ver_name="$(normalize_ver "${tag:-latest}")"
        local dest="$KINET_HOME/versions/$ver_name"
        mkdir -p "$dest/bin"
        cp "$found_kn" "$dest/bin/kn"
        chmod +x "$dest/bin/kn"

        local found_lib
        found_lib="$(find "$TMPDIR_INSTALL/extract" -maxdepth 3 -type d -name lib | head -n 1 || true)"
        if [[ -n "$found_lib" ]]; then
          rm -rf "$dest/lib"
          cp -R "$found_lib" "$dest/lib"
        fi

        local found_stdlib
        found_stdlib="$(find "$TMPDIR_INSTALL/extract" -maxdepth 3 -type d -name stdlib | head -n 1 || true)"
        if [[ -n "$found_stdlib" ]]; then
          rm -rf "$dest/stdlib"
          cp -R "$found_stdlib" "$dest/stdlib"
        fi

        if has_missing_shared_libs "$dest/bin/kn"; then
          echo "[kinet] Warning: prebuilt binary is missing shared libraries on this system:"
          ldd "$dest/bin/kn" 2>/dev/null | grep "not found" | sed 's/^/  /'
          echo "[kinet] Falling back to building '${ver_name}' from source..."
          rm -rf "$dest"
          break
        fi

        INSTALLED_VER="$ver_name"
        echo "[kinet] Installed prebuilt release '${ver_name}' -> $dest"
        return 0
      fi
    done
  fi

  echo "[kinet] Cloning and building from https://github.com/${repo}.git..."
  local clone_args=("git" "clone" "--depth" "1")
  local ver_name="main"
  if [[ -n "$KINET_VERSION" ]]; then
    clone_args+=("--branch" "$KINET_VERSION")
    ver_name="$(normalize_ver "$KINET_VERSION")"
  fi
  clone_args+=("https://github.com/${repo}.git" "$TMPDIR_INSTALL/src")
  "${clone_args[@]}"
  install_from_local_repo "$TMPDIR_INSTALL/src" "$ver_name"
}

if [[ "$IS_LOCAL_REPO" -eq 1 ]]; then
  local_ver="local"
  if [[ -f "$REPO_ROOT/CMakeLists.txt" ]]; then
    parsed_ver="$(sed -n 's/.*project(kinet VERSION \([0-9.]*\).*/\1/p' "$REPO_ROOT/CMakeLists.txt" | head -n 1 || true)"
    if [[ -n "$parsed_ver" ]]; then
      local_ver="$parsed_ver"
    fi
  fi
  install_from_local_repo "$REPO_ROOT" "$local_ver"
else
  install_from_github "$KINET_REPO"
fi

if [[ "$ACTIVATE" -eq 1 && -n "$INSTALLED_VER" ]]; then
  update_current_link "$INSTALLED_VER"
fi

if [[ "$MODIFY_PATH" -eq 1 && "$ACTIVATE" -eq 1 ]]; then
  update_shell_path
fi

if [[ "$INSTALL_VSCODE" -eq 1 && -n "$REPO_ROOT" && -d "$REPO_ROOT/tools/kinet-vscode" ]]; then
  mkdir -p "$HOME/.vscode/extensions"
  ln -sfn "$REPO_ROOT/tools/kinet-vscode" "$HOME/.vscode/extensions/kinet-lang"
  echo "[kinet] Linked VS Code extension -> $HOME/.vscode/extensions/kinet-lang"
fi

echo ""
echo "${C_GREEN}${C_BOLD}[kinet] Done!${C_RESET}"
echo "  Manage versions:  ./scripts/install.sh --list  |  --use <ver>"
if [[ "$ACTIVATE" -eq 1 ]]; then
  echo "  Verify install:   kn version"
  echo "  Create project:   kn init my-first-app"
fi
