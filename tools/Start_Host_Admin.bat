@echo off
title DepthXR Host (Standby - PICO Space Pro)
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
echo [DepthXR] Note: Installed games auto-launch DepthXRHost automatically.
echo [DepthXR] Starting manual Standby Host (headset stays free until a game starts)...
taskkill /F /IM DepthXRHost.exe >nul 2>&1
cd /d "%~dp0.."
set "HOST_EXE=%~dp0..\bin\DepthXRHost.exe"
if not exist "%HOST_EXE%" set "HOST_EXE=%~dp0..\build\bin\DepthXRHost.exe"
if not exist "%HOST_EXE%" (
    echo [DepthXR] ERROR: DepthXRHost.exe not found in bin\ or build\bin\.
    pause
    exit /b 1
)
"%HOST_EXE%" --backend pico_space_pro --floating-window
if %errorlevel% neq 0 pause
