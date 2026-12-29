# Porównuje funkcje @jit z tymi samymi algorytmami w C++ (najlepszy z 5 pomiarów, bez czasu kompilacji).
# Użycie: powershell -ExecutionPolicy Bypass -File bench\native.ps1 [-Exe bin\axiom.exe]
param([string]$Exe = "$PSScriptRoot\..\bin\axiom.exe")
$ErrorActionPreference = "Stop"
$tmp = Join-Path ([IO.Path]::GetTempPath()) "axiom-bench-native"
New-Item -ItemType Directory -Force $tmp | Out-Null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$bat = "@call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>&1`r`n@cl /nologo /utf-8 /std:c++17 /O2 /EHsc /MT `"$PSScriptRoot\native.cpp`" /Fo`"$tmp\native.obj`" /Fe`"$tmp\native.exe`" >`"$tmp\cl.log`""
[IO.File]::WriteAllText("$tmp\build.bat", $bat)
& "$tmp\build.bat"
if ($LASTEXITCODE -ne 0) { Get-Content "$tmp\cl.log"; exit 1 }
$inv = [Globalization.CultureInfo]::InvariantCulture
$cpp = @{}
foreach ($l in (& "$tmp\native.exe")) { $p = $l.Split(";"); $cpp[$p[0]] = [double]::Parse($p[1], $inv) }
"{0,-10}{1,12}{2,12}{3,10}" -f "test", "@jit ms", "C++ ms", "x C++"
foreach ($l in (& $Exe "$PSScriptRoot\native.ax")) {
    $p = $l.Split(";"); $t = [double]::Parse($p[1], $inv)
    if ($cpp.ContainsKey($p[0])) { "{0,-10}{1,12:N3}{2,12:N3}{3,10:N2}" -f $p[0], $t, $cpp[$p[0]], ($t / $cpp[$p[0]]) }
    else { "{0,-10}{1,12:N3}   (200 000 wywolan z interpretera)" -f $p[0], $t }
}
