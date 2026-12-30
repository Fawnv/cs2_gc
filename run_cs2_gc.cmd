@echo off
rem Starts CS2 with cs2_gc (always -insecure, VAC off) and cleans up after it.
rem Normal CS2 is unaffected: launch it from Steam as usual.
rem
rem cs2_gc.exe has to sit next to cs2.exe to start the engine, so it is copied
rem there only for this session. Existing files are never overwritten.
rem Keep this window open while playing. After interruption, inspect the leftover
rem launcher manually. Existing data directories and crash dumps are preserved.
rem Extra launch options are passed through, e.g.  run_cs2_gc.cmd -novid -console
setlocal

rem edit if CS2 lives somewhere else (cleanup_cs2_folder.cmd uses the same value)
set "CS2_ROOT=C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive"
set "CS2_BIN=%CS2_ROOT%\game\bin\win64"
set "GC_DATA=%~dp0release\cs2_gc"

if not exist "%CS2_BIN%\cs2.exe" (
    echo CS2 not found in "%CS2_BIN%". Edit CS2_BIN at the top of this file.
    pause
    exit /b 1
)

set "GC_COPY_FROM=%~dp0release\cs2_gc.exe"
set "GC_COPY_TO=%CS2_BIN%\cs2_gc.exe"
rem The no-overwrite copy also refuses collisions with another session.
powershell.exe -NoProfile -NonInteractive -Command "try { [IO.File]::Copy($env:GC_COPY_FROM,$env:GC_COPY_TO,$false) } catch { Write-Error $_; exit 1 }" || (
    echo Could not create a new launcher copy; existing files were left untouched.
    pause
    exit /b 1
)

echo CS2 with cs2_gc is running. Inventory editor: http://127.0.0.1:13001/
echo Keep this window open so it can remove its own launcher copy.
start "" /wait "%CS2_BIN%\cs2_gc.exe" -insecure -gcdata "%GC_DATA%" %*

rem Only remove the unmodified regular file this call created, never a directory/link.
if not exist "%GC_COPY_TO%" exit /b 0
powershell.exe -NoProfile -NonInteractive -Command "try { $p=$env:GC_COPY_TO; $a=[IO.File]::GetAttributes($p); if ($a -band ([IO.FileAttributes]::Directory -bor [IO.FileAttributes]::ReparsePoint)) { exit 1 }; $fc=Join-Path $env:SystemRoot 'System32\fc.exe'; & $fc /B $env:GC_COPY_FROM $p > $null; if ($LASTEXITCODE -ne 0) { exit 1 }; [IO.File]::Delete($p) } catch { Write-Error $_; exit 1 }" || goto keep_copy
exit /b 0

:keep_copy
echo Launcher copy changed or could not be verified; leaving it in place.
exit /b 1
