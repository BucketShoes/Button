@echo off
rem dumpall.bat [usb serials...]: runs dumpall.py into %USERPROFILE%\button\bench\dumps (the repo's dumps\ if that
rem folder doesn't exist). No arguments: every Espressif USB port, so no MACs are needed. A DevKit on a CP210x port
rem needs its USB serial given. Close anything holding a button's port first (a monitor, a sup.py watcher).
setlocal
set "OUTDIR=%USERPROFILE%\button\bench"
if not exist "%OUTDIR%\" set "OUTDIR=%~dp0..\.."
pushd "%OUTDIR%"
py "%~dp0dumpall.py" %*
set RC=%ERRORLEVEL%
popd
rem Keeps a double-clicked window open to read the result.
pause
exit /b %RC%
