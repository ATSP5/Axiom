# Uruchamia testy Axiom (stdout + stderr + kod wyjścia porównywane z plikiem .out):
#   tests/test_*.ax    — skrypt uruchamiany poleceniem `axiom plik.ax`
#   tests/repl_*.in    — wejście konsoli interaktywnej (`axiom` bez argumentów, stdin z pliku)
#   tests/cmd_*.args   — argumenty polecenia (po jednym w linii), np. test / fmt / doc / migrate
# Użycie:  powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1 [-Update] [-Filter tekst]
param([switch]$Update, [string]$Filter = "")
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$root = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $root "bin\axiom.exe"
if (-not (Test-Path $exe)) { $exe = Join-Path $root "bin/axiom" }
if (-not (Test-Path $exe)) { Write-Host "Brak bin\axiom.exe - uruchom najpierw build.bat"; exit 2 }
Push-Location $PSScriptRoot
$ok = 0; $fail = 0
$utf8 = New-Object System.Text.UTF8Encoding $false

function Invoke-Axiom([string[]]$argList, [string]$stdinText) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.Arguments = ($argList | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.RedirectStandardInput = $true
    $psi.UseShellExecute = $false
    $psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
    $psi.StandardErrorEncoding = [System.Text.Encoding]::UTF8
    $psi.WorkingDirectory = $PSScriptRoot
    $psi.EnvironmentVariables["AXIOM_LANG"] = "pl"
    if ($argList -and "$($argList[0])" -like "*brak_karty*") { $psi.EnvironmentVariables["AXIOM_CUDA"] = "0" }
    if ($argList -and "$($argList[0])" -like "*strumienie*") { $psi.EnvironmentVariables["AXIOM_CUDA_VIRTUAL"] = "2" }
    $p = [System.Diagnostics.Process]::Start($psi)
    if ($stdinText) {
        $bytes = $utf8.GetBytes($stdinText)
        $p.StandardInput.BaseStream.Write($bytes, 0, $bytes.Length)
    }
    $p.StandardInput.Close()
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    $p.WaitForExit()
    return ($outTask.Result + $errTask.Result + "[exit $($p.ExitCode)]`n") -replace "`r`n", "`n"
}

# Funkcje matematyczne różnych systemów różnią się na ostatnich cyfrach. Zgodność z dokładnością 1e-9 wystarcza,
# ale tylko dla liczb zapisanych z co najmniej 15 cyframi; reszta tekstu musi być identyczna.
$number = '\d+\.\d+(?:e[+-]?\d+)?'
function Test-Same([string]$a, [string]$e) {
    if ($a -ceq $e) { return $true }
    if (($a -replace $number, '#') -cne ($e -replace $number, '#')) { return $false }
    $x = [regex]::Matches($a, $number); $y = [regex]::Matches($e, $number)
    $inv = [Globalization.CultureInfo]::InvariantCulture
    for ($i = 0; $i -lt $x.Count; $i++) {
        $p = $x[$i].Value; $q = $y[$i].Value
        if ($p -ceq $q) { continue }
        $digits = [Math]::Max((($p -replace 'e.*', '') -replace '\.', '').TrimStart('0').Length, (($q -replace 'e.*', '') -replace '\.', '').TrimStart('0').Length)
        $u = [double]::Parse($p, $inv); $v = [double]::Parse($q, $inv)
        if ($digits -lt 15 -or [Math]::Abs($u - $v) -gt 1e-9 * [Math]::Max([Math]::Abs($u), [Math]::Abs($v))) { return $false }
    }
    return $true
}

$cases = @()
foreach ($t in Get-ChildItem -Filter "test_*.ax" | Sort-Object Name) { $cases += ,@($t, "script") }
foreach ($t in Get-ChildItem -Filter "repl_*.in" | Sort-Object Name) { $cases += ,@($t, "repl") }
foreach ($t in Get-ChildItem -Filter "cmd_*.args" | Sort-Object Name) { $cases += ,@($t, "cmd") }

foreach ($c in $cases) {
    $t = $c[0]; $kind = $c[1]
    if ($Filter -and $t.Name -notlike "*$Filter*") { continue }
    $expectedFile = [IO.Path]::ChangeExtension($t.FullName, ".out")
    switch ($kind) {
        "script" { $actual = Invoke-Axiom @($t.Name) "" }
        "repl"   { $actual = Invoke-Axiom @() ([IO.File]::ReadAllText($t.FullName)) }
        "cmd"    {
            $argList = [IO.File]::ReadAllLines($t.FullName) | Where-Object { $_ -ne "" }
            $actual = Invoke-Axiom $argList ""
        }
    }
    if ($Update -or -not (Test-Path $expectedFile)) {
        [IO.File]::WriteAllText($expectedFile, $actual, $utf8)
        Write-Host "ZAPISANO  $($t.Name)"
        continue
    }
    $expected = [IO.File]::ReadAllText($expectedFile) -replace "`r`n", "`n"
    if (Test-Same $actual $expected) { $ok++; Write-Host "OK        $($t.Name)" }
    else {
        $fail++
        Write-Host "BŁĄD      $($t.Name)" -ForegroundColor Red
        $a = $actual -split "`n"; $e = $expected -split "`n"
        for ($i = 0; $i -lt [Math]::Max($a.Count, $e.Count); $i++) {
            if (-not (Test-Same "$($a[$i])" "$($e[$i])")) { Write-Host "  linia $($i+1):`n    oczekiwano: $($e[$i])`n    otrzymano:  $($a[$i])"
                if ($env:GITHUB_ACTIONS) { Write-Host "::error title=$($t.Name)::linia $($i+1): oczekiwano: $($e[$i]) | otrzymano: $($a[$i])" }
                break }
        }
    }
}
Pop-Location
Write-Host "`nWynik: $ok zaliczonych, $fail niezaliczonych"
if ($fail -gt 0) { exit 1 }
