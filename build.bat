@echo off
setlocal EnableExtensions
cd /d "%~dp0"
title Squirtles VIper - build

echo ============================================
echo   Squirtles VIper - build everything
echo ============================================
echo.

rem ---- 1. find Visual Studio with the C++ x64 tools ----
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_vs
set "VSPATH="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH goto no_vs
echo Visual Studio: %VSPATH%

rem ---- 2. find cmake (PATH first, then the copy bundled with Visual Studio) ----
set "CMAKE=cmake"
where cmake >nul 2>nul
if not errorlevel 1 goto have_cmake
set "CMAKE=%VSPATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if not exist "%CMAKE%" goto no_cmake
:have_cmake
"%CMAKE%" --version | findstr /i "version"
echo.

rem ---- 3. configure (downloads Dear ImGui, MinHook and Lua on the first run, needs internet) ----
echo [1/4] Configuring...
"%CMAKE%" -S . -B build\release -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=OFF
if not errorlevel 1 goto configured
echo Visual Studio 2022 generator failed, trying Visual Studio 2026...
"%CMAKE%" -S . -B build\release -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=OFF
if errorlevel 1 goto failed
:configured

rem ---- 4. build ----
echo.
echo [2/4] Building (Release x64)...
"%CMAKE%" --build build\release --config Release --parallel
if errorlevel 1 goto failed

rem ---- 5. install into dist ----
echo.
echo [3/4] Collecting files...
if exist dist\squirtles-viper rmdir /s /q dist\squirtles-viper
"%CMAKE%" --install build\release --config Release --prefix dist\squirtles-viper
if errorlevel 1 goto failed

rem ---- 5b. VIper bootstrap mod (Rust, optional if cargo is missing) ----
echo.
echo [3b/4] Building the VIper bootstrap mod...
where cargo >nul 2>nul
if errorlevel 1 (
  echo Rust/cargo not found - skipping. Install from https://rustup.rs and run build.bat again.
  goto skip_boot
)
pushd viper-mod
cargo build --release --config "target.x86_64-pc-windows-msvc.rustflags=['-C','link-arg=/NOENTRY','-C','link-arg=/NODEFAULTLIB','-C','link-arg=/DYNAMICBASE','--remap-path-prefix=%USERPROFILE%=~']"
if errorlevel 1 (
  popd
  echo VIper bootstrap build failed. The trainer itself was built; see the error above.
  goto failed
)
popd
if not exist "dist\squirtles-viper\viper-mod" mkdir "dist\squirtles-viper\viper-mod"
copy /y "viper-mod\target\x86_64-pc-windows-msvc\release\squirtles_viper_boot.dll" "dist\squirtles-viper\viper-mod\" >nul
for %%I in ("%USERPROFILE%") do set "PROFNAME=%%~nxI"
findstr /i /c:"%PROFNAME%" "dist\squirtles-viper\viper-mod\squirtles_viper_boot.dll" >nul
if not errorlevel 1 (echo ERROR: boot DLL still contains your user name. Do not publish. & goto failed)
:skip_boot

rem ---- 6. zip ----
echo.
echo [4/4] Packaging...
if exist dist\Squirtles-VIper-x64.zip del /q dist\Squirtles-VIper-x64.zip
powershell -NoProfile -ExecutionPolicy Bypass -Command "Compress-Archive -Path 'dist\squirtles-viper\*' -DestinationPath 'dist\Squirtles-VIper-x64.zip' -Force"
if errorlevel 1 goto failed

echo.
echo ============================================
echo   Done.
echo   Files:  %~dp0dist\squirtles-viper
echo   Zip:    %~dp0dist\Squirtles-VIper-x64.zip
echo ============================================
echo   Next: install-viper.bat
echo.
pause
exit /b 0

:no_vs
echo ERROR: Visual Studio with the "Desktop development with C++" workload was not found.
echo Install Visual Studio 2022 Community (free) from https://visualstudio.microsoft.com/downloads/
echo and tick "Desktop development with C++", then run this file again.
goto failed
:no_cmake
echo ERROR: CMake was not found. Install CMake 3.24 or newer from https://cmake.org/download/
echo or add "C++ CMake tools for Windows" in the Visual Studio installer.
goto failed
:failed
echo.
echo BUILD FAILED. Scroll up for the first error and send it to Claude.
echo.
pause
exit /b 1