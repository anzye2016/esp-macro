@echo off
setlocal

rem ============================================================
rem  ESP-MACRO mouse-click repeater (LAN edition)
rem
rem  Opens the click page served by the local relay, which then asks
rem  the relay to click the chosen mouse button every INTERVAL ms.
rem
rem  BEFORE USE: set SERVER below to the LAN address of the PC running
rem  relay.py (same address as RELAY_URI in main/main.c).
rem
rem  Double-click this file, or run with overrides:
rem      rclick.bat [device] [interval_ms] [limit_sec] [hold_ms] [btn]
rem
rem  device: ESP32 device name (leave empty to pick in the page)
rem  btn   : left | right (or 1 | 2). Default: right
rem
rem  Examples:
rem      rclick.bat                                   right, 300ms, no limit
rem      rclick.bat esp32_xxxxxx 300 0 0 left         LEFT button every 0.3s
rem ============================================================

set "SERVER=http://192.168.1.100:8766"

set "DEVICE="
set "INTERVAL=300"
set "LIMIT=0"
set "HOLD=0"
set "BTN=right"

if not "%~1"=="" set "DEVICE=%~1"
if not "%~2"=="" set "INTERVAL=%~2"
if not "%~3"=="" set "LIMIT=%~3"
if not "%~4"=="" set "HOLD=%~4"
if not "%~5"=="" set "BTN=%~5"

set "URL=%SERVER%/rclick.html#device=%DEVICE%&ms=%INTERVAL%&sec=%LIMIT%&hold=%HOLD%&btn=%BTN%&auto=1"

echo.
echo   ESP-MACRO mouse-click repeater (LAN)
echo   server : %SERVER%
echo   device : %DEVICE%   (empty = choose in the page)
echo   button : %BTN%
echo   every  : %INTERVAL% ms
echo   stop at: %LIMIT% s   (0 = no limit)
echo   hold   : %HOLD% ms    (0 = firmware default 50ms)
rem Quoted: the '&' separators in the URL must not split the echo into commands.
echo   page   : "%URL%"
echo.
echo   Opening the page. The relay login page asks for RELAY_TOKEN once.
echo.

start "" "%URL%"

rem Give the browser a moment; closing this window does NOT stop the page.
rem (ping instead of timeout: timeout refuses to run when stdin is redirected)
ping -n 5 127.0.0.1 >nul

endlocal
