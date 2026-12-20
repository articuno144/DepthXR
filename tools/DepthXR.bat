@echo off
setlocal
rem This file is tools\DepthXR.bat in a source checkout and DepthXR.bat at the root of the release ZIP.
pushd "%~dp0"
set "MANAGER=depthxr_manager.py"
if not exist "%MANAGER%" set "MANAGER=tools\depthxr_manager.py"

rem "call" returns here even when python is a batch file, as with the pyenv-win shim.
rem "call" also parses its line twice, which breaks a percent sign or a caret in a path,
rem so the manager is started by a relative path from this folder.
set "PY="
call python -c "import sys; sys.exit(sys.version_info < (3, 8))" >nul 2>&1 && set "PY=python"
if not defined PY call py -3 -c "import sys; sys.exit(sys.version_info < (3, 8))" >nul 2>&1 && set "PY=py -3"
if not defined PY (
    echo [DepthXR] Python 3.8 or newer was not found.
    echo Install it from https://www.python.org/downloads/ and run DepthXR.bat again.
    popd
    pause
    exit /b 1
)

call %PY% "%MANAGER%" gui
set "RC=%errorlevel%"
popd
if not "%RC%"=="0" (
    echo.
    echo [DepthXR] The manager stopped with exit code %RC%. The error text is above.
    pause
)
exit /b %RC%
