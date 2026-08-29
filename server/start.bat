@echo off
REM esp-macro 局域网一键启动 (Windows)
cd /d %~dp0
set RELAY_TOKEN=12345678
python relay.py --bind 0.0.0.0 --port 8766 %*
pause
