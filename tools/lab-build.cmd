@echo off
rem Builds a worktree the way the shared test lab wants it: it waits while a timing run holds the lab, then builds at
rem below-normal priority with a few jobs. Leads build only through this script.
rem
rem   tools\lab-build.cmd [--configure] <worktree> [build dir] [-j N]
rem
rem The build dir defaults to build\Opt and N to 4 (three leads share 16 cores with the game). --configure first runs the Dev-Fast preset into the build dir
rem (optimized, the libraries in extern\ too, no Aftermath, no Tracy). From bash: cmd //c "tools\lab-build.cmd C:\path\to\worktree".
rem A build dir configured here sees its worktree as W:\ (build-root.py), so seed-build.py can copy it to another worktree.
rem Run it from the main checkout (cs-org-dxvk\tools\lab-build.cmd) for any worktree: the hold is read by the cs-test beside
rem this script, and the hold file is the lab's (<CS-AB root>\lab\hold.json), the same from every worktree.
rem CS_TEST_MAIN names another checkout whose cs-test to use.
setlocal EnableExtensions
rem The script's folder, before shift moves %0.
set "SCRIPTDIR=%~dp0"

set "CONFIGURE="
set "WORKTREE="
set "BUILDDIR="
set "JOBS=4"

:args
if "%~1"=="" goto :argsdone
if /i "%~1"=="--configure" (
    set "CONFIGURE=1"
    shift
    goto :args
)
if /i "%~1"=="-j" (
    set "JOBS=%~2"
    shift
    shift
    goto :args
)
if not defined WORKTREE (
    set "WORKTREE=%~f1"
) else if not defined BUILDDIR (
    set "BUILDDIR=%~1"
) else (
    echo lab-build: unexpected argument %1
    exit /b 2
)
shift
goto :args
:argsdone

if not defined WORKTREE (
    echo usage: lab-build.cmd [--configure] ^<worktree^> [build dir] [-j N]
    exit /b 2
)
if not exist "%WORKTREE%\CMakeLists.txt" (
    echo lab-build: %WORKTREE% is not a Community Shaders worktree
    exit /b 2
)
if not defined BUILDDIR set "BUILDDIR=build\Opt"

for %%W in ("%WORKTREE%") do set "WAITER=%%~nxW"

rem The cs-test beside this script: run it from the main checkout, so every worktree uses the same one.
if not defined CS_TEST_MAIN for %%M in ("%SCRIPTDIR%..") do set "CS_TEST_MAIN=%%~fM"
set "CSTEST=%CS_TEST_MAIN%\tools\cs-test\cs_test.py"
if not exist "%CSTEST%" (
    echo lab-build: no cs-test at %CSTEST%: set CS_TEST_MAIN to the main checkout
    exit /b 2
)

rem Visual Studio's x64 environment, unless it is already set up.
where cl >nul 2>&1
if not errorlevel 1 goto :haveenv
set "VSINSTALL="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo lab-build: vswhere.exe not found
    exit /b 2
)
"%VSWHERE%" -latest -products * -property installationPath > "%TEMP%\lab_build_vs_%WAITER%.txt"
set /p VSINSTALL=<"%TEMP%\lab_build_vs_%WAITER%.txt"
del "%TEMP%\lab_build_vs_%WAITER%.txt" >nul 2>&1
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
where cl >nul 2>&1
if errorlevel 1 (
    echo lab-build: vcvars64 did not set up the environment
    exit /b 2
)
:haveenv

pushd "%WORKTREE%"

rem Wait while a timing run holds the lab.
python "%CSTEST%" hold wait --owner "%WAITER%" --why build
if errorlevel 1 (
    echo lab-build: hold wait failed
    popd
    exit /b 2
)

if defined CONFIGURE (
    echo lab-build: configuring %BUILDDIR%
    rem --fresh: a build dir made with another compiler keeps it otherwise.
    start "" /belownormal /wait /b python "%SCRIPTDIR%build-root.py" "%WORKTREE%" cmake --fresh --preset=Dev-Fast -B "%BUILDDIR%" -DSC_DEVFAST_OPTS=OFF "-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob3 /DNDEBUG" -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF
    if errorlevel 1 (
        echo lab-build: configure failed
        popd
        exit /b 1
    )
)

echo lab-build: building %WORKTREE%\%BUILDDIR% with %JOBS% jobs at below-normal priority
rem An older build dir was configured at its real path and only builds there.
set "ROOT="
findstr /b /i /c:"CMAKE_HOME_DIRECTORY:INTERNAL=W:" "%BUILDDIR%\CMakeCache.txt" >nul 2>&1 && set ROOT=python "%SCRIPTDIR%build-root.py" "%WORKTREE%"
start "" /belownormal /wait /b %ROOT% cmake --build "%BUILDDIR%" -j %JOBS% -- -k 0
set "CODE=%ERRORLEVEL%"
popd
exit /b %CODE%
