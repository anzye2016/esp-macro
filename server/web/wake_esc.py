#!/usr/bin/env python3
"""
esp-macro 唤醒脚本 — 通过 relay 向 ESP32 发送两次 ESC 按键
用途: WSL crontab 任务执行前 5 分钟唤醒睡眠的电脑

用法: python3 wake_esc.py [device]
"""
import asyncio
import json
import os
import sys
from pathlib import Path

import websockets

HERE = Path(__file__).parent
DEVICE = sys.argv[1] if len(sys.argv) > 1 else "esp32_xxxxxx"
RELAY_URL = os.environ.get("RELAY_URL", "ws://127.0.0.1:8766/")

RELAY_TOKEN = ""
env_file = HERE / ".env"
if env_file.exists():
    for line in env_file.read_text().splitlines():
        k, _, v = line.partition("=")
        os.environ.setdefault(k.strip(), v.strip())
RELAY_TOKEN = os.environ.get("RELAY_TOKEN", "").strip()


async def main():
    if not RELAY_TOKEN:
        print("[wake_esc] 错误: 未找到 RELAY_TOKEN")
        sys.exit(1)
    try:
        async with websockets.connect(RELAY_URL, open_timeout=10) as ws:
            await ws.send(json.dumps({"type": "register", "user": "wake_esc", "token": RELAY_TOKEN}))
            registered = False
            while True:
                raw = await asyncio.wait_for(ws.recv(), timeout=5)
                try:
                    data = json.loads(raw)
                except json.JSONDecodeError:
                    continue
                if data.get("type") == "register_ack":
                    registered = True
                    break
                if data.get("type") == "device_list":
                    continue
            if not registered:
                print("[wake_esc] 注册失败")
                sys.exit(1)
            for _ in range(2):
                await ws.send(json.dumps({"type": "hid_key", "key": "esc", "device": DEVICE}))
            await asyncio.sleep(0.5)
            print(f"[wake_esc] 已向 {DEVICE} 发送 2 次 ESC")
    except Exception as e:
        print(f"[wake_esc] 失败: {e}")
        sys.exit(1)


asyncio.run(main())
