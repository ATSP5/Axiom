# Instaluje rozszerzenie Axiom do VS Code (podświetlanie, serwer języka, debugger).
# Użycie: powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1 [-Insiders] [-Uninstall]
param([switch]$Insiders, [switch]$Uninstall)
$ErrorActionPreference = "Stop"
$src = Join-Path $PSScriptRoot "vscode-axiom"
$pkg = Get-Content (Join-Path $src "package.json") -Raw -Encoding UTF8 | ConvertFrom-Json
$extRoot = Join-Path $env:USERPROFILE ($(if ($Insiders) { ".vscode-insiders" } else { ".vscode" }) + "\extensions")
if (-not (Test-Path $extRoot)) { New-Item -ItemType Directory -Force $extRoot | Out-Null }

# usuń wcześniejsze wersje (także ręcznie skopiowane jako axiom-language)
Get-ChildItem $extRoot -Directory | Where-Object { $_.Name -like "axiom.axiom-language*" -or $_.Name -eq "axiom-language" } |
    ForEach-Object { Remove-Item -Recurse -Force $_.FullName; Write-Host "Usunięto $($_.Name)" }
if ($Uninstall) { Write-Host "Odinstalowano. Uruchom ponownie VS Code."; exit 0 }

$dest = Join-Path $extRoot "$($pkg.publisher).$($pkg.name)-$($pkg.version)"
Copy-Item -Recurse -Force $src $dest
Write-Host "Zainstalowano rozszerzenie Axiom $($pkg.version) w $dest"

# axiom.exe: rozszerzenie szuka bin\axiom.exe w otwartym folderze; poza projektem ustaw axiom.path
$exe = Join-Path (Split-Path $PSScriptRoot -Parent) "bin\axiom.exe"
if (Test-Path $exe) {
    Write-Host "Interpreter: $exe (poza tym projektem ustaw w VS Code: `"axiom.path`": `"$($exe -replace '\\','\\')`")"
} else {
    Write-Host "Uwaga: brak bin\axiom.exe — zbuduj interpreter (build.bat)."
}
Write-Host "Uruchom ponownie VS Code (albo: Ctrl+Shift+P -> Developer: Reload Window)."
