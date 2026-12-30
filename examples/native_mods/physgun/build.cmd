@echo off
rem Builds physgun.dll for cs2_gc\native_mods (x64, static CRT).
setlocal

set "OUT=%~dp0..\..\..\release\cs2_gc\native_mods\physgun.dll"
if not "%~1"=="" set "OUT=%~1"
for %%I in ("%OUT%") do if not exist "%%~dpI" mkdir "%%~dpI"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo Visual Studio 2022 not found
    exit /b 1
)

call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

pushd "%~dp0"
cl /nologo /LD /O2 /MT /W4 /std:c++20 /EHsc /utf-8 /D_CRT_SECURE_NO_WARNINGS /D_SILENCE_CXX20_U8PATH_DEPRECATION_WARNING ^
    /I"%~dp0..\..\..\cs2_gc" ^
    physgun.cpp pg_engine.cpp ^
    /Fe:"%OUT%" /link /IMPLIB:physgun.lib user32.lib || (popd & exit /b 1)
popd

del /q "%~dp0physgun.obj" "%~dp0pg_engine.obj" "%~dp0physgun.lib" "%~dp0physgun.exp" 2>nul
echo Built %OUT%
