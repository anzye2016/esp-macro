"""本地起一个 relay 子进程，验证协议基础行为：注册/鉴权/转发顺序/ping-pong。

用法（在 esp-macro 目录）：
    python -m unittest discover -s tests -v
"""
import asyncio
import json
import os
import socket
import subprocess
import sys
import time
import unittest
from pathlib import Path

from websockets.asyncio.client import connect

ROOT = Path(__file__).resolve().parent.parent
RELAY = ROOT / "server" / "relay.py"
TOKEN = "testtoken-1234"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class RelayLocal(unittest.IsolatedAsyncioTestCase):
    @classmethod
    def setUpClass(cls):
        cls.port = free_port()
        env = dict(os.environ, RELAY_TOKEN=TOKEN)
        cls.proc = subprocess.Popen(
            [sys.executable, str(RELAY), "--port", str(cls.port), "--bind", "127.0.0.1"],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        deadline = time.time() + 15
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", cls.port), timeout=0.5):
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise RuntimeError("relay did not start")

    @classmethod
    def tearDownClass(cls):
        cls.proc.terminate()
        try:
            cls.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            cls.proc.kill()

    async def _connect(self, reg):
        ws = await connect(f"ws://127.0.0.1:{self.port}/", open_timeout=5)
        await ws.send(json.dumps(reg))
        return ws

    @staticmethod
    async def _recv_until(ws, pred, timeout=3.0):
        end = time.time() + timeout
        while time.time() < end:
            raw = await asyncio.wait_for(ws.recv(), timeout=max(0.05, end - time.time()))
            try:
                d = json.loads(raw)
            except Exception:
                continue
            if pred(d):
                return d
        raise AssertionError("message not received in time")

    async def test_ping_pong(self):
        ws = await self._connect({"type": "register", "user": "t1", "token": TOKEN})
        try:
            await self._recv_until(ws, lambda d: d.get("type") == "register_ack")
            await ws.send(json.dumps({"type": "ping"}))
            d = await self._recv_until(ws, lambda d: d.get("type") == "pong")
            self.assertEqual(d["type"], "pong")
        finally:
            await ws.close()

    async def test_bad_token_closed_1008(self):
        ws = await self._connect({"type": "register", "user": "bad", "token": "wrong"})
        try:
            with self.assertRaises(Exception) as cm:
                await asyncio.wait_for(ws.recv(), timeout=3)
            self.assertIn("1008", str(cm.exception))
        finally:
            await ws.close()

    async def test_forward_order_and_payload(self):
        dev = await self._connect({"type": "register", "device": "esp32_test1", "token": TOKEN})
        await self._recv_until(dev, lambda d: d.get("type") == "register_ack")
        br = await self._connect({"type": "register", "user": "t3", "token": TOKEN})
        try:
            await self._recv_until(br, lambda d: d.get("type") == "device_list")
            await br.send(json.dumps({"type": "hid_key", "device": "esp32_test1", "key": "a"}))
            await br.send(json.dumps({"type": "text", "device": "esp32_test1", "text": "你好"}, ensure_ascii=False))
            m1 = json.loads(await asyncio.wait_for(dev.recv(), timeout=3))
            m2 = json.loads(await asyncio.wait_for(dev.recv(), timeout=3))
            self.assertEqual((m1.get("type"), m1.get("key")), ("hid_key", "a"))
            self.assertEqual((m2.get("type"), m2.get("text")), ("text", "你好"))
        finally:
            await br.close()
            await dev.close()

    async def test_broadcast_to_all_devices(self):
        d1 = await self._connect({"type": "register", "device": "esp32_test2", "token": TOKEN})
        await self._recv_until(d1, lambda d: d.get("type") == "register_ack")
        d2 = await self._connect({"type": "register", "device": "esp32_test3", "token": TOKEN})
        await self._recv_until(d2, lambda d: d.get("type") == "register_ack")
        br = await self._connect({"type": "register", "user": "t4", "token": TOKEN})
        try:
            await self._recv_until(br, lambda d: d.get("type") == "device_list")
            await br.send(json.dumps({"type": "hid_key", "device": "", "key": "b"}))
            for d in (d1, d2):
                m = json.loads(await asyncio.wait_for(d.recv(), timeout=3))
                self.assertEqual(m.get("key"), "b")
        finally:
            await br.close()
            await d1.close()
            await d2.close()


if __name__ == "__main__":
    unittest.main()
