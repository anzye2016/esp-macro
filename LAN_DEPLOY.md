# esp-macro 局域网部署方案

本文档说明如何将 esp-macro 部署在**局域网内**运行，实现 ESP32 键鼠控制不依赖公网域名/HTTPS。

## 一、适用场景

- 设备与电脑在同一局域网内（如家庭/办公室）
- 不需要外网远程控制
- 希望零 HTTPS 证书配置、零域名
- 局域网可信环境（token 认证足够）

## 二、架构

```
┌─────────────┐   ws://192.168.x.x:8766   ┌──────────────┐
│  局域网 relay │◄──────────────────────────│  ESP32-S3    │
│  relay.py    │                           │  (USB HID)   │
│  (PC 常开)    │                           └──────────────┘
└──────┬──────┘
       │  http://192.168.x.x:8766/
       ▼
┌─────────────┐
│ 手机/电脑浏览器 │
└─────────────┘
```

- **relay.py**：在局域网一台常开 PC 上运行，同时提供网页（HTTP）+ WebSocket 服务
- **ESP32**：连局域网 WiFi，通过 `ws://` 明文连接 relay
- **浏览器**：访问 `http://192.168.x.x:8766/`，网页自动用 `ws://` 连接

## 三、为什么局域网用 ws:// 明文（而非 wss:// 自签名）

| 方案 | 固件 | 网页 | 结论 |
|---|---|---|---|
| `ws://` 明文 | ✅ 原生支持，零配置 | ✅ HTTP 页面连 ws:// 无警告 | **推荐** |
| `wss://` 自签名 | ⚠️ 需配置自签名 CA（`crt_bundle_attach` 会拒） | ⚠️ 浏览器证书警告 | 不推荐 |

- 固件 `esp_websocket_client` 根据 URI 前缀自动选明文/TLS
- 局域网内可信，明文足够（token 是唯一认证）

## 四、配置步骤

### 1. 启动局域网 relay

```bash
# 在局域网常开 PC 上
python3 relay.py --bind 0.0.0.0 --port 8766
```

relay.py 自带 HTTP 页面伺服（`server/web/`）+ WebSocket，无需 nginx。

- 网页：`http://192.168.x.x:8766/`
- WS：`ws://192.168.x.x:8766/`
- token 校验仍生效（relay 的 `RELAY_TOKEN`）

### 2. 配置 ESP32 固件

修改 `main/main.c`：

```c
#define WIFI_SSID       ""          // 局域网配网时填
#define WIFI_PASS       ""
#define RELAY_URI       "ws://192.168.x.x:8766/"   // ← 局域网 relay 地址
#define RELAY_TOKEN     ""          // token 已移入 NVS
```

重新编译刷机后，配网时填写 WiFi + token（与 relay 的 RELAY_TOKEN 一致）。

> 若 ESP 已运行新固件（NVS 存 token），改 RELAY_URI 需重新编译刷机。

### 3. 局域网 relay 的 systemd 服务（可选，Linux 常开机）

创建 `/etc/systemd/system/macro-lan.service`：

```ini
[Unit]
Description=esp-macro LAN Relay
After=network.target

[Service]
Type=simple
# relay.py 只做 WebSocket 转发（HID 在 ESP32 那侧），不需要任何特权，
# 不要再用 User=root（2026-10-18 安全体检已把线上服务降到专用用户 macro）
User=macro
Group=macro
WorkingDirectory=/opt/esp-macro
ExecStart=/usr/bin/python3 /opt/esp-macro/relay.py --bind 0.0.0.0 --port 8766
Restart=always
RestartSec=5
EnvironmentFile=/opt/esp-macro/.env

NoNewPrivileges=yes
PrivateTmp=yes
ProtectSystem=strict
ProtectHome=yes

[Install]
WantedBy=multi-user.target
```

> 需要先建用户：`useradd -r -s /usr/sbin/nologin -d /opt/esp-macro macro`，
> 并保证 `chown -R root:macro /opt/esp-macro && chmod 640 /opt/esp-macro/.env`。

```bash
systemctl enable --now macro-lan.service
```

### 4. token 配置（关键）

- relay 的 token 在 `.env` 的 `RELAY_TOKEN`
- ESP 固件 NVS 存 token（配网时填写）
- 两者必须一致，否则 ESP 注册被拒（固件会退回配网）

## 五、与公网部署的差异

| 项 | 公网（自建 VPS） | 局域网 |
|---|---|---|
| 访问地址 | `https://your-domain.com/macro/` | `http://192.168.x.x:8766/` |
| 协议 | wss://（HTTPS+WS） | ws://（明文） |
| nginx | 需要（TLS + basic auth） | 不需要 |
| basic auth | nginx 层 | 无（靠 token） |
| 域名/证书 | 需要 | 不需要 |
| 外网访问 | ✅ | ❌ 仅局域网 |

## 六、注意事项

1. **relay 需常开**：局域网 relay 跑在一台常开 PC/服务器上，关机则设备失联
2. **IP 变化**：局域网 IP 若变，需改固件 RELAY_URI 重新编译（或用 DHCP 保留地址/静态 IP）
3. **token 保护**：局域网无 basic auth，token 是唯一防护，勿泄露
4. **单 relay 支持多设备**：局域网 relay 可同时服务多个 ESP32（device 区分）
5. **网页更新**：改 `server/web/` 下的文件后，局域网 relay 直接生效（无需刷固件）

## 七、网页部署在 ESP 上的方案（不推荐，仅供参考）

技术上可行（ESP 有 `esp_http_server`，网页 24KB 可编入 flash），但：
- 需在固件重写整套 relay（HTTP server + WS server）
- 网页更新需重新编译刷固件
- 无外网、单设备支持
- 结论：局域网 relay 方案（本方案）更省事，改动为零