# Porównuje interpreter Axiom (bez @jit) z CPythonem: ten sam kod, najlepszy z 5 pomiarów.
# Użycie: powershell -ExecutionPolicy Bypass -File bench\run.ps1 [-Exe bin\axiom.exe] [-Python python]
param([string]$Exe = "$PSScriptRoot\..\bin\axiom.exe", [string]$Python = "python")
$ErrorActionPreference = "Stop"
$ax = & $Exe "$PSScriptRoot\interp.ax"
if ($LASTEXITCODE -ne 0) { $ax; exit 1 }
$py = & $Python "$PSScriptRoot\interp.py"
if ($LASTEXITCODE -ne 0) { $py; exit 1 }
$inv = [Globalization.CultureInfo]::InvariantCulture
$logs = 0.0; $bad = 0
"{0,-14}{1,12}{2,12}{3,10}" -f "test", "Axiom ms", "CPython ms", "x CPython"
for ($i = 0; $i -lt $py.Count; $i++) {
    $a = $ax[$i].Split(";"); $p = $py[$i].Split(";")
    $ta = [double]::Parse($a[1], $inv); $tp = [double]::Parse($p[1], $inv)
    $r = $ta / $tp; $logs += [Math]::Log($r)
    $note = ""
    if ($a[2] -ne $p[2]) { $note = "  ROZNE WYNIKI: $($a[2]) / $($p[2])"; $bad++ }
    ("{0,-14}{1,12:N1}{2,12:N1}{3,10:N2}{4}" -f $a[0], $ta, $tp, $r, $note)
}
"srednia geometryczna: {0:N2}" -f [Math]::Exp($logs / $py.Count)
if ($bad) { exit 1 }
