# esp-macro — ESP32 局域网远程键鼠控制

基于 **ESP32-S3** 的远程电脑控制设备：ESP32 作为 **USB HID 键鼠** 插入被控电脑，浏览器访问局域网网页即可远程控制键鼠、电源开关、OTA 升级。**无需公网服务器、无需域名和 HTTPS 证书**。

```
手机/浏览器 ──http://电脑IP:8766──► 局域网电脑 (relay.py) ◄──ws://电脑IP:8766── ESP32-S3 ──USB HID──► 被控电脑
```

## 使用方法

### 1. 启动中继（局域网内一台电脑）

```bash
# Windows：直接双击 server/start.bat
# 或手动：
cd server
pip install websockets
RELAY_TOKEN=12345678 python3 relay.py --bind 0.0.0.0 --port 8766
```

浏览器访问 `http://<电脑局域网IP>:8766/` 会先进入登录页，输入 token（默认 `12345678`，可在 `.env` 或环境变量中修改）后进入控制面板。

### 2. 编译固件（ESP-IDF v5.4）

> ⚠️ **编译前先修改 `main/main.c` 第 39 行的中继地址为你自己电脑的局域网 IP**（`localhost` 无效，ESP32 必须指向局域网内运行 relay 的电脑）：

```c
#define RELAY_URI   "ws://192.168.1.100:8766/"   /* ← 改成你的局域网 IP */
```

```bash
idf.py set-target esp32s3
idf.py build
```

### 3. 烧录并配网

```bash
python -m esptool --chip esp32s3 -b 460800 --before default_reset --after hard_reset \
  write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0 build/bootloader/bootloader.bin \
  0x8000 build/partition_table/partition-table.bin \
  0xd000 build/ota_data_initial.bin \
  0x10000 build/esp_macro.bin
```

首次启动设备会开放热点 **`ESP32-Setup-xxxx`**，手机连入后访问 `http://192.168.4.1/`，填写 WiFi、密码和 token（与中继的 `RELAY_TOKEN` 一致）。保存后自动连网注册，网页即可控制。

> 配网页上的 WiFi 密码与 Token **不回显**（留空 = 保持原值，首次配置必须填 Token），提交时会校验格式；
> 配网期间若原网络恢复，设备会自动连回去并重启退出配网（不用人工断电）。

> WiFi 和 token 保存在 ESP32 的 NVS 分区中，固件内不包含任何私密信息；之后 OTA 升级无需重新配网。

## 硬件接线（电源控制）

电源开关功能使用 **两个光耦 PC817B（DIP-4 封装）** 分别隔离控制主板的电源键和重启键，ESP32 与主板完全电气隔离：

| 功能 | ESP32 GPIO | 限流电阻 | 拉高时长 | 模拟操作 |
|:-----|:-----------|:---------|:---------|:---------|
| 开机 PWR | **GPIO 9** | **330Ω**（串联） | 1200ms | 长按电源键 |
| 重启 RST | **GPIO 10** | **470Ω**（串联） | 300ms | 短按重启键 |
| USB | 原生 USB | — | — | 插入被控电脑，枚举为键盘+鼠标 |

接线方式（每路相同，共两路）：

```
ESP32 GPIO9 ──[330Ω]──► 光耦① LED正极      光耦① 集电极 ──► 主板 PWR+ 跳线针
ESP32 GND  ──────────► 光耦① LED负极      光耦① 发射极 ──► 主板 PWR- 跳线针

ESP32 GPIO10 ─[470Ω]─► 光耦② LED正极      光耦② 集电极 ──► 主板 RST+ 跳线针
ESP32 GND  ──────────► 光耦② LED负极      光耦② 发射极 ──► 主板 RST- 跳线针
```

- GPIO 输出高 → 光耦 LED 点亮 → 输出侧三极管导通 → 等效于按下主板对应按键
- 输出侧直接并在主板 PWR/RST 跳线针上（注意 LED 正负极），与机箱开机键并联，互不影响
- 两路电阻阻值不同：330Ω 提供较大电流确保可靠触发开机，470Ω 用于重启回路
- 不需要电源控制功能可不接，网页按钮仅无回执

> 引脚选型说明：GPIO 9/10 为纯 GPIO 无特殊功能；GPIO 12 被 Octal PSRAM 占用，GPIO 46 是 strap 引脚，均不可用。

## 附加功能

### 鼠标连点（`server/web/rclick.html` + `rclick.bat`）

把 `rclick.bat` 顶部的 `SERVER` 改成你的中继地址（默认 `http://192.168.1.100:8766`），双击即打开连点页：
左键 / 右键、间隔、自动停止、按住时长都可调。**计时在 relay 端做**（浏览器标签页切到后台会被降频到 1s+，
实测最大间隔 19 秒），所以最小化、被游戏盖住都不影响；页面只下发一条 `rclick_start`，
浏览器断开 / 设备掉线 / 到时限都会自动停。

### 锁屏解锁（控制台「鼠标」面板）

输入锁屏密码 → 点「解锁」：先发一个 `Backspace` → 等 5 秒（等锁屏界面就绪）→ 每 150ms 键入一个字符；
本地账户勾上「回车」会在末尾补一次 `Enter`。大写字母和 `!@#$%^&*()_+{}|:"<>?~` 会自动转成 `shift+x`。
密码只存在页面内存里，不写 localStorage、也不进日志。
### 中继地址（不用重刷固件）

控制台「中继地址」折叠区可以把设备切到任意 `wss://域名/路径/`（公网）或 `ws://IP:端口/`（局域网），
设备写入 NVS 后重启生效；配网热点页面 `http://192.168.4.1/` 里也有同样的字段，地址写错时用它改回来。
另外设备启动后 **5 分钟内一次都没连上**、且当前地址不是编译期默认 → 自动回退默认地址并重启，避免写错地址后失联。
## 文本 / 汉字输入（本机 helper）

键盘 HID 只能发键位码，打不出任意汉字。固件额外暴露第 3 个 vendor HID 接口（usage page `0xFF00`，
64 字节 IN 报告）：relay 下行 `{"type":"text","device":"esp32_x","text":"你好"}` → ESP 切片发送 →
目标机上的 `host/helper_text.py` 读出拼好，用 `SendInput(KEYEVENTF_UNICODE)` 精确注入（不依赖输入法、
不抢剪贴板、无需联网）。**免 Python：直接运行 `host/dist/esp-macro-helper.exe`**（PyInstaller onefile，日志写在 exe 同目录 `helper_text.log`） — 双击会自动弹 UAC 提权：选「是」→ 管理员实例；选「否」→ 以普通权限继续运行（普通窗口可打字，管理员窗口打不进）。环境变量 `ESP_MACRO_HELPER_NO_ELEVATE=1` 可跳过 UAC。；也可用 Python 版 `pythonw host/helper_text.py`（需 `pip install hidapi`）。  多设备 / 热插拔自动识别：helper 每秒枚举所有 `VID 0x303A + usage_page 0xFF00` 的接口，每台一个读线程 —— 新 ESP 插上约 1 秒内自动生效，不用预先登记设备名或 MAC。
限制：UAC/锁屏（安全桌面）进不去；目标窗口需在前台；普通权限打不进管理员窗口（UIPI）；单条约 1000 汉字（MAX_WS_TEXT=3000）；网页「自动输入」含非 ASCII 时整串走 text（按 800 字节分片），纯 ASCII 仍走键位表。
## 开源声明

本项目基于 [MIT License](LICENSE) 开源。

**免责声明**：本项目仅用于远程控制**你拥有或获授权操作**的电脑，请遵守当地法律法规，勿用于未授权访问。使用本项目产生的一切后果由使用者自行承担。
