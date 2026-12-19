@echo off
title DepthXR - Switch System OpenXR to PICO Native Runtime (Disable SteamVR Hijack)
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
set "PICO_OXR=C:\Program Files\PICO Streaming Service\openxr_runtime_pc\PicoStreamingXRRuntime\picostreaming-openxr.json"
if not exist "%PICO_OXR%" (
    echo [DepthXR] ERROR: PICO native OpenXR runtime not found at:
    echo   %PICO_OXR%
    pause
    exit /b 1
)
echo [DepthXR] Setting Windows Active OpenXR Runtime to PICO XR Runtime...
reg add "HKLM\SOFTWARE\Khronos\OpenXR\1" /v "ActiveRuntime" /t REG_SZ /d "%PICO_OXR%" /f
echo [DepthXR] Stopping SteamVR background processes so SteamVR stops hijacking the headset...
taskkill /F /IM vrmonitor.exe >nul 2>&1
taskkill /F /IM vrcompositor.exe >nul 2>&1
taskkill /F /IM vrdashboard.exe >nul 2>&1
taskkill /F /IM vrserver.exe >nul 2>&1
echo.
echo [DepthXR] Done! OpenXR now goes directly to PICO XR Runtime (with ALPHA_BLEND passthrough, NO SteamVR!).
echo [DepthXR] Tip: In PICO Connect -> Settings -> Lab, also make sure OpenXR Runtime is set to PICO XR (not SteamVR).
timeout /t 3 /nobreak >nul
