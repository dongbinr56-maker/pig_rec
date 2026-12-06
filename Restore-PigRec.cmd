@echo off
REM Operator entry point for restoration into a separate output folder.
REM tools/session.ps1 prepares the environment and opens folder dialogs when paths are omitted.
chcp 65001 >nul
powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -File "%~dp0tools\session.ps1" -Action Restore %*
set "PigRecResult=%ERRORLEVEL%"
pause
exit /b %PigRecResult%
