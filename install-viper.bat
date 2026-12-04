@echo off
setlocal EnableExtensions
cd /d "%~dp0"
title Squirtles VIper - install

rem Usage: install-viper.bat ["C:\path\to\game folder"]
rem The game folder is the one that holds game_scarlett_master.exe and VIper's mods folder.

set "TRAINER=dist\squirtles-viper\squirtlesviper.dll"
set "BOOT=viper-mod\target\x86_64-pc-windows-msvc\release\squirtles_viper_boot.dll"
set "BIN=%LOCALAPPDATA%\squirtlesviper\bin"
set "DATA=%LOCALAPPDATA%\squirtlesviper\data"

if not exist "%TRAINER%" (
  echo Trainer not built yet. Run build.bat first.
  goto failed
)
if not exist "%BOOT%" (
  echo VIper bootstrap mod not built yet. build.bat builds it when Rust is installed:
  echo   https://rustup.rs  then run build.bat again.
  goto failed
)

set "GAME=%~1"
if not defined GAME if exist "%~dp0game-folder.txt" set /p GAME=<"%~dp0game-folder.txt"
if not defined GAME (
  echo Paste the game folder ^(the one with game_scarlett_master.exe and VIper's mods folder^):
  set /p GAME=Game folder: 
)
set "GAME=%GAME:"=%"
if not exist "%GAME%\" (
  echo Folder not found: "%GAME%"
  goto failed
)
> "%~dp0game-folder.txt" echo %GAME%

rem 1. Full trainer: outside mods\ on purpose - VIper links every DLL in mods\ into the game.
if not exist "%BIN%" mkdir "%BIN%"
copy /y "%TRAINER%" "%BIN%\squirtlesviper.dll" >nul || goto copy_failed
if not exist "%DATA%" mkdir "%DATA%"
if exist "dist\squirtles-viper\data\natives.tsv" copy /y "dist\squirtles-viper\data\natives.tsv" "%DATA%\natives.tsv" >nul
if exist "dist\squirtles-viper\data\native_signatures.tsv" copy /y "dist\squirtles-viper\data\native_signatures.tsv" "%DATA%\native_signatures.tsv" >nul

rem 2. Bootstrap mod: the only file that goes into VIper's mods folder.
if not exist "%GAME%\mods" mkdir "%GAME%\mods"
copy /y "%BOOT%" "%GAME%\mods\squirtles_viper_boot.dll" >nul || goto copy_failed
rem Never deletes or edits anything in the game folder; only adds the one bootstrap file above.
if exist "%GAME%\mods\squirtlesviper.dll" (
  echo WARNING: "%GAME%\mods\squirtlesviper.dll" should not be in mods ^(VIper cannot link it^).
  echo          Move it out yourself; this script leaves the game folder otherwise untouched.
)

echo.
echo Installed:
echo   trainer   %BIN%\squirtlesviper.dll
echo   bootstrap %GAME%\mods\squirtles_viper_boot.dll
echo.
echo Start the game with viper.exe ^(it relinks mods automatically^), enter Story Mode,
echo then press Insert. If the menu does not appear, press F7 once and check viper.log.
pause
exit /b 0

:copy_failed
echo Copy failed. Close the game and VIper, then try again.
:failed
pause
exit /b 1
