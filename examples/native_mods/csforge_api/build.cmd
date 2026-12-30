@echo off
rem Builds csforge_api.dll for cs2_gc\native_mods (x64, static CRT).
setlocal

set "OUT=%~dp0..\..\..\release\cs2_gc\native_mods\csforge_api.dll"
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
    csforge_api.cpp ^
    /Fe:"%OUT%" /link /IMPLIB:csforge_api.lib user32.lib || (popd & exit /b 1)
popd

del /q "%~dp0csforge_api.obj" "%~dp0csforge_api.lib" "%~dp0csforge_api.exp" 2>nul
echo Built %OUT%
