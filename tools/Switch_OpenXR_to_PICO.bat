@echo off
title DepthXR - Switch System OpenXR to PICO Native Runtime (Disable SteamVR Hijack)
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
set "OXR_KEY=HKLM\SOFTWARE\Khronos\OpenXR\1"
set "PICO_OXR=C:\Program Files\PICO Streaming Service\openxr_runtime_pc\PicoStreamingXRRuntime\picostreaming-openxr.json"
if not exist "%PICO_OXR%" set "PICO_OXR=C:\Program Files\PICO Connect\openxr_runtime_pc\PicoStreamingXRRuntime\picostreaming-openxr.json"
if not exist "%PICO_OXR%" (
    echo [DepthXR] The PICO OpenXR runtime file picostreaming-openxr.json was not found in either folder.
    echo     C:\Program Files\PICO Streaming Service\openxr_runtime_pc\PicoStreamingXRRuntime
    echo     C:\Program Files\PICO Connect\openxr_runtime_pc\PicoStreamingXRRuntime
    echo [DepthXR] The active OpenXR runtime is unchanged.
    pause
    exit /b 1
)
echo [DepthXR] Active OpenXR runtime before the change
reg query "%OXR_KEY%" /v ActiveRuntime 2>nul | findstr /i /c:"ActiveRuntime" || echo     not set
echo [DepthXR] Setting the active OpenXR runtime to the PICO XR Runtime
echo     %PICO_OXR%
reg add "%OXR_KEY%" /v "ActiveRuntime" /t REG_SZ /d "%PICO_OXR%" /f >nul
if errorlevel 1 (
    echo [DepthXR] The registry value could not be written. The active OpenXR runtime is unchanged.
    pause
    exit /b 1
)
echo [DepthXR] Stopping SteamVR background processes so SteamVR stops hijacking the headset...
taskkill /F /IM vrmonitor.exe >nul 2>&1
taskkill /F /IM vrcompositor.exe >nul 2>&1
taskkill /F /IM vrdashboard.exe >nul 2>&1
taskkill /F /IM vrserver.exe >nul 2>&1
echo.
echo [DepthXR] Done! OpenXR now goes directly to PICO XR Runtime (with ALPHA_BLEND passthrough, NO SteamVR!).
echo [DepthXR] In PICO Connect, open Settings, then Lab, and check that OpenXR Runtime is set to PICO XR and not to SteamVR.
pause
