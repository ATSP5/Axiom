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
    if ($actual -eq $expected) { $ok++; Write-Host "OK        $($t.Name)" }
    else {
        $fail++
        Write-Host "BŁĄD      $($t.Name)" -ForegroundColor Red
        $a = $actual -split "`n"; $e = $expected -split "`n"
        $diffs = @()
        for ($i = 0; $i -lt [Math]::Max($a.Count, $e.Count); $i++) {
            if ($a[$i] -ne $e[$i]) {
                if ($diffs.Count -eq 0) { Write-Host "  linia $($i+1):`n    oczekiwano: $($e[$i])`n    otrzymano:  $($a[$i])" }
                $diffs += "linia $($i+1): oczekiwano: $($e[$i]) | otrzymano: $($a[$i])"
                if ($diffs.Count -ge 6) { break }
            }
        }
        # w GitHub Actions: adnotacja widoczna w podsumowaniu przebiegu (bez otwierania logu)
        if ($env:GITHUB_ACTIONS) {
            $msg = ($diffs -join ' || ') -replace '%', '%25' -replace "`r", '' -replace "`n", ' '
            Write-Host "::error title=$($t.Name)::$msg"
        }
    }
}
Pop-Location
Write-Host "`nWynik: $ok zaliczonych, $fail niezaliczonych"
if ($fail -gt 0) { exit 1 }
