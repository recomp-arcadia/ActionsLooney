$ErrorActionPreference = "Stop"

$InputPath = ""
for ($i = 0; $i -lt $args.Count; $i++) {
    if ($args[$i] -eq "--input" -and ($i + 1) -lt $args.Count) {
        $InputPath = $args[++$i]
    }
}

if (-not $InputPath) {
    Write-Error "Usage: scripts/recomp.ps1 --input `"<path.iso|.chd>`""
    exit 2
}

if (-not (Test-Path $InputPath)) {
    Write-Error "Input file not found: $InputPath"
    exit 1
}

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$LogsDir = Join-Path $RepoRoot "logs"
New-Item -ItemType Directory -Force -Path $LogsDir | Out-Null

function Resolve-VsBuildEnv {
    $VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $VsPath = ""
    if (Test-Path $VsWhere) {
        $VsPath = (& $VsWhere -all -products * -property installationPath | Select-Object -First 1)
    }
    if (-not $VsPath -and (Test-Path "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools")) {
        $VsPath = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools"
    }
    if ($VsPath) {
        $CmakeBin = Join-Path $VsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
        $NinjaBin = Join-Path $VsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
        if (Test-Path $CmakeBin) { $env:PATH = "$CmakeBin;$env:PATH" }
        if (Test-Path $NinjaBin) { $env:PATH = "$NinjaBin;$env:PATH" }
        $Vcvars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $Vcvars) { return $Vcvars }
    }
    return ""
}

$Vcvars64 = Resolve-VsBuildEnv
function Invoke-BuildCmd([string]$Command, [string]$LogFile) {
    if ($Vcvars64) {
        cmd /c "call `"$Vcvars64`" >nul 2>&1 && $Command > `"$LogFile`" 2>&1"
    } else {
        cmd /c "$Command > `"$LogFile`" 2>&1"
    }
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Command failed (exit $LASTEXITCODE). Filtered log ($LogFile):"
        python (Join-Path $RepoRoot "scripts\filter_log.py") $LogFile
        exit $LASTEXITCODE
    }
}

$BuildDir = Join-Path $RepoRoot "build"
$PrepareExe = Join-Path $BuildDir "ltbia_prepare.exe"
$ElfPath = Join-Path $RepoRoot "dumps\elf\SLES_517.94"
$AssetsDir = Join-Path $RepoRoot "assets"

if (-not (Test-Path $PrepareExe)) {
    Write-Host "Building ltbia_prepare..."
    Invoke-BuildCmd "cmake -S `"$RepoRoot`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLTBIA_BUILD_PS2RECOMP=OFF" (Join-Path $LogsDir "configure_prepare.log")
    Invoke-BuildCmd "cmake --build `"$BuildDir`" --target ltbia_prepare" (Join-Path $LogsDir "build_prepare.log")
}

if (-not (Test-Path $ElfPath)) {
    Write-Host "Extracting SLES_517.94..."
    & $PrepareExe --input $InputPath --out (Join-Path $RepoRoot "dumps\elf") --extract-elf-only
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$HasAssets = (Test-Path $AssetsDir) -and ((Get-ChildItem $AssetsDir -Force | Select-Object -First 1) -ne $null)
if (-not $HasAssets) {
    Write-Host "Extracting game assets to assets/..."
    & $PrepareExe --input $InputPath --out $AssetsDir
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$RecompBuildDir = Join-Path $BuildDir "ps2recomp"
$RecompSrcDir = Join-Path $RepoRoot "external\PS2Recomp"
$RecompExe = Join-Path $RecompBuildDir "ps2xRecomp\ps2_recomp.exe"

if (-not (Test-Path $RecompExe)) {
    Write-Host "Configuring and building ps2_recomp (RelWithDebInfo)..."
    Invoke-BuildCmd "cmake -S `"$RecompSrcDir`" -B `"$RecompBuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPS2X_BUILD_RECOMP=ON -DPS2X_BUILD_RUNTIME=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF" (Join-Path $LogsDir "configure_recomp.log")
    Invoke-BuildCmd "cmake --build `"$RecompBuildDir`" --target ps2_recomp" (Join-Path $LogsDir "build_recomp.log")
}

$TomlPath = Join-Path $RepoRoot "config\sles_51794.toml"
if (-not (Test-Path $TomlPath)) {
    $GhidraDefault = if ($env:GHIDRA_INSTALL_DIR) { $env:GHIDRA_INSTALL_DIR } else { "D:\ghidra" }
    if (Test-Path (Join-Path $GhidraDefault "support\analyzeHeadless.bat")) {
        & (Join-Path $PSScriptRoot "export_ghidra.ps1") -GhidraDir $GhidraDefault
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } else {
        Write-Error "Missing $TomlPath and Ghidra not found. Run scripts/export_ghidra.ps1 first."
        exit 1
    }
}

Write-Host "Running ps2_recomp (multi-file output -> generated/)..."
New-Item -ItemType Directory -Force -Path (Join-Path $RepoRoot "generated") | Out-Null
Push-Location $RepoRoot
try {
    & $RecompExe $TomlPath *> (Join-Path $LogsDir "recomp.log")
    if ($LASTEXITCODE -ne 0) {
        Write-Error "ps2_recomp failed. Filtered log:"
        python (Join-Path $RepoRoot "scripts\filter_log.py") (Join-Path $LogsDir "recomp.log")
        exit $LASTEXITCODE
    }
} finally {
    Pop-Location
}

Write-Host "Configuring and building ActionsLooney (RelWithDebInfo)..."
Invoke-BuildCmd "cmake -S `"$RepoRoot`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLTBIA_BUILD_PS2RECOMP=ON" (Join-Path $LogsDir "configure.log")
Invoke-BuildCmd "cmake --build `"$BuildDir`"" (Join-Path $LogsDir "build.log")

Write-Host "Recompilation and RelWithDebInfo build succeeded."
