@echo off
rem One-click fast iteration build: /Od, full PDB, DLL only (no packaging,
rem no shader tests). Never ship these binaries.
setlocal
set "SKIP_CONFIGURE=1"
call "%~dp0BuildRelease.bat" Dev-Fast
set "exit_code=%ERRORLEVEL%"
endlocal & exit /b %exit_code%
