@echo off
setlocal
cd /d "%~dp0"
set "regsvr=%SystemRoot%\System32\regsvr32.exe"
if exist "%SystemRoot%\Sysnative\regsvr32.exe" set "regsvr=%SystemRoot%\Sysnative\regsvr32.exe"
"%regsvr%" /u /s "%~dp0mmts-dsfilter.ax"
set "result=%errorlevel%"
if not "%result%"=="0" goto error
echo.
echo Uninstallation succeeded.
echo The filter is now unregistered. Close any open media player before deleting these files.
goto done
:error
echo.
echo Uninstallation failed. regsvr32 exit code: %result%
echo Run this script as administrator.
echo Install the Microsoft Visual C++ v14 Redistributable ^(x64^).
echo See Runtime-Requirements.txt for the official download and requirements.
echo For the detailed Windows error, run this command in an elevated prompt:
echo "%SystemRoot%\System32\regsvr32.exe" /u "%~dp0mmts-dsfilter.ax"
:done
pause >NUL
exit /b %result%
