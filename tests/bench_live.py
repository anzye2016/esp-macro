"""esp-macro 线上基线基准（只读测量，需要设备在线）

用法:
    python tests/bench_live.py            # WS 往返（ping/pong）统计
    python tests/bench_live.py --text     # 额外测 text_ack（会向焦点窗口输入文字！）

指标：
  1. WS 往返（单次 ping→pong RTT）：反映端到端链路的下限
  2. text_ack 时延：从发送一条 text 到收到 ESP 的 text_ack（含 ESP 发完报告的时间）
"""
import asyncio
import json
import pathlib
import statistics
import sys
import time

from websockets.asyncio.client import connect

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOKEN = ""
for line in (ROOT / "server" / ".env").read_text(encoding="utf-8").splitlines():
    if line.startswith("RELAY_TOKEN="):
        TOKEN = line.split("=", 1)[1].strip()

URL = "wss://huinongbz.com/macro/"   # 华东 relay（2026-12-23 起设备连这里）
DEV = "esp32_d9f248"


async def recv_json(ws, timeout):
    raw = await asyncio.wait_for(ws.recv(), timeout)
    return json.loads(raw)


async def main():
    n = 20
    with_text = "--text" in sys.argv
    async with connect(URL, open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "register", "user": "bench", "token": TOKEN}))
        # 清掉 register_ack / device_list 等
        try:
            while True:
                d = await recv_json(ws, 0.3)
        except asyncio.TimeoutError:
            pass
        rtts = []
        for _ in range(n):
            t0 = time.perf_counter()
            await ws.send(json.dumps({"type": "ping"}))
            while True:
                d = await recv_json(ws, 5)
                if d.get("type") == "pong":
                    break
            rtts.append((time.perf_counter() - t0) * 1000)
        rtts.sort()
        print(f"WS ping/pong x{n}: min={rtts[0]:.0f}ms avg={statistics.mean(rtts):.0f}ms "
              f"p95={rtts[int(n*0.95)-1]:.0f}ms max={rtts[-1]:.0f}ms")
        if with_text:
            lat = []
            for i in range(5):
                t0 = time.perf_counter()
                await ws.send(json.dumps({"type": "text", "device": DEV, "text": "基准abcd"}, ensure_ascii=False))
                while True:
                    d = await recv_json(ws, 5)
                    if d.get("type") == "text_ack":
                        break
                lat.append((time.perf_counter() - t0) * 1000)
                await asyncio.sleep(0.2)
            print(f"text_ack x5: min={min(lat):.0f}ms avg={statistics.mean(lat):.0f}ms max={max(lat):.0f}ms")


asyncio.run(main())
