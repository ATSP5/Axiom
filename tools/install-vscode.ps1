# Installs the Axiom extension for VS Code (highlighting, language server, debugger).
# Usage: powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1 [-Insiders] [-Uninstall]
param([switch]$Insiders, [switch]$Uninstall)
$ErrorActionPreference = "Stop"
$src = Join-Path $PSScriptRoot "vscode-axiom"
$pkg = Get-Content (Join-Path $src "package.json") -Raw -Encoding UTF8 | ConvertFrom-Json
$extRoot = Join-Path $env:USERPROFILE ($(if ($Insiders) { ".vscode-insiders" } else { ".vscode" }) + "\extensions")
if (-not (Test-Path $extRoot)) { New-Item -ItemType Directory -Force $extRoot | Out-Null }

# remove earlier versions (also ones copied by hand as axiom-language)
Get-ChildItem $extRoot -Directory | Where-Object { $_.Name -like "axiom.axiom-language*" -or $_.Name -eq "axiom-language" } |
    ForEach-Object { Remove-Item -Recurse -Force $_.FullName; Write-Host "Removed $($_.Name)" }
if ($Uninstall) { Write-Host "Uninstalled. Restart VS Code."; exit 0 }

$dest = Join-Path $extRoot "$($pkg.publisher).$($pkg.name)-$($pkg.version)"
Copy-Item -Recurse -Force $src $dest
Write-Host "Installed the Axiom extension $($pkg.version) in $dest"

# axiom.exe: the extension looks for bin\axiom.exe in the open folder; elsewhere set axiom.path
$exe = Join-Path (Split-Path $PSScriptRoot -Parent) "bin\axiom.exe"
if (Test-Path $exe) {
    Write-Host "Interpreter: $exe (outside this project set in VS Code: `"axiom.path`": `"$($exe -replace '\\','\\')`")"
} else {
    Write-Host "Note: bin\axiom.exe is missing; build the interpreter first (build.bat)."
}
Write-Host "Restart VS Code (or: Ctrl+Shift+P -> Developer: Reload Window)."
