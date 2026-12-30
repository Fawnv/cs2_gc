@echo off
rem Standalone cleanup cannot tell who created the files in the game folder.
rem In particular, cs2_gc\ can be a user's only copy of their inventory and mods.
if /I not "%~1"=="/quiet" echo No files removed. Review any leftover launcher manually; keep data folders and crash dumps.
exit /b 0
