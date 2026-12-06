@echo off
REM Operator entry point for archive/resume. tools/session.ps1 first prepares the environment.
REM Arguments are forwarded; no source recordings are deleted by this wrapper.
chcp 65001 >nul
powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -File "%~dp0tools\session.ps1" -Action Archive %*
set "PigRecResult=%ERRORLEVEL%"
pause
exit /b %PigRecResult%
