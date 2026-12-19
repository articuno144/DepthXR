@echo off
title DepthXR Host (Standby - PICO Space Pro)
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
echo [DepthXR] Note: Installed games now auto-launch DepthXRHost automatically!
echo [DepthXR] Starting manual Standby Host (headset stays free until a game starts)...
taskkill /F /IM DepthXRHost.exe >nul 2>&1
taskkill /F /FI "IMAGENAME eq DepthXRHost.old*" >nul 2>&1
del /F /Q "%~dp0..\build\bin\DepthXRHost.old_*.exe" >nul 2>&1
cd /d "%~dp0.."
"%~dp0..\build\bin\DepthXRHost.exe" --backend pico_space_pro --floating-window
if %errorlevel% neq 0 pause
