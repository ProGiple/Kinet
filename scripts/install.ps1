# Kinet Toolchain Installer & Version Manager (Windows PowerShell)
# Usage:
#   irm https://raw.githubusercontent.com/ProGiple/Kinet/main/scripts/install.ps1 | iex
#   .\scripts\install.ps1 [-Prefix "$env:USERPROFILE\.kinet"] [-Repo "ProGiple/Kinet"] [-Version "v1.7.0"] [-Source] [-NoPath] [-NoActivate] [-Yes] [-List] [-Use "1.7.0"] [-Uninstall ["1.7.0"]]

param(
    [string]$Prefix = "$env:USERPROFILE\.kinet",
    [string]$Repo = "ProGiple/Kinet",
    [string]$Version = "",
    [switch]$Source,
    [switch]$NoPath,
    [switch]$NoActivate,
    [switch]$Yes,
    [switch]$List,
    [string]$Use = "",
    [string]$Uninstall = ""
)

$ErrorActionPreference = "Stop"

function Normalize-Ver([string]$V) {
    return ($V -replace '^[vV]', '')
}

if ([string]::IsNullOrWhiteSpace($Prefix) -or $Prefix -eq "\") {
    throw "Unsafe install prefix: '$Prefix'"
}

$VersionsRoot = Join-Path $Prefix "versions"
$CurrentLink = Join-Path $Prefix "current"

function Set-CurrentVersion([string]$Ver) {
    $Target = Join-Path $VersionsRoot $Ver
    if (-not (Test-Path $Target)) {
        throw "Version '$Ver' is not installed in $VersionsRoot"
    }
    if (Test-Path $CurrentLink) {
        $item = Get-Item $CurrentLink -Force
        if ($item.LinkType) {
            $item.Delete()
        } else {
            Remove-Item $CurrentLink -Recurse -Force
        }
    }
    New-Item -ItemType Junction -Path $CurrentLink -Target $Target | Out-Null
    Write-Host "[kinet] Active version set to $Ver ($CurrentLink -> $Target)" -ForegroundColor Green
}

function Update-UserPath {
    $CurBin = Join-Path $CurrentLink "bin"
    $CurStdlib = Join-Path $CurrentLink "stdlib"
    $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    if (-not $UserPath) { $UserPath = "" }
    if ((";$UserPath;") -notlike "*;$CurBin;*") {
        $NewPath = if ($UserPath) { "$CurBin;$UserPath" } else { $CurBin }
        [Environment]::SetEnvironmentVariable("Path", $NewPath, "User")
        Write-Host "[kinet] Added $CurBin to User PATH (restart terminal to apply)."
    }
    [Environment]::SetEnvironmentVariable("KINET_HOME", $Prefix, "User")
    [Environment]::SetEnvironmentVariable("KINET_STDLIB_DIR", $CurStdlib, "User")
    Write-Host "[kinet] Set KINET_HOME=$Prefix and KINET_STDLIB_DIR=$CurStdlib"
}

if ($List) {
    Write-Host "Installed Kinet versions in ${VersionsRoot}:" -ForegroundColor White
    if (-not (Test-Path $VersionsRoot)) {
        Write-Host "  (none)"
        return
    }
    $Active = ""
    if (Test-Path $CurrentLink) {
        $item = Get-Item $CurrentLink -Force
        if ($item.Target) {
            $Active = Split-Path -Leaf ($item.Target | Select-Object -First 1)
        }
    }
    $dirs = Get-ChildItem -Path $VersionsRoot -Directory | Sort-Object Name
    if ($dirs.Count -eq 0) {
        Write-Host "  (none)"
        return
    }
    foreach ($d in $dirs) {
        if ($d.Name -eq $Active) {
            Write-Host "  * $($d.Name) (active)" -ForegroundColor Green
        } else {
            Write-Host "    $($d.Name)"
        }
    }
    return
}

if ($Use -ne "") {
    Set-CurrentVersion (Normalize-Ver $Use)
    if (-not $NoPath) { Update-UserPath }
    return
}

if ($PSBoundParameters.ContainsKey("Uninstall")) {
    if ($Uninstall -ne "") {
        $Ver = Normalize-Ver $Uninstall
        $Target = Join-Path $VersionsRoot $Ver
        if (Test-Path $Target) {
            Remove-Item $Target -Recurse -Force
            Write-Host "[kinet] Removed version $Ver from $VersionsRoot"
        }
        if (Test-Path $CurrentLink) {
            $item = Get-Item $CurrentLink -Force
            $activeTarget = if ($item.Target) { Split-Path -Leaf ($item.Target | Select-Object -First 1) } else { "" }
            if ($activeTarget -eq $Ver) {
                $item.Delete()
                Write-Host "[kinet] Cleared active 'current' link (was pointing to $Ver)"
            }
        }
    } else {
        foreach ($p in @($VersionsRoot, $CurrentLink, (Join-Path $Prefix "bin"), (Join-Path $Prefix "stdlib"))) {
            if (Test-Path $p) {
                $item = Get-Item $p -Force
                if ($item.LinkType) { $item.Delete() } else { Remove-Item $p -Recurse -Force }
            }
        }
        Write-Host "[kinet] Removed Kinet versions from $Prefix"
    }
    return
}

$ScriptDir = if ($MyInvocation.MyCommand.Path) { Split-Path -Parent $MyInvocation.MyCommand.Path } else { "" }
$RepoRoot = if ($ScriptDir) { Resolve-Path (Join-Path $ScriptDir "..") -ErrorAction SilentlyContinue } else { $null }
$IsLocalRepo = ($RepoRoot -and (Test-Path (Join-Path $RepoRoot "CMakeLists.txt")) -and (Test-Path (Join-Path $RepoRoot "stdlib\kinet")))

$VersionExplicit = $PSBoundParameters.ContainsKey("Version") -or $Source.IsPresent
$PrefixExplicit = $PSBoundParameters.ContainsKey("Prefix")
$Activate = -not $NoActivate.IsPresent
$UpdatePath = -not $NoPath.IsPresent

function Fetch-ReleaseTags([string]$TargetRepo) {
    try {
        $rels = Invoke-RestMethod -Uri "https://api.github.com/repos/$TargetRepo/releases?per_page=30" -Headers @{ "User-Agent" = "kinet-installer" } -TimeoutSec 8
        return @($rels | Where-Object { -not $_.draft -and $_.tag_name } | ForEach-Object { $_.tag_name })
    } catch {
        return @()
    }
}

function Select-Menu([string]$Title, [string[]]$Items) {
    $Count = $Items.Count
    $Window = 5
    $Selected = 0
    $Offset = 0
    $StartTop = [Console]::CursorTop
    $CursorWasVisible = $true
    try { $CursorWasVisible = [Console]::CursorVisible; [Console]::CursorVisible = $false } catch {}

    try {
        while ($true) {
            try { [Console]::SetCursorPosition(0, $StartTop) } catch {}
            Write-Host ($Title + " " * 20) -ForegroundColor White

            if ($Offset -gt 0) {
                Write-Host ("  ↑ $Offset more above" + " " * 30) -ForegroundColor DarkGray
            } else {
                Write-Host (" " * 50)
            }

            $End = [Math]::Min($Offset + $Window, $Count)
            for ($i = $Offset; $i -lt $End; $i++) {
                $Line = $Items[$i]
                if ($i -eq $Selected) {
                    Write-Host ("  > $Line" + " " * 20) -ForegroundColor Cyan
                } else {
                    Write-Host ("    $Line" + " " * 20)
                }
            }

            $Below = $Count - $End
            if ($Below -gt 0) {
                Write-Host ("  ↓ $Below more below" + " " * 30) -ForegroundColor DarkGray
            } else {
                Write-Host (" " * 50)
            }

            Write-Host "(Use ↑/↓ to move, Enter to select, q to cancel)" -ForegroundColor DarkGray

            $Key = [Console]::ReadKey($true)
            switch ($Key.Key) {
                "UpArrow" {
                    if ($Selected -gt 0) {
                        $Selected--
                        if ($Selected -lt $Offset) { $Offset = $Selected }
                    }
                }
                "DownArrow" {
                    if ($Selected -lt ($Count - 1)) {
                        $Selected++
                        if ($Selected -ge ($Offset + $Window)) { $Offset = $Selected - $Window + 1 }
                    }
                }
                "K" {
                    if ($Selected -gt 0) {
                        $Selected--
                        if ($Selected -lt $Offset) { $Offset = $Selected }
                    }
                }
                "J" {
                    if ($Selected -lt ($Count - 1)) {
                        $Selected++
                        if ($Selected -ge ($Offset + $Window)) { $Offset = $Selected - $Window + 1 }
                    }
                }
                "Enter" { return $Selected }
                "Q" {
                    Write-Host "[kinet] Cancelled."
                    exit 0
                }
            }
        }
    } finally {
        try { [Console]::CursorVisible = $CursorWasVisible } catch {}
    }
}

function Select-MultiMenu([string]$Title, [string[]]$Labels) {
    $Count = $Labels.Count
    $Checked = New-Object bool[] $Count
    $Window = 7
    $Selected = 0
    $Offset = 0
    $StartTop = [Console]::CursorTop
    $CursorWasVisible = $true
    try { $CursorWasVisible = [Console]::CursorVisible; [Console]::CursorVisible = $false } catch {}

    try {
        while ($true) {
            try { [Console]::SetCursorPosition(0, $StartTop) } catch {}
            Write-Host ($Title + " " * 20) -ForegroundColor White

            if ($Offset -gt 0) {
                Write-Host ("  ↑ $Offset more above" + " " * 30) -ForegroundColor DarkGray
            } else {
                Write-Host (" " * 50)
            }

            $End = [Math]::Min($Offset + $Window, $Count)
            for ($i = $Offset; $i -lt $End; $i++) {
                $Mark = if ($Checked[$i]) { "[x]" } else { "[ ]" }
                $Line = "$Mark $($Labels[$i])"
                if ($i -eq $Selected) {
                    Write-Host ("  > $Line" + " " * 20) -ForegroundColor Cyan
                } else {
                    Write-Host ("    $Line" + " " * 20)
                }
            }

            $Below = $Count - $End
            if ($Below -gt 0) {
                Write-Host ("  ↓ $Below more below" + " " * 30) -ForegroundColor DarkGray
            } else {
                Write-Host (" " * 50)
            }

            Write-Host "(↑/↓ move, Space toggle, a toggle all, Enter confirm, q cancel)" -ForegroundColor DarkGray

            $Key = [Console]::ReadKey($true)
            switch ($Key.Key) {
                "UpArrow" {
                    if ($Selected -gt 0) {
                        $Selected--
                        if ($Selected -lt $Offset) { $Offset = $Selected }
                    }
                }
                "DownArrow" {
                    if ($Selected -lt ($Count - 1)) {
                        $Selected++
                        if ($Selected -ge ($Offset + $Window)) { $Offset = $Selected - $Window + 1 }
                    }
                }
                "K" {
                    if ($Selected -gt 0) {
                        $Selected--
                        if ($Selected -lt $Offset) { $Offset = $Selected }
                    }
                }
                "J" {
                    if ($Selected -lt ($Count - 1)) {
                        $Selected++
                        if ($Selected -ge ($Offset + $Window)) { $Offset = $Selected - $Window + 1 }
                    }
                }
                "Spacebar" {
                    $Checked[$Selected] = -not $Checked[$Selected]
                }
                "A" {
                    $AnyUnchecked = $Checked -contains $false
                    for ($i = 0; $i -lt $Count; $i++) { $Checked[$i] = $AnyUnchecked }
                }
                "Enter" {
                    $Out = @()
                    for ($i = 0; $i -lt $Count; $i++) {
                        if ($Checked[$i]) { $Out += $i }
                    }
                    return $Out
                }
                "Q" {
                    Write-Host "[kinet] Cancelled."
                    exit 0
                }
            }
        }
    } finally {
        try { [Console]::CursorVisible = $CursorWasVisible } catch {}
    }
}

$script:VersionsToRemove = @()

function Get-ExistingVersions {
    $Vers = New-Object System.Collections.Generic.List[string]
    $Labels = New-Object System.Collections.Generic.List[string]
    $Active = ""
    if (Test-Path $CurrentLink) {
        $item = Get-Item $CurrentLink -Force
        if ($item.Target) {
            $Active = Split-Path -Leaf ($item.Target | Select-Object -First 1)
        }
    }
    if (Test-Path $VersionsRoot) {
        foreach ($d in (Get-ChildItem -Path $VersionsRoot -Directory | Sort-Object Name)) {
            $Vers.Add($d.Name)
            if ($d.Name -eq $Active) { $Labels.Add("$($d.Name) (active)") } else { $Labels.Add($d.Name) }
        }
    }
    $LegacyBin = Join-Path $Prefix "bin\kn.exe"
    if (Test-Path $LegacyBin) {
        $Vers.Add("__legacy__")
        $Labels.Add("Legacy install ($LegacyBin)")
    }
    return @{ Vers = $Vers.ToArray(); Labels = $Labels.ToArray() }
}

function Remove-SelectedVersions {
    if ($script:VersionsToRemove.Count -eq 0) { return }
    $Active = ""
    if (Test-Path $CurrentLink) {
        $item = Get-Item $CurrentLink -Force
        if ($item.Target) {
            $Active = Split-Path -Leaf ($item.Target | Select-Object -First 1)
        }
    }
    foreach ($v in $script:VersionsToRemove) {
        if ($v -eq "__legacy__") {
            foreach ($lp in @((Join-Path $Prefix "bin\kn.exe"), (Join-Path $Prefix "stdlib"))) {
                if (Test-Path $lp) { Remove-Item $lp -Recurse -Force }
            }
            Write-Host "[kinet] Removed legacy install from $Prefix"
        } else {
            $Target = Join-Path $VersionsRoot $v
            if (Test-Path $Target) { Remove-Item $Target -Recurse -Force }
            Write-Host "[kinet] Removed version '$v' from $VersionsRoot"
            if ($v -eq $Active -and (Test-Path $CurrentLink)) {
                (Get-Item $CurrentLink -Force).Delete()
                $Active = ""
            }
        }
    }
}

function Prompt-YesNo([string]$Prompt, [bool]$DefaultYes) {
    $Hint = if ($DefaultYes) { "Y/n" } else { "y/N" }
    $Ans = Read-Host "$Prompt [$Hint]"
    if ([string]::IsNullOrWhiteSpace($Ans)) { return $DefaultYes }
    return ($Ans.Trim().ToLower() -in @("y", "yes"))
}

$IsInteractive = (-not $Yes.IsPresent) -and (-not [Console]::IsInputRedirected)

if ($IsInteractive -and (-not $VersionExplicit -or -not $PrefixExplicit)) {
    Write-Host ""
    Write-Host "=== Kinet Setup Wizard ===" -ForegroundColor Cyan
    Write-Host ""

    if (-not $VersionExplicit) {
        $Labels = New-Object System.Collections.Generic.List[string]
        $Values = New-Object System.Collections.Generic.List[string]

        if ($IsLocalRepo) {
            $Labels.Add("Local repository build (this checkout)")
            $Values.Add("__local__")
        }

        Write-Host "Fetching available releases from github.com/$Repo..." -ForegroundColor DarkGray
        $Tags = Fetch-ReleaseTags $Repo
        for ($i = 0; $i -lt $Tags.Count; $i++) {
            $t = $Tags[$i]
            if ($i -eq 0) { $Labels.Add("$t (latest)") } else { $Labels.Add($t) }
            $Values.Add($t)
        }

        $Labels.Add("Build from source (main branch)")
        $Values.Add("__source__")

        $Pick = Select-Menu "Step 1/4: Select Kinet version to install:" $Labels.ToArray()
        $Chosen = $Values[$Pick]
        Write-Host "Selected: $($Labels[$Pick])" -ForegroundColor Green
        Write-Host ""

        if ($Chosen -eq "__local__") {
            $Source = $false
            $Version = ""
        } elseif ($Chosen -eq "__source__") {
            $Source = $true
            $Version = ""
            $IsLocalRepo = $false
        } else {
            $Source = $false
            $Version = $Chosen
            $IsLocalRepo = $false
        }
    }

    if (-not $PrefixExplicit) {
        $InputPrefix = Read-Host "Step 2/4: Install directory [$Prefix]"
        if (-not [string]::IsNullOrWhiteSpace($InputPrefix)) {
            $Prefix = $InputPrefix.Trim()
            $VersionsRoot = Join-Path $Prefix "versions"
            $CurrentLink = Join-Path $Prefix "current"
        }
        Write-Host ""
    }

    # Optional step: detect existing Kinet installations and offer cleanup
    $Existing = Get-ExistingVersions
    if ($Existing.Vers.Count -gt 0) {
        $CleanupOpts = @(
            "Keep existing versions (do nothing)",
            "Remove all existing versions ($($Existing.Vers.Count) found)",
            "Select specific versions to uninstall"
        )
        $CleanupPick = Select-Menu "Existing Kinet detected in $Prefix. Clean up?" $CleanupOpts
        Write-Host "Cleanup: $($CleanupOpts[$CleanupPick])" -ForegroundColor Green
        if ($CleanupPick -eq 1) {
            $script:VersionsToRemove = $Existing.Vers
        } elseif ($CleanupPick -eq 2) {
            Write-Host ""
            $Indices = @(Select-MultiMenu "Select versions to uninstall:" $Existing.Labels)
            $script:VersionsToRemove = @($Indices | ForEach-Object { $Existing.Vers[$_] })
            if ($script:VersionsToRemove.Count -gt 0) {
                $DisplayRem = ($script:VersionsToRemove | ForEach-Object { if ($_ -eq "__legacy__") { "legacy" } else { $_ } }) -join ", "
                Write-Host "Will remove: $DisplayRem" -ForegroundColor Yellow
            } else {
                Write-Host "No versions selected for removal." -ForegroundColor DarkGray
            }
        }
        Write-Host ""
    }

    if (-not $NoPath.IsPresent) {
        $Activate = Prompt-YesNo "Step 3/4: Set this version as active ('current')?" $true
        if ($Activate) {
            $UpdatePath = Prompt-YesNo "Update User PATH & KINET_STDLIB_DIR?" $true
        } else {
            $UpdatePath = $false
        }
        Write-Host ""
    }

    $VerLabel = if ($Version) { $Version } elseif ($Source) { "source (main)" } else { "latest release" }
    Write-Host "Step 4/4: Ready to install" -ForegroundColor White
    Write-Host "  Version:      $VerLabel"
    Write-Host "  Base dir:     $Prefix"
    if ($script:VersionsToRemove.Count -gt 0) {
        $DisplayRem = ($script:VersionsToRemove | ForEach-Object { if ($_ -eq "__legacy__") { "legacy" } else { $_ } }) -join ", "
        Write-Host "  Will remove:  $DisplayRem"
    }
    Write-Host "  Set active:   $(if ($Activate) { 'yes' } else { 'no' })"
    Write-Host "  Update PATH:  $(if ($UpdatePath) { 'yes' } else { 'no' })"
    Write-Host ""
    if (-not (Prompt-YesNo "Proceed with installation?" $true)) {
        Write-Host "[kinet] Cancelled."
        return
    }
    Write-Host ""
    Remove-SelectedVersions
}

$script:InstalledVer = ""

function Install-FromLocalRepo([string]$Root, [string]$VerName) {
    $Dest = Join-Path $VersionsRoot $VerName
    $DestBin = Join-Path $Dest "bin"
    $DestStdlib = Join-Path $Dest "stdlib"
    $BuiltKn = $null

    if (-not $Source) {
        foreach ($cand in @(
            (Join-Path $Root "build-release\kn.exe"),
            (Join-Path $Root "build-release\Release\kn.exe"),
            (Join-Path $Root "build\release\kn.exe"),
            (Join-Path $Root "build\release\Release\kn.exe"),
            (Join-Path $Root "build\kn.exe")
        )) {
            if (Test-Path $cand) { $BuiltKn = $cand; break }
        }
    }

    if (-not $BuiltKn) {
        Write-Host "[kinet] Building kn from source in $Root..."
        $BuildDir = Join-Path $Root "build-release"
        $CmakeArgs = @("-S", $Root, "-B", $BuildDir, "-DCMAKE_BUILD_TYPE=Release")
        if (Get-Command ninja -ErrorAction SilentlyContinue) {
            $CmakeArgs += @("-G", "Ninja")
        }
        & cmake @CmakeArgs
        & cmake --build $BuildDir --target kn --config Release
        foreach ($cand in @(
            (Join-Path $BuildDir "Release\kn.exe"),
            (Join-Path $BuildDir "kn.exe")
        )) {
            if (Test-Path $cand) { $BuiltKn = $cand; break }
        }
        if (-not $BuiltKn) { throw "Build succeeded but kn.exe was not found." }
    }

    New-Item -ItemType Directory -Force -Path $DestBin | Out-Null
    Copy-Item $BuiltKn (Join-Path $DestBin "kn.exe") -Force
    if (Test-Path $DestStdlib) { Remove-Item $DestStdlib -Recurse -Force }
    Copy-Item (Join-Path $Root "stdlib") $DestStdlib -Recurse -Force
    $script:InstalledVer = $VerName
    Write-Host "[kinet] Installed version '$VerName' -> $Dest"
}

function Detect-WindowsArch {
    try {
        $osArch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLower()
        if ($osArch -eq "arm64") { return "arm64" }
        if ($osArch -eq "x64") { return "x64" }
        if ($osArch -eq "x86") { return "x86" }
    } catch {}
    if ($env:PROCESSOR_ARCHITECTURE -match "ARM64") { return "arm64" }
    if ([Environment]::Is64BitOperatingSystem) { return "x64" }
    return "x86"
}

function Install-FromGitHub([string]$TargetRepo) {
    $Arch = Detect-WindowsArch
    $TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("kinet_install_" + [Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null

    try {
        if (-not $Source) {
            $Tag = if ($Version) { $Version } else { (Fetch-ReleaseTags $TargetRepo | Select-Object -First 1) }
            $Urls = @()
            if ($Tag) {
                $Urls += "https://github.com/$TargetRepo/releases/download/$Tag/kinet-$Tag-windows-$Arch.zip"
                $Urls += "https://github.com/$TargetRepo/releases/download/$Tag/kinet-windows-$Arch.zip"
            }
            $Urls += "https://github.com/$TargetRepo/releases/latest/download/kinet-windows-$Arch.zip"

            foreach ($Url in $Urls) {
                Write-Host "[kinet] Checking GitHub Release: $Url"
                $ZipPath = Join-Path $TmpDir "kinet.zip"
                try {
                    Invoke-WebRequest -Uri $Url -OutFile $ZipPath -UseBasicParsing
                    $ExtractDir = Join-Path $TmpDir "extract"
                    Expand-Archive -Path $ZipPath -DestinationPath $ExtractDir -Force
                    $Exe = Get-ChildItem -Path $ExtractDir -Filter "kn.exe" -Recurse | Select-Object -First 1
                    if (-not $Exe) { throw "kn.exe not found in archive" }

                    $VerName = Normalize-Ver ($(if ($Tag) { $Tag } else { "latest" }))
                    $Dest = Join-Path $VersionsRoot $VerName
                    $DestBin = Join-Path $Dest "bin"
                    $DestStdlib = Join-Path $Dest "stdlib"
                    New-Item -ItemType Directory -Force -Path $DestBin | Out-Null

                    $ExeDir = Split-Path -Parent $Exe.FullName
                    Copy-Item (Join-Path $ExeDir "*") $DestBin -Force

                    $ExtractedStdlib = Get-ChildItem -Path $ExtractDir -Directory -Filter "stdlib" -Recurse | Select-Object -First 1
                    if ($ExtractedStdlib) {
                        if (Test-Path $DestStdlib) { Remove-Item $DestStdlib -Recurse -Force }
                        Copy-Item $ExtractedStdlib.FullName $DestStdlib -Recurse -Force
                    }
                    $script:InstalledVer = $VerName
                    Write-Host "[kinet] Installed prebuilt release '$VerName' -> $Dest"
                    return
                } catch {
                    # Try next candidate URL
                }
            }
        }

        Write-Host "[kinet] Cloning and building from https://github.com/$TargetRepo.git..."
        $SrcDir = Join-Path $TmpDir "src"
        $CloneArgs = @("clone", "--depth", "1")
        $VerName = "main"
        if ($Version) {
            $CloneArgs += @("--branch", $Version)
            $VerName = Normalize-Ver $Version
        }
        $CloneArgs += @("https://github.com/$TargetRepo.git", $SrcDir)
        & git @CloneArgs
        Install-FromLocalRepo $SrcDir $VerName
    } finally {
        Remove-Item $TmpDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if ($IsLocalRepo) {
    $LocalVer = "local"
    $CmakeFile = Join-Path $RepoRoot.Path "CMakeLists.txt"
    if (Test-Path $CmakeFile) {
        $Match = Select-String -Path $CmakeFile -Pattern 'project\(kinet VERSION ([0-9.]+)' | Select-Object -First 1
        if ($Match) { $LocalVer = $Match.Matches[0].Groups[1].Value }
    }
    Install-FromLocalRepo $RepoRoot.Path $LocalVer
} else {
    Install-FromGitHub $Repo
}

if ($Activate -and $script:InstalledVer -ne "") {
    Set-CurrentVersion $script:InstalledVer
}

if ($UpdatePath -and $Activate) {
    Update-UserPath
}

Write-Host ""
Write-Host "[kinet] Done!" -ForegroundColor Green
Write-Host "  Manage versions:  .\scripts\install.ps1 -List  |  -Use <ver>"
if ($Activate) {
    Write-Host "  Verify install:   kn version"
    Write-Host "  Create project:   kn init my-first-app"
}
