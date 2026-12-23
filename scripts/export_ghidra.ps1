param(
    [string]$GhidraDir = $(if ($env:GHIDRA_INSTALL_DIR) { $env:GHIDRA_INSTALL_DIR } else { "D:\ghidra" }),
    [string]$ElfPath = "dumps/elf/SLES_517.94",
    [string]$ConfigDir = "config",
    [string]$BaseName = "sles_51794",
    [string]$JavaHome = $(if ($env:JAVA_HOME) { $env:JAVA_HOME } elseif (Test-Path "D:\jdk-27.0.1.1") { "D:\jdk-27.0.1.1" } else { "" })
)

$ErrorActionPreference = "Stop"

if ($JavaHome -and (Test-Path $JavaHome)) {
    $env:JAVA_HOME = $JavaHome
    $env:PATH = (Join-Path $JavaHome "bin") + ";" + $env:PATH
}

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$AnalyzeHeadless = Join-Path $GhidraDir "support\analyzeHeadless.bat"
if (-not (Test-Path $AnalyzeHeadless)) {
    Write-Error "analyzeHeadless.bat not found at: $AnalyzeHeadless"
    exit 1
}

$ElfAbs = if ([System.IO.Path]::IsPathRooted($ElfPath)) { $ElfPath } else { Join-Path $RepoRoot $ElfPath }
if (-not (Test-Path $ElfAbs)) {
    Write-Error "Boot ELF not found at: $ElfAbs"
    exit 1
}

$ConfigAbs = if ([System.IO.Path]::IsPathRooted($ConfigDir)) { $ConfigDir } else { Join-Path $RepoRoot $ConfigDir }
$LogsDir = Join-Path $RepoRoot "logs"
$TmpRoot = Join-Path $RepoRoot "dumps\ghidra_tmp"
$ProjDir = Join-Path $TmpRoot "proj"
$ScriptDir = Join-Path $RepoRoot "external\PS2Recomp\ps2xRecomp\tools\ghidra"

New-Item -ItemType Directory -Force -Path $ConfigAbs, $LogsDir, $ProjDir | Out-Null

$TomlAbs = Join-Path $ConfigAbs "$BaseName.toml"
$CsvAbs = Join-Path $ConfigAbs "$BaseName.csv"
$LogAbs = Join-Path $LogsDir "ghidra_export.log"

Write-Host "Running Ghidra headless export..."
$ErrLogAbs = Join-Path $LogsDir "ghidra_export.err.log"
$ProcArgs = @(
    "`"$ProjDir`"",
    "`"ltbia_proj`"",
    "-import", "`"$ElfAbs`"",
    "-overwrite",
    "-scriptPath", "`"$ScriptDir`"",
    "-postScript", "ExportPS2Functions.java", "`"$TomlAbs`"", "`"$CsvAbs`"",
    "-deleteProject"
)
$Proc = Start-Process -FilePath $AnalyzeHeadless -ArgumentList $ProcArgs -Wait -NoNewWindow -PassThru -RedirectStandardOutput $LogAbs -RedirectStandardError $ErrLogAbs
if (Test-Path $ErrLogAbs) {
    $ErrText = Get-Content -Raw $ErrLogAbs
    if ($ErrText) { Add-Content -Path $LogAbs -Value $ErrText }
    Remove-Item $ErrLogAbs -Force -ErrorAction SilentlyContinue
}
$ExitCode = $Proc.ExitCode
if (Test-Path $TmpRoot) {
    Remove-Item -Recurse -Force $TmpRoot -ErrorAction SilentlyContinue
}

if ($ExitCode -ne 0) {
    Write-Error "analyzeHeadless failed with exit code $ExitCode. See $LogAbs"
    exit $ExitCode
}

if (-not (Test-Path $TomlAbs) -or -not (Test-Path $CsvAbs)) {
    Write-Error "Expected output files not created ($TomlAbs, $CsvAbs). See $LogAbs"
    exit 1
}

# Normalize paths in TOML to repo-relative values
$TomlText = Get-Content -Raw -Encoding UTF8 $TomlAbs
$TomlText = $TomlText -replace '(?m)^input\s*=.*$', 'input = "dumps/elf/SLES_517.94"'
$TomlText = $TomlText -replace '(?m)^output\s*=.*$', 'output = "generated"'
$TomlText = $TomlText -replace '(?m)^ghidra_output\s*=.*$', "ghidra_output = `"config/$BaseName.csv`""
$TomlText = $TomlText -replace '(?m)^single_file_output\s*=.*$', 'single_file_output = false'
[System.IO.File]::WriteAllText($TomlAbs, $TomlText, [System.Text.UTF8Encoding]::new($false))

Write-Host "Ghidra export complete: $TomlAbs, $CsvAbs"
