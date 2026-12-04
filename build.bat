@echo off
rem Buduje interpreter Axiom (bin\axiom.exe) kompilatorem MSVC.
rem Uzycie: build.bat [debug]
setlocal
set "ROOT=%~dp0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"

where cl >nul 2>nul
if not errorlevel 1 goto :compile

if not exist "%VSWHERE%" goto :novs
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto :novs
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
goto :compile

:novs
echo Nie znaleziono Visual Studio z narzedziami C++ (Desktop development with C++).
exit /b 1

:compile
if not exist "%ROOT%bin" mkdir "%ROOT%bin"
if not exist "%ROOT%build" mkdir "%ROOT%build"
set "OPT=/O2 /DNDEBUG"
if /i "%~1"=="debug" set "OPT=/Od /Zi /DDEBUG"

cl /nologo /std:c++20 /EHsc /utf-8 /W3 /bigobj /MP /D_CRT_SECURE_NO_WARNINGS %OPT% /Fo"%ROOT%build\\" /Fd"%ROOT%build\\" "%ROOT%src\*.cpp" /Fe"%ROOT%bin\axiom.exe" /link /STACK:268435456
if errorlevel 1 exit /b 1
echo Zbudowano: %ROOT%bin\axiom.exe
