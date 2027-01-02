# Installs the Axiom extension for VS Code (highlighting, language server, debugger).
# Usage: powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1 [-Insiders] [-Uninstall]
# VS Code ignores (and later deletes) extension folders that are only copied, so a .vsix package is built and installed.
param([switch]$Insiders, [switch]$Uninstall)
$ErrorActionPreference = "Stop"
$src = Join-Path $PSScriptRoot "vscode-axiom"
$pkg = Get-Content (Join-Path $src "package.json") -Raw -Encoding UTF8 | ConvertFrom-Json
$id = "$($pkg.publisher).$($pkg.name)"
$extRoot = Join-Path $env:USERPROFILE ($(if ($Insiders) { ".vscode-insiders" } else { ".vscode" }) + "\extensions")

# the VS Code command line: from PATH or from the usual installation folders
$cli = if ($Insiders) { "code-insiders.cmd" } else { "code.cmd" }
$app = if ($Insiders) { "Microsoft VS Code Insiders" } else { "Microsoft VS Code" }
$code = @(Get-Command $cli -CommandType Application -ErrorAction SilentlyContinue | ForEach-Object { $_.Source }) +
        @("$env:LOCALAPPDATA\Programs\$app\bin\$cli", "$env:ProgramFiles\$app\bin\$cli") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $code) { Write-Host "VS Code not found ($cli is neither in PATH nor in the usual folders)."; exit 1 }

# folders copied by earlier versions of this script, which VS Code does not know about
$list = Join-Path $extRoot "extensions.json"
$known = if (Test-Path $list) { Get-Content $list -Raw -Encoding UTF8 } else { "" }
if (Test-Path $extRoot) {
    Get-ChildItem $extRoot -Directory |
        Where-Object { ($_.Name -like "$id-*" -or $_.Name -eq "axiom-language") -and -not $known.Contains("`"$($_.Name)`"") } |
        ForEach-Object { Remove-Item -Recurse -Force $_.FullName; Write-Host "Removed the unregistered copy $($_.Name)" }
}
if ($Uninstall) {
    if (@(& $code --list-extensions) -contains $id) {
        & $code --uninstall-extension $id
        if ($LASTEXITCODE -ne 0) { Write-Host "Uninstalling failed."; exit 1 }
    }
    Write-Host "Uninstalled. Restart VS Code."
    exit 0
}

# the .vsix package: a zip with the extension in extension/ and two description files
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$exe = Join-Path (Split-Path $PSScriptRoot -Parent) "bin\axiom.exe"
$vsix = Join-Path ([IO.Path]::GetTempPath()) "axiom-$([Guid]::NewGuid().ToString('N')).vsix"
$esc = { param($s) [Security.SecurityElement]::Escape($s) }
try {
    $zip = [IO.Compression.ZipFile]::Open($vsix, "Create")
    try {
        $addText = {
            param($name, $text)
            $w = New-Object IO.StreamWriter($zip.CreateEntry($name).Open(), (New-Object Text.UTF8Encoding $false))
            try { $w.Write($text) } finally { $w.Dispose() }
        }
        & $addText "[Content_Types].xml" '<?xml version="1.0" encoding="utf-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="json" ContentType="application/json"/><Default Extension="js" ContentType="application/javascript"/><Default Extension="txt" ContentType="text/plain"/><Default Extension="md" ContentType="text/markdown"/><Default Extension="vsixmanifest" ContentType="text/xml"/></Types>'
        & $addText "extension.vsixmanifest" @"
<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
  <Metadata>
    <Identity Language="en-US" Id="$(& $esc $pkg.name)" Version="$(& $esc $pkg.version)" Publisher="$(& $esc $pkg.publisher)"/>
    <DisplayName>$(& $esc $pkg.displayName)</DisplayName>
    <Description xml:space="preserve">$(& $esc $pkg.description)</Description>
    <Properties><Property Id="Microsoft.VisualStudio.Code.Engine" Value="$(& $esc $pkg.engines.vscode)"/></Properties>
  </Metadata>
  <Installation><InstallationTarget Id="Microsoft.VisualStudio.Code"/></Installation>
  <Dependencies/>
  <Assets><Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true"/></Assets>
</PackageManifest>
"@
        Get-ChildItem $src -Recurse -File | ForEach-Object {
            $rel = $_.FullName.Substring($src.Length + 1).Replace("\", "/")
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $_.FullName, "extension/$rel")
        }
        # lets the extension find the interpreter when another folder is open
        if (Test-Path $exe) { & $addText "extension/interpreter.txt" $exe }
    } finally { $zip.Dispose() }

    & $code --install-extension $vsix --force
    if ($LASTEXITCODE -ne 0) { Write-Host "Installing the extension failed."; exit 1 }
} finally { if (Test-Path $vsix) { Remove-Item -Force $vsix } }

if (@(& $code --list-extensions) -notcontains $id) { Write-Host "VS Code does not list $id after installing."; exit 1 }
Write-Host "Installed the Axiom extension $($pkg.version)."
if (Test-Path $exe) { Write-Host "Interpreter: $exe (another one: the axiom.path setting in VS Code)" }
else { Write-Host "Note: bin\axiom.exe is missing; build the interpreter (build.bat) and run this script again." }
Write-Host "Restart VS Code (or: Ctrl+Shift+P -> Developer: Reload Window)."
