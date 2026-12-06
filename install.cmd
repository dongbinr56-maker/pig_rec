@echo off
REM Canonical launcher: prepare missing dependencies, build, self-test, then launch unless flags suppress it.
REM Select native 64-bit Windows PowerShell even when this CMD was started by a 32-bit caller.
REM Keep this file ASCII and preserve its existing CRLF bytes; PowerShell owns the Korean messages.
setlocal EnableExtensions DisableDelayedExpansion
chcp 65001 >nul
set "PigRecPowerShell=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PigRecPowerShell=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
echo Pig Rec - checking and installing required components...
"%PigRecPowerShell%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup.ps1" %*
set "PigRecInstallResult=%ERRORLEVEL%"
if "%PigRecInstallResult%"=="0" exit /b 0
echo.
echo Installation did not complete. Read the error above and the LocalAppData\PigRec setup log.
if not defined PIGREC_NONINTERACTIVE pause
exit /b %PigRecInstallResult%
