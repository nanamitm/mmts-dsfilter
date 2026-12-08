@echo off
setlocal
cd /d "%~dp0"
set "regsvr=%SystemRoot%\System32\regsvr32.exe"
if exist "%SystemRoot%\Sysnative\regsvr32.exe" set "regsvr=%SystemRoot%\Sysnative\regsvr32.exe"
"%regsvr%" /s "%~dp0mmts-dsfilter.ax"
set "result=%errorlevel%"
if not "%result%"=="0" goto error
echo.
echo Installation succeeded.
echo Keep mmts-dsfilter.ax and mmts-dsfilter.ini in this folder while registered.
goto done
:error
echo.
echo Installation failed. regsvr32 exit code: %result%
echo Run this script as administrator.
echo Install the Microsoft Visual C++ v14 Redistributable ^(x64^).
echo See Runtime-Requirements.txt for the official download and requirements.
echo For the detailed Windows error, run this command in an elevated prompt:
echo "%SystemRoot%\System32\regsvr32.exe" "%~dp0mmts-dsfilter.ax"
:done
pause >NUL
exit /b %result%
