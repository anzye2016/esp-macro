#!/usr/bin/env python3
"""esp-macro 本机文本助手（Windows）

读取 ESP32 的第 3 个 vendor HID 接口（usage page 0xFF00）送来的 UTF-8 文本，
用 SendInput(KEYEVENTF_UNICODE) 精确输出到当前焦点窗口（不经过输入法/键盘布局）。

报告格式（64 字节）：[0]=flags(bit0=start, bit1=end) [1]=seq [2]=len(<=61) [3..]=UTF-8 字节
需要：python + hidapi（pip install hidapi）。无需联网。
"""
import ctypes
import ctypes.wintypes as wt
import os
import sys
import time
from datetime import datetime

import hid

VID = 0x303A
PID = 0x4008
USAGE_PAGE = 0xFF00

HERE = os.path.dirname(os.path.abspath(__file__))
LOG = os.path.join(HERE, "helper_text.log")


def log(msg):
    try:
        with open(LOG, "a", encoding="utf-8") as f:
            f.write(f"{datetime.now():%Y-%m-%d %H:%M:%S} {msg}\n")
    except OSError:
        pass


# ---------------- SendInput(UNICODE) ----------------
user32 = ctypes.windll.user32
ULONG_PTR = ctypes.c_size_t


class KEYBDINPUT(ctypes.Structure):
    _fields_ = (
        ("wVk", wt.WORD),
        ("wScan", wt.WORD),
        ("dwFlags", wt.DWORD),
        ("time", wt.DWORD),
        ("dwExtraInfo", ULONG_PTR),
    )


class MOUSEINPUT(ctypes.Structure):
    _fields_ = (
        ("dx", wt.LONG),
        ("dy", wt.LONG),
        ("mouseData", wt.DWORD),
        ("dwFlags", wt.DWORD),
        ("time", wt.DWORD),
        ("dwExtraInfo", ULONG_PTR),
    )


class INPUT(ctypes.Structure):
    class _U(ctypes.Union):
        # 必须含 MOUSEINPUT：它才是 union 里最大的成员（x64 下 INPUT 应为 40 字节），
        # 只放 KEYBDINPUT 会得到 32 字节 → SendInput 返回 0、GetLastError=87。
        _fields_ = (("mi", MOUSEINPUT), ("ki", KEYBDINPUT))

    _anonymous_ = ("u",)
    _fields_ = (("type", wt.DWORD), ("u", _U))


INPUT_KEYBOARD = 1
KEYEVENTF_KEYUP = 0x0002
KEYEVENTF_UNICODE = 0x0004


def send_unicode(text):
    """把文本作为 Unicode 按键事件注入（每个 UTF-16 码元一次 down + up）。
    返回 (sent, total)。"""
    raw = text.encode("utf-16-le", "surrogatepass")
    events = []
    for i in range(0, len(raw), 2):
        unit = int.from_bytes(raw[i:i + 2], "little")
        for flags in (KEYEVENTF_UNICODE, KEYEVENTF_UNICODE | KEYEVENTF_KEYUP):
            events.append(
                INPUT(type=INPUT_KEYBOARD,
                      ki=KEYBDINPUT(wVk=0, wScan=unit, dwFlags=flags, time=0, dwExtraInfo=0))
            )
    sent = 0
    for off in range(0, len(events), 64):
        batch = events[off:off + 64]
        arr = (INPUT * len(batch))(*batch)
        n = user32.SendInput(len(batch), arr, ctypes.sizeof(INPUT))
        sent += n
        if n != len(batch):
            log(f"SendInput partial {n}/{len(batch)} err={ctypes.GetLastError()}")
        time.sleep(0.002)
    return sent, len(events)


# ---------------- HID reading ----------------
def find_text_interface():
    try:
        # 不写死 PID：接口数变化时 ESP-IDF 自动生成的 PID 会变（0x4008 → 0x400c）
        for d in hid.enumerate():
            if d.get("vendor_id") == VID and d.get("usage_page") == USAGE_PAGE:
                return d
    except Exception as e:  # hidapi 枚举异常
        log(f"enumerate error: {e}")
    return None


def run():
    # 单实例：命名 mutex 已存在则直接退出（避免登录自启 + 手动启动重复跑）
    k32 = ctypes.windll.kernel32
    h = k32.CreateMutexW(None, False, "esp-macro-text-helper")
    if k32.GetLastError() == 183:  # ERROR_ALREADY_EXISTS
        log("already running, exit")
        return
    try:
        admin = bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        admin = False
    log(f"helper start admin={admin}")
    while True:
        info = find_text_interface()
        if not info:
            time.sleep(0.5)
            continue
        dev = hid.device()
        try:
            dev.open_path(info["path"])
        except Exception as e:
            log(f"open failed: {e}")
            time.sleep(1)
            continue
        log("interface opened")
        buf = bytearray()
        dead = False
        try:
            while not dead:
                try:
                    data = dev.read(64, 1000)
                except OSError:
                    dead = True
                    break
                if not data:
                    continue
                if len(data) < 3:
                    continue
                flags, seq, ln = data[0], data[1], data[2]
                ln = min(ln, len(data) - 3, 61)
                if flags & 0x01:
                    buf = bytearray()
                buf += bytes(data[3:3 + ln])
                if flags & 0x02:
                    text = buf.decode("utf-8", "replace")
                    buf.clear()
                    if text:
                        sent, total = send_unicode(text)
                        log(f"text len={len(text)} events={sent}/{total}")
        except Exception as e:
            log(f"read error: {e}")
        finally:
            try:
                dev.close()
            except Exception:
                pass
        time.sleep(0.3)


if __name__ == "__main__":
    if "--probe" in sys.argv:
        info = find_text_interface()
        print("interface:", {k: info.get(k) for k in ("path", "usage_page", "usage", "interface_number")} if info else None)
        sys.exit(0)
    run()
