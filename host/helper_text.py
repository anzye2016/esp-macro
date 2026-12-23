#!/usr/bin/env python3
"""esp-macro 本机文本助手（Windows）

读取所有 ESP32 的 vendor HID 接口（usage page 0xFF00）送来的 UTF-8 文本，
用 SendInput(KEYEVENTF_UNICODE) 精确输出到当前焦点窗口（不经过输入法/键盘布局）。

**多设备**：每台 ESP 一个专用读线程（hidapi 一个设备一个句柄）；热插拔每秒重新枚举；
多台同时来文本时用锁串行化 SendInput（不交错）。

报告格式（64 字节）：[0]=flags(bit0=start, bit1=end) [1]=seq [2]=len(<=61) [3..]=UTF-8 字节
需要：python + hidapi（pip install hidapi）。无需联网。
"""
import ctypes
import ctypes.wintypes as wt
import os
import sys
import threading
import time
from datetime import datetime

import hid

VID = 0x303A
USAGE_PAGE = 0xFF00

if getattr(sys, "frozen", False):
    # PyInstaller onefile: __file__ 在临时解包目录 → 日志要放在 exe 旁边
    HERE = os.path.dirname(os.path.abspath(sys.executable))
else:
    HERE = os.path.dirname(os.path.abspath(__file__))
LOG = os.path.join(HERE, "helper_text.log")

_send_lock = threading.Lock()   # 多台设备同时来文本时串行 SendInput
_alive_paths = set()            # 主循环每轮枚举的结果（线程只看这份快照，不再各自枚举）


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
    返回 (sent, total)。调用者需持有 _send_lock。"""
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


# ---------------- HID reading（多设备） ----------------
def find_text_interfaces():
    """所有 VID=303A 且 usage_page=0xFF00 的接口（每台 ESP 一个）。"""
    out = []
    try:
        for d in hid.enumerate():
            if d.get("vendor_id") == VID and d.get("usage_page") == USAGE_PAGE:
                out.append(d)
    except Exception as e:  # hidapi 枚举异常
        log(f"enumerate error: {e}")
    return out


def path_tag(path):
    """给日志用的短标签：接口 + 实例号（两台是不同实例）。"""
    try:
        s = path.decode("utf-8", "replace") if isinstance(path, (bytes, bytearray)) else str(path)
        parts = s.split("#")
        iface = parts[1] if len(parts) > 1 else ""
        inst = parts[2] if len(parts) > 2 else ""
        return f"{iface} {inst}"
    except Exception:
        return str(path)[:60]


def reader_loop(info):
    """一个接口一个线程：读 64 字节报告，拼文本，SendInput。"""
    path = info["path"]
    tag = path_tag(path)
    dev = hid.device()
    try:
        dev.open_path(path)
    except Exception as e:
        log(f"open failed [{tag}]: {e}")
        return
    log(f"interface opened [{tag}]")
    buf = bytearray()
    last_enum = time.time()
    try:
        while True:
            try:
                data = dev.read(64, 1000)
            except OSError:
                break
            if not data:
                # 拔掉后 read 可能只超时：每 2s 看主循环的共享快照（hid.enumerate 很贵
                # ~0.4s 墙钟，线程自己枚举会白白烧 CPU）
                if time.time() - last_enum > 2:
                    last_enum = time.time()
                    if path not in _alive_paths:
                        break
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
                    with _send_lock:
                        sent, total = send_unicode(text)
                    log(f"text len={len(text)} events={sent}/{total} [{tag}]")
    except Exception as e:
        log(f"read error [{tag}]: {e}")
    finally:
        try:
            dev.close()
        except Exception:
            pass
        log(f"interface closed [{tag}]")


def run():
    global _alive_paths
    k32 = ctypes.windll.kernel32

    # 已有实例在跑？先看一眼（不建锁）→ 直接退出，别重复弹 UAC
    try:
        k32.OpenMutexW.restype = ctypes.c_void_p
        k32.OpenMutexW.argtypes = [ctypes.c_uint32, ctypes.c_bool, ctypes.c_wchar_p]
        k32.CloseHandle.argtypes = [ctypes.c_void_p]
        ex = k32.OpenMutexW(0x00100000, False, "esp-macro-text-helper")  # SYNCHRONIZE
        ex_err = k32.GetLastError()
    except Exception:
        ex, ex_err = None, 0
    if ex:
        k32.CloseHandle(ex)
        log("already running, exit")
        return
    if ex_err == 5:   # ACCESS_DENIED → 多半是已有更高权限的实例在跑
        log("already running (elevated), exit")
        return

    # 双击 exe（frozen）且当前不是管理员 → 自动尝试以管理员重开自己（弹 UAC）：
    #   选「是」→ 提权实例接管，本实例退出
    #   选「否」/取消 → 继续以普通权限运行（普通窗口能打字；管理员窗口打不进去）
    # 设环境变量 ESP_MACRO_HELPER_NO_ELEVATE=1 可跳过这次 UAC 直接普通权限跑。
    if os.name == "nt" and getattr(sys, "frozen", False) and not os.environ.get("ESP_MACRO_HELPER_NO_ELEVATE"):
        try:
            is_admin = bool(ctypes.windll.shell32.IsUserAnAdmin())
        except Exception:
            is_admin = True
        if not is_admin:
            try:
                ret = ctypes.windll.shell32.ShellExecuteW(None, "runas", sys.executable, None,
                                                          os.path.dirname(sys.executable), 1)
            except Exception as e:
                log(f"elevate error: {e}")
                ret = 0
            if ret > 32:
                log("elevated instance launched -> exit non-admin instance")
                return
            log(f"UAC declined (ret={ret}) -> continue non-admin")

    # 单实例：命名 mutex 已存在则直接退出（避免登录自启 + 手动启动重复跑）
    h = k32.CreateMutexW(None, False, "esp-macro-text-helper")
    if k32.GetLastError() == 183:  # ERROR_ALREADY_EXISTS
        log("already running, exit")
        return
    try:
        admin = bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        admin = False
    log(f"helper start admin={admin}")

    workers = {}   # path -> Thread
    last_count = -1
    while True:
        ifaces = find_text_interfaces()
        _alive_paths = {d["path"] for d in ifaces}
        for p in list(workers):
            if not workers[p].is_alive():
                del workers[p]
        for d in ifaces:
            p = d["path"]
            if p in workers:
                continue
            t = threading.Thread(target=reader_loop, args=(d,), daemon=True)
            t.start()
            workers[p] = t
        if len(workers) != last_count:
            log(f"devices={len(workers)}")
            last_count = len(workers)
        time.sleep(1)


if __name__ == "__main__":
    if "--probe" in sys.argv:
        ifs = find_text_interfaces()
        print(f"{len(ifs)} text interface(s):")
        for i in ifs:
            print(" ", {k: i.get(k) for k in ("path", "usage_page", "usage", "interface_number") if k != "path"},
                  path_tag(i.get("path")))
        sys.exit(0)
    run()
