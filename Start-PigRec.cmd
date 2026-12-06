@echo off
REM Compatibility alias only. Forward flags and exit status to install.cmd; keep setup policy in one place.
setlocal EnableExtensions DisableDelayedExpansion
call "%~dp0install.cmd" %*
exit /b %ERRORLEVEL%
