@echo off
cd /d "%~dp0"
echo Removing build and dist folders...
if exist build rmdir /s /q build
if exist dist rmdir /s /q dist
echo Clean.
pause
