@echo off
rem Builds hello_native_mod.dll for cs2_gc\native_mods (x64, static CRT).
setlocal

set "OUT=%~dp0..\..\release\cs2_gc\native_mods\hello_native_mod.dll"
if not "%~1"=="" set "OUT=%~1"
for %%I in ("%OUT%") do if not exist "%%~dpI" mkdir "%%~dpI"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo Visual Studio 2022 not found
    exit /b 1
)

call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

cl /nologo /LD /O2 /MT /W4 "%~dp0hello_native_mod.c" /Fe:"%OUT%" /Fo:"%~dp0hello_native_mod.obj" /link /IMPLIB:"%~dp0hello_native_mod.lib" || exit /b 1
del /q "%~dp0hello_native_mod.obj" "%~dp0hello_native_mod.lib" "%~dp0hello_native_mod.exp" 2>nul
echo Built %OUT%
