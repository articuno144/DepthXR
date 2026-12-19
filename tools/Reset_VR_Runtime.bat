@echo off
title DepthXR - Reset Stuck SteamVR / OpenXR Runtime
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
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
