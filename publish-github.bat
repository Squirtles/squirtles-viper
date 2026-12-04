@echo off
setlocal EnableExtensions EnableDelayedExpansion
cd /d "%~dp0"
title Squirtles - publish to GitHub

rem Commits this folder and pushes it to GitHub.
rem First run: creates the repo (needs the GitHub CLI "gh", logged in). Later runs: commit + push.
rem
rem Usage:
rem   publish-github.bat                     commit all changes, push
rem   publish-github.bat "my message"        use that commit message
rem   publish-github.bat --public            when creating the repo, make it public (default: private)
rem
rem Edit these if you like:
set "REPO_NAME="
if not defined REPO_NAME for %%I in ("%cd%") do set "REPO_NAME=%%~nxI"
set "VISIBILITY=--private"
set "MSG="

:parse
if "%~1"=="" goto ready
if /i "%~1"=="--public" ( set "VISIBILITY=--public" & shift & goto parse )
if /i "%~1"=="--private" ( set "VISIBILITY=--private" & shift & goto parse )
set "MSG=%~1"
shift
goto parse
:ready
if not defined MSG set "MSG=Update %DATE% %TIME%"

rem ---- git present? ----
where git >nul 2>nul
if errorlevel 1 (
  echo ERROR: git is not installed. Get it from https://git-scm.com/download/win and run this again.
  goto failed
)

rem ---- make sure build junk is ignored before the first add ----
if not exist ".gitignore" (
  > ".gitignore" echo /build/
  >> ".gitignore" echo /dist/
  >> ".gitignore" echo *.tar.gz
  >> ".gitignore" echo viper-mod/target/
  >> ".gitignore" echo game-folder.txt
)

rem ---- init once ----
if not exist ".git" (
  echo Initializing a git repository...
  git init -b main || goto failed
)

echo Staging changes...
git add -A || goto failed

rem ---- anything to commit? ----
git diff --cached --quiet
if not errorlevel 1 (
  echo No changes to commit.
) else (
  git commit -m "%MSG%" -m "" -m "Co-Authored-By: Claude Opus 4.8 ^<noreply@anthropic.com^>" || goto failed
)

rem ---- do we have a remote yet? ----
git remote get-url origin >nul 2>nul
if errorlevel 1 (
  echo No 'origin' remote set. Trying to create the GitHub repo "%REPO_NAME%"...
  where gh >nul 2>nul
  if errorlevel 1 (
    echo.
    echo The GitHub CLI 'gh' is not installed, so the repo cannot be created automatically.
    echo Option A: install it from https://cli.github.com , run "gh auth login", then run this again.
    echo Option B: create an empty repo on github.com yourself, then run:
    echo     git remote add origin https://github.com/^<you^>/%REPO_NAME%.git
    echo     git push -u origin main
    goto failed
  )
  gh auth status >nul 2>nul
  if errorlevel 1 (
    echo You are not logged in to the GitHub CLI. Run "gh auth login" first, then run this again.
    goto failed
  )
  rem Creates the repo under your account, sets origin, and pushes.
  gh repo create "%REPO_NAME%" %VISIBILITY% --source=. --remote=origin --push || goto failed
  echo.
  echo Created and pushed: %REPO_NAME%
  goto done
)

echo Pushing to origin...
git push -u origin HEAD || goto failed

:done
echo.
for /f "delims=" %%U in ('git remote get-url origin 2^>nul') do echo Remote: %%U
echo Done.
pause
exit /b 0

:failed
echo.
echo Push failed. Read the message above. Common fixes:
echo   - run "gh auth login" (GitHub CLI) or set a remote by hand
echo   - if the push was rejected, run "git pull --rebase origin main" then run this again
pause
exit /b 1
