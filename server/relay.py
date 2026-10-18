#!/usr/bin/env python3
"""
esp-macro relay — ESP32 HID 键鼠 + 电脑远程控制服务器
=====================================================
ESP32(USB HID) ↔ 网页(远程键鼠/电源/OTA/WiFi)

用法:
  pip install websockets
  relay.py [--port 8765] [--bind 0.0.0.0]

配置:
  server/.env  ->  RELAY_TOKEN=<token>  访问令牌(网页+ESP32 共用)
  不设置 RELAY_TOKEN 时无认证(仅本地/内网使用)

认证(参考 intercom):
  网页页面   -> 应用层登录: GET /login (X-Auth-Token 头) 校验 RELAY_TOKEN 后下发 HttpOnly 会话 Cookie，
               未登录访问其它页面一律 302 到 login.html（nginx auth_basic 为外层防线）
  WebSocket  -> 应用层 token: register 时校验 RELAY_TOKEN

协议:
  ESP32:  {"type":"register","device":"esp32_xxx","token":"..."} → {"type":"register_ack"}
  网页:   {"type":"register","user":"xxx","token":"..."} → {"type":"register_ack"}
  转发:   {"type":"hid_key"|"hid_mouse"|"pwr"|"rst"|"shutdown"|"ota"|"wifi_config", "device":"esp32_xxx", ...}
"""

import argparse
import asyncio
import hmac
import json
import os
import re
from pathlib import Path

import websockets
from websockets.asyncio.server import serve
from websockets.http11 import Response
from websockets.datastructures import Headers

HERE = Path(__file__).parent
WEB_DIR = HERE / "web"


def _load_env():
    """读取 server/.env（KEY=VALUE，支持 # 注释），不覆盖已有环境变量。"""
    env_file = HERE / ".env"
    if not env_file.is_file():
        return
    for line in env_file.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, _, v = line.partition("=")
        os.environ.setdefault(k.strip(), v.strip())


_load_env()
RELAY_TOKEN = os.environ.get("RELAY_TOKEN", "").strip()

COOKIE_NAME = "macro_token"
SESSION_MAX_AGE = 24 * 60 * 60   # 网页会话有效期 24h


def _cookie(request, name):
    """从请求头解析指定 Cookie 值，不存在时返回空串。"""
    for part in request.headers.get("Cookie", "").split(";"):
        k, _, v = part.strip().partition("=")
        if k == name:
            return v
    return ""


def _http_login(request, peer_ip=""):
    """应用层登录：校验 token 后下发会话 Cookie。失败写日志供 fail2ban 统计。"""
    token = request.headers.get("X-Auth-Token", "")
    if RELAY_TOKEN and not hmac.compare_digest(token, RELAY_TOKEN):
        ip = request.headers.get("x-real-ip", "") or peer_ip or "?"
        print(f"[拒绝] invalid token from {ip}")
        return Response(401, "Unauthorized",
                        Headers({"Content-Type": "text/plain; charset=utf-8"}),
                        b"invalid token")
    return Response(200, "OK", Headers({
        "Content-Type": "text/plain; charset=utf-8",
        "Set-Cookie": f"{COOKIE_NAME}={RELAY_TOKEN}; Path=/; Max-Age={SESSION_MAX_AGE}; HttpOnly; SameSite=Strict",
    }), b"ok")


class RelayHub:
    def __init__(self):
        self.esp32s: dict[str, "ClientConn"] = {}   # device -> conn
        self.browsers: dict[str, "ClientConn"] = {} # user -> conn

    def remove(self, c: "ClientConn"):
        for d in (self.esp32s, self.browsers):
            for k, v in list(d.items()):
                if v is c:
                    del d[k]


class ClientConn:
    def __init__(self, ws, hub: RelayHub):
        self.ws = ws
        self.hub = hub
        self.is_esp32 = False
        self.user = ""
        self.devices = set()      # 这个浏览器下发过命令的设备(断开时用来清理 hold)

    async def send_json(self, data: dict):
        try:
            await self.ws.send(json.dumps(data, ensure_ascii=False))
        except websockets.exceptions.ConnectionClosed:
            pass

    async def kick_close(self):
        """踢掉目标 ESP32：关闭其 WS 连接，触发固件自动重连(假连变真连)"""
        try:
            await asyncio.wait_for(self.ws.close(4001, "kicked by user"), timeout=3)
        except (websockets.exceptions.ConnectionClosed, asyncio.TimeoutError):
            pass
        except Exception as e:
            print(f"[kick] close error: {e}")

    async def _release_holds(self):
        """浏览器断开时,把它用过的设备上的鼠标 hold 锁存放掉。

        为什么需要:固件的 hold:1 是**持久状态**(held=btn 一直保持),只有 hold:2 才释放。
        浏览器被系统杀进程、或网络断了不再连回来时,客户端那侧的 pagehide /
        visibilitychange 兜不住 -> 鼠标会一直按住。客户端**下次连上**时会补一条
        hold:2(esp-macro 网页和 DeskBeam 都这么做),但"不再连回来"那种只能靠这里。
        幂等:固件收到 hold:2 只会 held=0 并补发一次释放报告,没有副作用。
        """
        if self.is_esp32 or not self.devices:
            return
        for dev in list(self.devices):
            c = self.hub.esp32s.get(dev)
            if not c:
                continue
            try:
                await c.send_json({"type": "hid_mouse", "device": dev,
                                   "btn": 0, "hold": 2})
                print(f"[watchdog] 释放 {dev} 的鼠标按住状态(浏览器已断开)")
            except Exception as e:
                print(f"[watchdog] 释放 {dev} 失败: {e}")

    async def handle(self):
        try:
            async for msg in self.ws:
                if not isinstance(msg, str):
                    continue
                if len(msg) > 8192:   # 防超大消息
                    await self.ws.close(1009, "message too large")
                    return
                try:
                    data = json.loads(msg)
                except json.JSONDecodeError:
                    continue
                if not isinstance(data, dict):
                    continue
                t = data.get("type", "")
                if t == "ping":
                    await self.send_json({"type": "pong"})
                elif t == "kick" and not self.is_esp32:
                    # 网页请求踢掉某设备：断开其 WS 连接，固件会自动重连
                    target = data.get("device", "")
                    c = self.hub.esp32s.get(target)
                    if c and c is not self:
                        print(f"[kick] {target}")
                        del self.hub.esp32s[target]
                        asyncio.create_task(c.kick_close())
                elif self.is_esp32:
                    # ESP32 回传状态 → 广播给所有网页
                    for u, c in list(self.hub.browsers.items()):
                        asyncio.create_task(c.send_json(data))
                elif t == "hid_key" or t == "hid_uac" or t == "hid_mouse" \
                        or t == "pwr" or t == "rst" or t == "shutdown" or t == "ota" \
                        or t == "wifi_config" or t == "token_config":
                    target = data.get("device", "")
                    for dev, c in list(self.hub.esp32s.items()):
                        if not target or dev == target:
                            self.devices.add(dev)     # 记下来,断开时清理 hold
                            asyncio.create_task(c.send_json(data))
        except websockets.exceptions.ConnectionClosed:
            pass
        finally:
            # 先把鼠标"按住"状态放掉,再摘掉连接
            try:
                await self._release_holds()
            except Exception as e:
                print(f"[watchdog] error: {e}")
            self.hub.remove(self)
            print(f"[断开] {self.user or self.ws.remote_address}")


async def client_handler(ws, hub: RelayHub):
    print(f"[连接] incoming from {ws.remote_address}")
    real_ip = ws.request.headers.get("x-real-ip", "") if ws.request else ""
    c = ClientConn(ws, hub)
    try:
        raw = await asyncio.wait_for(ws.recv(), timeout=30)
    except asyncio.TimeoutError:
        print(f"[连接] timeout waiting for register from {ws.remote_address}")
        await ws.close(1008, "no registration within 30s")
        return
    except websockets.exceptions.ConnectionClosed as e:
        print(f"[连接] {ws.remote_address} closed before register: {e}")
        return

    try:
        data = json.loads(raw)
    except json.JSONDecodeError as e:
        print(f"[拒绝] bad JSON from {ws.remote_address}: {raw!r} err={e}")
        await ws.close(1008, "invalid registration")
        return

    if not isinstance(data, dict) or data.get("type") != "register":
        await ws.close(1008, "first msg must be register")
        return

    # 统一 token 校验：网页 + ESP32 都要
    if RELAY_TOKEN and data.get("token") != RELAY_TOKEN:
        ip = real_ip or (ws.remote_address[0] if ws.remote_address else "?")
        print(f"[拒绝] invalid token from {ip}: got={data.get('token','')!r}")
        await ws.close(1008, "invalid token")
        return

    if str(data.get("device", "")).startswith("esp32"):
        dev = data["device"]
        if not re.match(r"^esp32[\w\u4e00-\u9fa5\-]{1,32}$", dev):
            ip = real_ip or (ws.remote_address[0] if ws.remote_address else "?")
            print(f"[拒绝] invalid esp32 name {dev!r} from {ip}")
            await ws.close(1008, "invalid device name")
            return
        c.is_esp32 = True
        c.user = dev
        old = hub.esp32s.get(dev)
        if old:
            await old.ws.close(4000, "replaced")
        hub.esp32s[dev] = c
        print(f"[连接] ESP32: {dev}")
        await c.send_json({"type": "register_ack"})
    else:
        name = data.get("user", "").strip() or "访客"
        c.user = name
        hub.browsers[name] = c
        print(f"[连接] 网页: {name}")
        await c.send_json({"type": "register_ack"})
        # 通知 esp32 设备列表
        await c.send_json({"type": "device_list", "devices": sorted(hub.esp32s.keys())})

    await c.handle()


async def main():
    parser = argparse.ArgumentParser(description="esp-macro HID relay")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--bind", type=str, default="0.0.0.0", help="绑定地址(部署时用 127.0.0.1)")
    parser.add_argument("--web", type=str, default=str(WEB_DIR), help="web 页面目录")
    args = parser.parse_args()

    hub = RelayHub()
    print(f"\n{'='*50}")
    print(f"  esp-macro relay @ {args.bind}:{args.port}")
    print(f"  ├─ web: {args.web}")
    print(f"  ├─ 网页 -> http://localhost:{args.port}/index.html")
    print(f"  └─ token: {'enabled' if RELAY_TOKEN else 'DISABLED (empty, 无认证!)'}")
    print(f"{'='*50}\n")

    async def http_handler(conn, request):
        # WebSocket 升级请求 → 返回 None 继续握手(token 校验在 register)
        if request.headers.get("Upgrade", "").lower() == "websocket":
            return None
        path = request.path if request.path else "/"
        path = path.split("?", 1)[0]   # 剥离查询串（style.css?v=… 不能被当作文件名）
        if path == "/" or path == "":
            path = "/index.html"

        # 应用层登录 / 登出：强制先经登录页取得会话 Cookie
        if path == "/login":
            peer = conn.remote_address[0] if conn.remote_address else ""
            return _http_login(request, peer)
        if path == "/logout":
            return Response(302, "Found", Headers({
                "Location": "login.html",
                "Set-Cookie": f"{COOKIE_NAME}=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict",
            }), b"")

        # 登录页自身及其静态资源放行，其余必须携带有效会话
        public = path in ("/login.html", "/style.css", "/favicon.ico", "/favicon.png")
        if RELAY_TOKEN and not public and _cookie(request, COOKIE_NAME) != RELAY_TOKEN:
            return Response(302, "Found", Headers({"Location": "login.html"}), b"")

        # 安全：只允许 web 目录内文件（relative_to 拒绝任何 ../ 逃逸）
        file = (Path(args.web) / path.lstrip("/")).resolve()
        try:
            file.relative_to(Path(args.web).resolve())
        except ValueError:
            return conn.respond(403, "Forbidden")
        suffix_map = {
            ".html": "text/html; charset=utf-8",
            ".js": "application/javascript",
            ".css": "text/css",
            ".png": "image/png",
            ".ico": "image/x-icon",
        }
        content_type = suffix_map.get(file.suffix, "application/octet-stream")
        try:
            if file.suffix in (".png", ".ico", ".jpg", ".gif", ".woff2", ".bin"):
                body = file.read_bytes()
                return Response(200, "OK", Headers({"Content-Type": content_type, "Cache-Control": "no-cache"}), body)
            text = file.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            try:
                text = file.read_text(encoding="gbk")
            except (OSError, UnicodeDecodeError):
                return conn.respond(404, "Not Found")
        return Response(200, "OK", Headers({"Content-Type": content_type, "Cache-Control": "no-cache"}), text.encode("utf-8"))

    async with serve(
        lambda ws: client_handler(ws, hub),
        args.bind, args.port,
        process_request=http_handler,
        # 死连接检测:websockets 默认 ping_interval=20s/ping_timeout=20s,
        # 也就是"浏览器静默断网"要 20-40s 才被发现,期间看门狗不会触发、鼠标还按着。
        # 这里改成 10/10 -> 10-20s 发现。没有用更激进的 5/5:ESP32 在 WiFi 上偶发
        # 延迟时可能来不及回 pong 而被踢,虽然固件会自动重连(3s),但会抖。
        ping_interval=10,
        ping_timeout=10,
    ):
        await asyncio.get_running_loop().create_future()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\n  Stopped")
