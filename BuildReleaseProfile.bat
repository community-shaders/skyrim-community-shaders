@echo off
rem One-click release profile: ThinLTO, full PDB, AIO folder and package, with
rem DevBench, NvPerf, Tracy and SPIR-V debug info off.
setlocal
call "%~dp0BuildRelease.bat" Release
set "exit_code=%ERRORLEVEL%"
endlocal & exit /b %exit_code%
