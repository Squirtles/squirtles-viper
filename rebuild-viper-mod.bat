@echo off
setlocal EnableExtensions
cd /d "%~dp0"
title Squirtles VIper - rebuild bootstrap mod

rem Rebuilds the Rust bootstrap (viper-mod) and copies it into the game's mods folder.
rem Usage: rebuild-viper-mod.bat ["C:\Grand Theft Auto VI\game"]
rem Only writes one file in the game folder: mods\squirtles_viper_boot.dll

where cargo >nul 2>nul
if errorlevel 1 (
  echo cargo not found. Install Rust from https://rustup.rs and try again.
  goto failed
)

echo [1/2] Building viper-mod (release)...
pushd viper-mod
cargo build --release --config "target.x86_64-pc-windows-msvc.rustflags=['-C','link-arg=/NOENTRY','-C','link-arg=/NODEFAULTLIB','-C','link-arg=/DYNAMICBASE','--remap-path-prefix=%USERPROFILE%=~']"
if errorlevel 1 (
  popd
  echo Build failed. Scroll up for the first error.
  goto failed
)
popd
set "BOOT=viper-mod\target\x86_64-pc-windows-msvc\release\squirtles_viper_boot.dll"
if not exist "%BOOT%" (
  echo Build finished but %BOOT% is missing.
  goto failed
)
if not exist "dist\squirtles-viper\viper-mod" mkdir "dist\squirtles-viper\viper-mod"
copy /y "%BOOT%" "dist\squirtles-viper\viper-mod\" >nul

rem Game folder: argument, then game-folder.txt, then ask.
set "GAME=%~1"
if not defined GAME if exist "game-folder.txt" set /p GAME=<"game-folder.txt"
if not defined GAME set "GAME=C:\Grand Theft Auto VI\game"
set "GAME=%GAME:"=%"
if not exist "%GAME%\" (
  echo Game folder not found: "%GAME%"
  set /p GAME=Paste the game folder: 
  set "GAME=%GAME:"=%"
)
if not exist "%GAME%\" (
  echo Folder not found. Nothing copied.
  goto failed
)
> "game-folder.txt" echo %GAME%

echo [2/2] Copying into "%GAME%\mods"...
if not exist "%GAME%\mods" mkdir "%GAME%\mods"
copy /y "%BOOT%" "%GAME%\mods\squirtles_viper_boot.dll" >nul
if errorlevel 1 (
  echo Copy failed. Close the game and VIper, then run this again.
  goto failed
)

echo.
echo Done: %GAME%\mods\squirtles_viper_boot.dll
echo Start the game with viper.exe ^(it relinks mods by itself^).
pause
exit /b 0

:failed
pause
exit /b 1