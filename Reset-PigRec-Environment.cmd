@echo off
REM Source-project reset wrapper: allowlisted build/cache items are moved to backup, not permanently erased.
REM This does not uninstall shared system tools or erase recordings/settings.
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\reset-environment.ps1" %*
if errorlevel 1 (
    echo.
    echo Project reset failed. See the message above. No shared system packages were removed.
    pause
    exit /b 1
)
