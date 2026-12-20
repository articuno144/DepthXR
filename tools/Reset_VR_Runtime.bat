@echo off
title DepthXR - Reset Stuck SteamVR / OpenXR Runtime
rem PowerShell reads the script path from the environment, so a quote in the path cannot break the relaunch.
set "DEPTHXR_SELF=%~f0"
fltmc >nul 2>&1
if %errorlevel% neq 0 (
    if "%~1"=="--elevated" (
        echo [DepthXR] This script needs administrator rights and did not get them.
        pause
        exit /b 1
    )
    powershell -NoProfile -Command "Start-Process -FilePath $env:DEPTHXR_SELF -ArgumentList '--elevated' -Verb RunAs"
    exit /b
)
echo [DepthXR] Resetting stuck DepthXRHost and SteamVR processes...
taskkill /F /IM DepthXRHost.exe >nul 2>&1
taskkill /F /IM vrmonitor.exe >nul 2>&1
taskkill /F /IM vrcompositor.exe >nul 2>&1
taskkill /F /IM vrdashboard.exe >nul 2>&1
taskkill /F /IM vrserver.exe >nul 2>&1
echo [DepthXR] Done! You can now launch your game directly.
timeout /t 2 /nobreak >nul
