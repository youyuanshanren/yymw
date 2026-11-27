@echo off
rem ============================================================================
rem build_win.bat - yymw Windows build (MSVC + Ninja)
rem
rem Usage:
rem   build_win.bat             build shm layer only (default, no zenoh needed)
rem   build_win.bat shm         same as above
rem   build_win.bat full        full build (requires zenoh-c/win-x64 prebuilt)
rem   build_win.bat test        shm layer + unit tests, then run ctest
rem   build_win.bat clean       clean build-win, then build shm layer
rem
rem Optional env:
rem   VS_DIR       Visual Studio install dir (auto-detected if empty)
rem   QT_DIR       Qt root, default C:\App\Qt (provides cmake / ninja)
rem   BUILD_DIR    build dir, default <repo>\build-win
rem   CONFIG       Release | Debug | RelWithDebInfo, default Release
rem ============================================================================
setlocal enableextensions enabledelayedexpansion

set "_SCRIPT_DIR=%~dp0"
pushd "%_SCRIPT_DIR%.." >nul || (echo [build_win] ERROR: cannot enter repo dir & exit /b 1)
set "_PROJ_DIR=%CD%"
popd >nul

if not defined QT_DIR set "QT_DIR=C:\App\Qt"
set "_CMAKE=%QT_DIR%\Tools\CMake_64\bin\cmake.exe"
set "_NINJA=%QT_DIR%\Tools\Ninja\ninja.exe"
if not defined BUILD_DIR set "BUILD_DIR=%_PROJ_DIR%\build-win"
if not defined CONFIG set "CONFIG=Release"

set "_MODE=%~1"
if "%_MODE%"=="" set "_MODE=shm"
if /i "%_MODE%"=="-h"     goto :usage
if /i "%_MODE%"=="--help" goto :usage
if /i "%_MODE%"=="help"   goto :usage
if /i "%_MODE%"=="clean"  set "_MODE=clean"

rem ---- 1. locate Visual Studio (MSVC x64) ----
if not defined VS_DIR (
    for %%d in (
        "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Professional"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Community"
        "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools"
        "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Enterprise"
        "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Professional"
        "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Community"
    ) do (
        if not defined VS_DIR if exist "%%~d\VC\Auxiliary\Build\vcvars64.bat" set "VS_DIR=%%~d"
    )
)
if not defined VS_DIR (
    echo [build_win] ERROR: Visual Studio with MSVC not found. Set VS_DIR=^<path^>.
    exit /b 1
)

set "_VCVARS=%VS_DIR%\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%_VCVARS%" (
    echo [build_win] ERROR: vcvars64.bat not found: %_VCVARS%
    exit /b 1
)

rem Duplicate proxy vars (HTTP_PROXY + http_proxy) break MSBuild/DevShell with
rem "item already added"; clear them before loading the MSVC environment.
set "HTTP_PROXY="
set "HTTPS_PROXY="
set "ALL_PROXY="
set "NO_PROXY="

echo [build_win] VS_DIR   = %VS_DIR%
call "%_VCVARS%" >nul || (echo [build_win] ERROR: vcvars64 failed & exit /b 1)

where cl.exe >nul 2>&1 || (echo [build_win] ERROR: cl.exe not in PATH & exit /b 1)
if not exist "%_CMAKE%" (echo [build_win] ERROR: cmake not found: %_CMAKE% & exit /b 1)
if not exist "%_NINJA%" (echo [build_win] ERROR: ninja not found: %_NINJA% & exit /b 1)

rem ---- 2. clean ----
if /i "%_MODE%"=="clean" (
    echo [build_win] removing %BUILD_DIR% ...
    if exist "%BUILD_DIR%" rmdir /s /q "%BUILD_DIR%"
    set "_MODE=shm"
)

rem ---- 3. configure ----
set "_SHM_ONLY=ON"
set "_BUILD_TESTS=OFF"
if /i "%_MODE%"=="full" set "_SHM_ONLY=OFF"
if /i "%_MODE%"=="test" set "_BUILD_TESTS=ON"

echo [build_win] configure (%_MODE%, %CONFIG%) ...
"%_CMAKE%" -S "%_PROJ_DIR%" -B "%BUILD_DIR%" -G Ninja ^
    -DCMAKE_MAKE_PROGRAM="%_NINJA%" ^
    -DCMAKE_BUILD_TYPE=%CONFIG% ^
    -DYYMW_SHM_ONLY=%_SHM_ONLY% ^
    -DYYMW_BUILD_TESTS=%_BUILD_TESTS%
if errorlevel 1 (echo [build_win] ERROR: configure failed & exit /b 1)

rem ---- 4. build ----
echo [build_win] build ...
"%_CMAKE%" --build "%BUILD_DIR%" --parallel
if errorlevel 1 (echo [build_win] ERROR: build failed & exit /b 1)

rem ---- 5. optional test ----
if /i "%_MODE%"=="test" (
    echo [build_win] ctest ...
    pushd "%BUILD_DIR%"
    ctest --output-on-failure -C %CONFIG%
    set "_CTEST_RC=!ERRORLEVEL!"
    popd
    if not "!_CTEST_RC!"=="0" (echo [build_win] ERROR: tests failed & exit /b 1)
)

echo [build_win] done. artifacts:
if exist "%BUILD_DIR%\output\lib" dir /b "%BUILD_DIR%\output\lib"
exit /b 0

:usage
echo Usage: build_win.bat [shm^|full^|test^|clean]
echo   shm    build shm layer only (default)
echo   full   full build, needs zenoh-c/win-x64 prebuilt
echo   test   build shm layer + unit tests, run ctest
echo   clean  remove build-win then build shm layer
exit /b 0
