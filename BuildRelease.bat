@echo off

rem Usage: BuildRelease.bat [BUILD_PRESET] [CONFIGURE_PRESET]
rem Without a preset it makes the optimized package with every diagnostic (ALL).
rem BuildReleaseProfile.bat makes what players get.
rem Configure runs automatically when build\<CONFIGURE_PRESET>\CMakeCache.txt
rem is missing. CONFIGURE_PRESET defaults to BUILD_PRESET. One-click wrappers:
rem BuildDev.bat, BuildDevFast.bat, BuildPR.bat, BuildDebug.bat.

set "preset=ALL"
if NOT "%~1" == "" (
    set "preset=%~1"
)
set "configpreset=%preset%"
if NOT "%~2" == "" (
    set "configpreset=%~2"
)

rem A clone without --recursive has empty submodule folders. One is enough to tell.
if not exist "%~dp0extern\SceneWriterFramework\cmake\SWFEmbed.cmake" (
    echo ERROR: the submodules are missing; run: git submodule update --init --recursive
    exit /b 1
)

echo Running build preset %preset% (configure preset %configpreset%)
if "%preset%" == "ALL" echo TIP: use 'BuildDevFast.bat' for fast warm iteration (no optimization, no packaging)

rem Clang and Ninja need Visual Studio's x64 environment (the Windows SDK and
rem the standard library); set it up via vswhere when called from a plain shell.
where cl >nul 2>&1
if NOT ERRORLEVEL 1 goto :skipvsenv
echo Locating Visual Studio...
set "VSRANGE="
if /I "%configpreset%" == "ALL-VS2022" set "VSRANGE=-version [17.0,18.0)"
rem Read vswhere output via a temp file: a for /f backquote command mangles
rem this quoted path (cmd /c quote-stripping; unquoted "(x86)" breaks parsing).
set "VSINSTALL="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo ERROR: vswhere.exe not found; run from a VS x64 developer prompt instead
    exit /b 1
)
"%VSWHERE%" -latest -products * %VSRANGE% -property installationPath > "%TEMP%\cs_vsinstall.txt"
set /p VSINSTALL=<"%TEMP%\cs_vsinstall.txt"
del "%TEMP%\cs_vsinstall.txt" >nul 2>&1
if not defined VSINSTALL (
    echo ERROR: No Visual Studio installation found; run from a VS x64 developer prompt instead
    exit /b 1
)
rem vcvars64 points VCPKG_ROOT at Visual Studio's own vcpkg; yours comes first.
set "USERVCPKG=%VCPKG_ROOT%"
rem 2>&1: vcvars64 prints harmless stderr noise; failure is caught below.
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if %ERRORLEVEL% NEQ 0 (
    echo ERROR: failed to initialize VS x64 toolchain environment
    exit /b 1
)
if defined USERVCPKG set "VCPKG_ROOT=%USERVCPKG%"
:skipvsenv

rem vcpkg builds with the newest Visual Studio unless told otherwise, and its
rem libraries must use the same standard library as the plugin.
if /I NOT "%configpreset%" == "ALL-VS2022" goto :vsready
if NOT "%VisualStudioVersion%" == "17.0" (
    echo ERROR: ALL-VS2022 needs Visual Studio 2022's environment, this shell has another; run from a plain shell instead
    exit /b 1
)
set "VCPKG_VISUAL_STUDIO_PATH=%VSINSTALLDIR:~0,-1%"
:vsready

if not defined CMAKE_BUILD_PARALLEL_LEVEL set "CMAKE_BUILD_PARALLEL_LEVEL=%NUMBER_OF_PROCESSORS%"

rem Complete builds require current Vulkan runtime outputs. Dev-Fast builds only
rem the plugin DLL, so dependency builds are skipped entirely.
if /I "%preset%" == "Dev-Fast" goto :runtimebuildsdone

rem Build staged DXVK DLLs before configuring the package rules.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build-dxvk.ps1"
if errorlevel 1 exit /b 1

rem Build the Streamline fork plugins staged by CMake.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build-streamline.ps1"
if errorlevel 1 exit /b 1
:runtimebuildsdone

rem Dev wrappers set SKIP_CONFIGURE=1 to avoid re-running cmake on warm builds.
rem Shipping and CI builds always reconfigure so file globs (shader lists,
rem feature paths) are never stale -- without this, new or deleted files are
rem missed and the AIO package is incomplete.
set "FRESH="
if not exist "build\%configpreset%\CMakeCache.txt" goto :configure
rem A build folder made with another compiler keeps it until CMake starts over.
findstr /b /c:"CMAKE_CXX_COMPILER:" "build\%configpreset%\CMakeCache.txt" | findstr /i "clang-cl" >nul 2>&1
if errorlevel 1 (
    echo This build folder was made with another compiler; configuring it afresh
    set "FRESH=--fresh"
    goto :configure
)
if NOT "%SKIP_CONFIGURE%" == "1" goto :configure

echo Build folder warm, skipping configure
goto :build

:configure
cmake -S . --preset=%configpreset% %FRESH%
if errorlevel 1 exit /b 1

:build
cmake --build --preset=%preset%
if errorlevel 1 exit /b 1
