# Kinet Toolchain Installer (Windows PowerShell)
# Usage:
#   .\scripts\install.ps1 [-Prefix "$env:USERPROFILE\.kinet"] [-Repo "owner/kinet"] [-NoPath]

param(
    [string]$Prefix = "$env:USERPROFILE\.kinet",
    [string]$Repo = "",
    [switch]$NoPath
)

$ErrorActionPreference = "Stop"

$BinDir = Join-Path $Prefix "bin"
$StdlibDir = Join-Path $Prefix "stdlib"
New-Item -ItemType Directory -Force -Path $BinDir | Out-Null

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot = Resolve-Path (Join-Path $ScriptDir "..") -ErrorAction SilentlyContinue

function Install-FromLocalRepo([string]$Root) {
    $BuiltKn = Join-Path $Root "build\release\kn.exe"
    if (-not (Test-Path $BuiltKn)) {
        $BuiltKn = Join-Path $Root "build\kn.exe"
    }
    if (-not (Test-Path $BuiltKn)) {
        Write-Host "[kinet] Building kn from source..."
        cmake -S $Root -B (Join-Path $Root "build\release") -DCMAKE_BUILD_TYPE=Release
        cmake --build (Join-Path $Root "build\release") --target kn --config Release
        $BuiltKn = Join-Path $Root "build\release\Release\kn.exe"
        if (-not (Test-Path $BuiltKn)) {
            $BuiltKn = Join-Path $Root "build\release\kn.exe"
        }
    }
    Copy-Item $BuiltKn (Join-Path $BinDir "kn.exe") -Force
    if (Test-Path $StdlibDir) { Remove-Item $StdlibDir -Recurse -Force }
    Copy-Item (Join-Path $Root "stdlib") $StdlibDir -Recurse -Force
}

if ($RepoRoot -and (Test-Path (Join-Path $RepoRoot "CMakeLists.txt")) -and (Test-Path (Join-Path $RepoRoot "stdlib\kinet"))) {
    Install-FromLocalRepo $RepoRoot.Path
} elseif ($Repo -ne "") {
    $Arch = if ([Environment]::Is64BitOperatingSystem) { "x64" } else { "x86" }
    $Url = "https://github.com/$Repo/releases/latest/download/kinet-windows-$Arch.zip"
    $TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("kinet_install_" + [Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null
    try {
        $ZipPath = Join-Path $TmpDir "kinet.zip"
        Write-Host "[kinet] Downloading $Url"
        Invoke-WebRequest -Uri $Url -OutFile $ZipPath
        Expand-Archive -Path $ZipPath -DestinationPath $TmpDir -Force
        $Exe = Get-ChildItem -Path $TmpDir -Filter "kn.exe" -Recurse | Select-Object -First 1
        if (-not $Exe) { throw "kn.exe not found in archive" }
        Copy-Item $Exe.FullName (Join-Path $BinDir "kn.exe") -Force
        $ExtractedStdlib = Join-Path $TmpDir "stdlib"
        if (Test-Path $ExtractedStdlib) {
            if (Test-Path $StdlibDir) { Remove-Item $StdlibDir -Recurse -Force }
            Copy-Item $ExtractedStdlib $StdlibDir -Recurse -Force
        }
    } finally {
        Remove-Item $TmpDir -Recurse -Force -ErrorAction SilentlyContinue
    }
} else {
    throw "Run inside the Kinet repository or pass -Repo <owner/kinet>."
}

if (-not $NoPath) {
    $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    if ($UserPath -notlike "*$BinDir*") {
        [Environment]::SetEnvironmentVariable("Path", "$BinDir;$UserPath", "User")
        Write-Host "[kinet] Added $BinDir to User PATH (restart terminal to apply)."
    }
}

Write-Host "[kinet] Done! Run: kn version"
