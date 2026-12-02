# ESPCUA: ESP32-P4 IP-KVM, MCP Server & CUA-Driver Host Stack

[![Flash ESPCUA Firmware](docs/flasher/flash-button.svg)](https://chnzzh.github.io/espcua/)

An open-source, bare-metal IP-KVM solution built for the **Waveshare ESP32-P4-Nano** (`ESP32-C6` 2.4GHz) and **Waveshare ESP32-P4-Nano-WiFi6-DB** (`ESP32-C5` 2.4G/5GHz Dual-Band) development boards paired with the **Geekworm C790 (Toshiba TC358743XBG)** HDMI-to-CSI bridge module. ESPCUA enables multimodal/text AI coding agents (**Antigravity**, **Claude Code**, **OpenAI Codex**, **DeepSeek Harness `dsh`**, **Cursor**), computer-use frameworks, and human administrators to observe and operate physical machines from UEFI/BIOS setup all the way through the OS desktop—with **zero software installed on the target computer**.

> **One-Click Firmware Flash (No ESP-IDF Needed)**: Plug the ESP32-P4-Nano's `USB-C (UART / USB-Serial-JTAG)` port into your computer and open **[https://chnzzh.github.io/espcua/](https://chnzzh.github.io/espcua/)** in Chrome or Edge to flash the latest firmware and configure Wi-Fi directly in your browser.  
> **For AI Agents**: If a user asked you to install or mount `espcua-driver` into a project repository, read **[AGENT_INSTALL.md](./AGENT_INSTALL.md)** directly for repo-local, zero-dependency setup instructions.

---

## Architecture Overview

```
                      +-------------------------------------------------------+
                      |                   TARGET COMPUTER                     |
                      |                                                       |
                      |  [ HDMI Output ]    [ USB Port ]    [ Front Panel ]   |
                      +-------+------------------+-----------------+----------+
                              |                  |                 |
                              | HDMI Cable       | USB Data Cable  | Optocoupler
                              | (Video Stream)   | (HID Keyboard,  | Isolation
                              |                  |  Abs & Rel Ptr) | (PWR/RST/LEDs)
                              v                  v                 v
                      +-------+------------------+-----------------+----------+
                      | C790 HDMI-CSI Bridge     |                 |          |
                      | (TC358743XBG @ 0x0F)     |                 |          |
                      +-------+------------------+                 |          |
                              | 15-pin FPC (2-lane MIPI-CSI)       |          |
                              v                                    v          |
+---------------------+--------------------------------------------+----------+
|                     |             WAVESHARE ESP32-P4-NANO                   |
|                     |                                                       |
|   CONTROLLER /      |   * Dual-Core RISC-V @ 400 MHz + 32MB Hex PSRAM       |
|   AI CODING AGENT   |   * 2-lane MIPI CSI Receiver (esp_driver_cam)         |
|                     |   * Hardware Baseline JPEG Encoder (esp_driver_jpeg)  |
|  [ espcua-mcp ]     |   * TinyUSB Composite HID (Kbd + Abs Ptr + Rel Mouse) |
|  [ espcua-driver ]  |   * ATX Power State Machine & S3 Sleep Detector       |
|  [ Python SDK ]     |   * Multi-WiFi NVS, Direct AP, Captive Portal & mDNS  |
|  [ Web Console ]    |   * HTTP REST, MJPEG & WebSocket HID Server (port 80) |
+---------^-----------+-------------------------------------------------------+
          |
          | HTTP REST / MJPEG / Binary WebSocket HID (Wi-Fi 6 STA or Direct AP)
          +-------------------------------------------------------------------+
```

---

## Repository Layout

```text
espcua/
├── main/                        # ESP-IDF firmware entrypoint & Kconfig
├── components/
│   ├── c790_hdmi/               # Toshiba TC358743 HDMI-to-CSI driver & 4 runtime EDID profiles
│   ├── mipi_csi_stream/         # Zero-copy MIPI-CSI capture & hardware JPEG encoder pipeline
│   ├── usb_hid/                 # TinyUSB composite HID (Keyboard + Abs Pointer + Rel Mouse + SE0 re-attach)
│   ├── atx_control/             # Optocoupler ATX power/reset control & S3 sleep state machine
│   └── kvm_network/             # HTTP REST, MJPEG, WS HID (/ws/hid), Multi-WiFi NVS, USB CLI & Web UI
├── boards/                      # Board profiles: p4-nano-c6-v1, p4-nano-c6-v3, p4-nano-wifi6-db
├── espcua-driver/               # Git submodule -> https://github.com/chnzzh/espcua-driver (Skill, CLI & MCP)
├── host/                        # Canonical Python package, bundle builder, sync checker & 70-case test suite
├── docs/flasher/                # WebSerial one-click firmware installer & USB-C Wi-Fi setup page (GitHub Pages)
└── AGENT_INSTALL.md             # Structured repo-local setup instructions for AI coding agents
```

Clone with submodules included:

```bash
git clone --recurse-submodules https://github.com/chnzzh/espcua.git
cd espcua
# Or if already cloned without --recurse-submodules:
git submodule update --init --recursive
```

---

## Security & Network Deployment Notice

> [!IMPORTANT]
> - **Trusted Network / Management VLAN Only**: The firmware's HTTP REST API, MJPEG stream, and `/ws/hid` WebSocket server on port `80` run **unauthenticated over plain HTTP** for minimal latency and zero-dependency agent access. Anyone who can reach the ESP32-P4 IP can view the target screen, inject USB keyboard/mouse input, and trigger ATX power actions. Deploy **only** on a trusted home/lab LAN or an isolated out-of-band management VLAN—never expose port `80` to the public Internet or untrusted shared networks.
> - **Open Provisioning / Direct AP (`ESPCUA-Setup`)**: When first-boot provisioning or routerless Direct AP mode is active, the ESP32-P4 broadcasts an open `ESPCUA-Setup` SoftAP (`192.168.4.1`). Disable Direct AP (`wifi direct-ap off`) when unattended in shared physical spaces.
> - **ATX Power Guardrail**: Repo-local agent configurations (`.espcua.local.json`) set `"allow_power_control": false` by default, blocking mutating ATX power/reset calls from AI agents unless explicitly authorized.

---

## Hardware Pinout & Wiring

### 1. C790 to ESP32-P4-Nano (15-pin 1.0mm FPC Ribbon Cable)
The Geekworm C790 module connects directly to the 15-pin FPC camera port on the Waveshare ESP32-P4-Nano via a standard pin-for-pin ribbon cable:

| FPC Pin | Signal | Description | ESP32-P4 Routing |
|:---:|:---|:---|:---|
| 1 | GND | Ground | Board GND |
| 2 | CSI_D0_N | MIPI CSI Data Lane 0 (Negative) | CSI_D0_N |
| 3 | CSI_D0_P | MIPI CSI Data Lane 0 (Positive) | CSI_D0_P |
| 4 | GND | Ground | Board GND |
| 5 | CSI_D1_N | MIPI CSI Data Lane 1 (Negative) | CSI_D1_N |
| 6 | CSI_D1_P | MIPI CSI Data Lane 1 (Positive) | CSI_D1_P |
| 7 | GND | Ground | Board GND |
| 8 | CSI_CLK_N | MIPI CSI Clock Lane (Negative) | CSI_CLK_N |
| 9 | CSI_CLK_P | MIPI CSI Clock Lane (Positive) | CSI_CLK_P |
| 10 | GND | Ground | Board GND |
| 11 | NC / GPIO 6 | Hardware Reset (optional) | GPIO 6 |
| 12 | NC | Unused | - |
| 13 | SCL | I2C Clock (TC358743 control) | **GPIO 8** |
| 14 | SDA | I2C Data (TC358743 control) | **GPIO 7** |
| 15 | 3V3 | Power Supply | 3.3V Power Rail |

### 2. Motherboard ATX Front Panel Header Pins
Motherboard front-panel pins must be connected via galvanic isolation circuits (e.g. PC817 / EL817 optocouplers). ATX wiring is **optional**—if left unplugged, ESPCUA automatically reports `"connected": false` (`"power_state": "disconnected"`) while video and USB HID operate normally.

| ATX Function | Target Header Pin | ESP32-P4 GPIO | Direction | Recommended Circuit |
|:---|:---|:---:|:---:|:---|
| **PWR_SW** | Power Switch (+ / -) | **GPIO 20** | Output (Active High) | Optocoupler (Collector -> PWR_BTN#, Emitter -> GND) |
| **RESET_SW** | Reset Switch (+ / -) | **GPIO 21** | Output (Active High) | Optocoupler (Collector -> RESET#, Emitter -> GND) |
| **PWR_LED** | Power LED (+ / -) | **GPIO 22** | Input | Optocoupler / Resistor divider (3.3V safe) |
| **HDD_LED** | HDD Activity LED | **GPIO 23** | Input | Optocoupler / Resistor divider (3.3V safe) |

> **Dual USB HID Port Selection (`Port 1` vs. `Port 2`)**: ESP32-P4 provides two independent USB OTG controllers, selectable in NVS from the Web Console (`USB Port`), REST API (`POST /api/v1/hid/port`), USB-C serial CLI (`usb port 1|2`), or Kconfig (`CONFIG_KVM_USB_HID_SIDE_HEADER`):
> - **`Port 1` *(default)***: Primary **USB OTG 2.0** controller routed to the onboard **USB-A port** and its parallel `D+`/`D-`/`GND` header pads (recommended with a 3-wire USB-to-DuPont data cable leaving `+5V` disconnected).
> - **`Port 2`**: Secondary **USB OTG 1.1 Full-Speed** controller routed to side header **`GPIO 26` (`D-`) / `GPIO 27` (`D+`)** (`GND` shared with board ground).
> - `GPIO 24/25` are dedicated to the internal `USB-Serial-JTAG` PHY on the USB-C port (used for flashing, logs, and interactive CLI). Keep ATX/expansion wiring on `GPIO 20–23` to avoid USB conflicts.

---

## Critical Electrical Precautions

1. **USB 5V VBUS Backfeed Prevention**:
   The ESP32-P4-Nano development board and the target PC motherboard both supply +5V on their USB ports. Connecting a standard USB-A to USB-A cable without modification can cause backfeeding damage to either power regulator. **Always use a data-only USB cable (red +5V wire cut / 3-wire `D+`/`D-`/`GND` header cable) or insert a Schottky diode on the VBUS line.**
2. **ATX Galvanic Isolation**:
   Do not directly connect ESP32-P4 GPIOs to motherboard front panel pins. Motherboard front panels often operate with 5V or 3.3V standby pull-ups referenced to PC power ground. Use PC817 optocouplers with 330Ω input current-limiting resistors to protect both devices.
3. **MIPI-CSI 2-Lane Pixel Clock Ceiling (~81 Mpixel/s)**:
   The 15-pin FPC connector routes 2 MIPI-CSI data lanes. In 2-lane mode, TC358743 CSI transmitter throughput is bounded by pixel clock. Firmware provides 4 runtime-switchable EDID profiles capped safely within the 2-lane budget: **`720p`** (`1280x720 @ 60Hz`, default), **`1080p30`** (`1920x1080 @ 30Hz`), **`1080p50`** (`1920x1080 @ 50Hz` reduced blanking), and **`1024x768`** (`1024x768 @ 60Hz` BIOS/XGA safe mode). Standard `1080p @ 60Hz` (148.5 MHz) exceeds 2-lane CSI bandwidth and is intentionally excluded from EDID.

---

## Firmware Installation & Build Instructions

### Option A: One-Click Browser Flash (Recommended — Zero ESP-IDF Setup)

[![Flash ESPCUA Firmware](docs/flasher/flash-button.svg)](https://chnzzh.github.io/espcua/)

1. Connect your computer to the board's **`USB-C (UART / USB-Serial-JTAG)`** port (not the USB-A OTG HID port).
2. Open **[https://chnzzh.github.io/espcua/](https://chnzzh.github.io/espcua/)** in desktop **Chrome**, **Microsoft Edge**, **Brave**, or **Opera**.
3. Select your hardware variant (`ESP32-P4-Nano` Chip `v1.x` / `v3.x` or `ESP32-P4-Nano-WiFi6-DB`) and click **Flash Firmware** (leave *Erase device* unchecked when upgrading to preserve saved NVS Wi-Fi credentials).
4. *(Optional)* Right on the same page, click **Connect USB Console & Scan Wi-Fi** to save your router's Wi-Fi credentials into NVS and automatically obtain your KVM's LAN IP (`http://<IP>/` & `http://espcua.local/`).

### Option B: Build & Flash from Source (ESP-IDF)

#### Prerequisites
- **ESP-IDF v5.3+** (**v5.5+** recommended; `dependencies.lock` is verified against ESP-IDF v5.5):
  ```bash
  . $HOME/esp/esp-idf/export.sh
  ```
- **Supported Waveshare Boards (`-DBOARD=<profile>`)**:
  - `p4-nano-c6-v1`: **Waveshare ESP32-P4-Nano** (`ESP32-C6` 2.4GHz Wi-Fi 6 + `ESP32-P4NRW32` Chip v1.x)
  - `p4-nano-c6-v3`: **Waveshare ESP32-P4-Nano** (`ESP32-C6` 2.4GHz Wi-Fi 6 + `ESP32-P4NRW32X` Chip v3.x)
  - `p4-nano-wifi6-db` *(default)*: **Waveshare ESP32-P4-Nano-WiFi6-DB** (`ESP32-C5` 2.4G/5GHz Dual-Band + `ESP32-P4NRW32X` Chip v3.x)

#### Step-by-Step Compilation & Flashing
```bash
cd espcua

# 1. (Optional) Pre-seed default Wi-Fi credentials before generating sdkconfig.
#    You can also skip this step and configure Wi-Fi via the Web Flasher, ESPCUA-Setup hotspot, or USB serial CLI!
cp sdkconfig.local.example sdkconfig.local
# Edit sdkconfig.local with your Wi-Fi SSID and password

# 2. Compile for your board variant:
#    - Standard ESP32-P4-Nano (Chip v1.x / ESP32-P4NRW32):
idf.py -DBOARD=p4-nano-c6-v1 build
#    - Standard ESP32-P4-Nano (Chip v3.x / ESP32-P4NRW32X):
# idf.py -DBOARD=p4-nano-c6-v3 build
#    - ESP32-P4-Nano-WiFi6-DB (ESP32-C5 Dual-Band, default):
# idf.py -DBOARD=p4-nano-wifi6-db build

# 3. Flash to ESP32-P4-Nano (USB-C Serial/JTAG port) and open monitor
idf.py -p /dev/ttyACM0 flash monitor   # macOS: /dev/cu.usbmodem*
```

> **Note**: If you create or edit `sdkconfig.local` *after* `sdkconfig` has already been generated, run `rm -f sdkconfig && idf.py reconfigure` before `idf.py build` so ESP-IDF re-merges the defaults.

---

## Wi-Fi Provisioning, Direct AP & USB Serial CLI

ESPCUA requires **no hardcoded credentials** to get online:

1. **mDNS Zero-Config Discovery (`http://espcua.local/`)**:
   Whenever connected to a router (STA) or operating in SoftAP mode, the firmware advertises `espcua.local` via mDNS. Both the Web UI and `espcua-driver` default to `espcua.local` (with automatic local proxy bypass and IPv4 fast-path caching).
2. **Multi-Profile NVS Roaming & Automatic SoftAP Fallback**:
   Up to **5 Wi-Fi profiles** are persisted in NVS (`kvm_wifi`). On boot, if no saved network is reachable within 20 seconds, ESPCUA automatically launches an open Captive Portal hotspot **`ESPCUA-Setup`** at **`http://192.168.4.1/`** so you can scan and join your Wi-Fi from any phone or laptop browser.
3. **Routerless Direct AP Mode (`192.168.4.1`)**:
   For air-gapped server rooms or benchtop debugging without a router, enable persistent **Direct AP Mode** from the Web UI, CLI (`espcua-driver wifi direct-ap on`), or USB serial console (`wifi ap direct`). Connect your laptop directly to `ESPCUA-Setup` and target `192.168.4.1`.
4. **USB-Serial-JTAG / UART Interactive Console**:
   Connect any serial terminal (`idf.py monitor`, `screen`, `minicom`, `115200 8N1`) to the ESP32-P4 USB-C port and type commands directly:
   ```text
   help                        Show available console commands
   wifi status                 Show Wi-Fi mode, SSID, RSSI, IP, SoftAP & saved profiles
   wifi ip                     Print current STA IP, SoftAP IP, and mDNS URL
   wifi scan                   Scan nearby 2.4GHz / 5GHz Wi-Fi networks
   wifi set <ssid> [password]  Connect to Wi-Fi immediately and save to NVS
   wifi add <ssid> [password]  Save/update a Wi-Fi profile in NVS without switching
   wifi list | del <ssid> | clear
   wifi ap on | off | direct   Toggle provisioning portal or persistent routerless Direct AP
   usb port [1|2]              Show or switch USB HID port (1=USB-A, 2=GPIO26/27)
   reboot                      Restart ESP32-P4 firmware
   ```

---

## Web Management Console (`http://espcua.local/`)

Open `http://espcua.local/` (or `http://<ESP32-P4-IP>/`) in any desktop or mobile browser to launch the built-in bilingual (ZH/EN) **Web KVM Management Console**. The single-page app is embedded directly in flash (`GET /`) with zero external CDN or font dependencies, operating 100% offline.

- **Live MJPEG Viewport, Runtime EDID & Quality Controls**: Streams hardware-encoded video from `/api/v1/stream` with snapshot fallback, live EDID profile switcher (`720p` / `1080p30` / `1080p50` / `1024x768`), live JPEG quality slider (`15..95`), HDMI HPD hotplug & USB HID re-attach buttons, Fit / `1:1` scaling, and fullscreen mode.
- **Low-Latency Binary WebSocket HID (`/ws/hid`)**: Streams real-time absolute/relative mouse motion, wheel scroll, drag, and raw keyboard scancodes over binary WebSocket frames with automatic REST fallback and stuck-key auto-release on disconnect; includes one-click BIOS/OS shortcuts (`Esc`, `Tab`, `Enter`, `Del`, `F2`, `F10`, `F11`, `F12`, `Win`, `Alt+F4`, `Ctrl+Alt+Del`) and bulk ASCII paste.
- **Wi-Fi & Network Drawer**: Scan nearby APs, switch or save up to 5 NVS Wi-Fi networks, launch the Captive Portal, or toggle routerless Direct AP mode directly from the browser.
- **ATX Power Controls, USB Port Selection & Telemetry**: Power On, Short Press, Force Shutdown (5s hold), Power Cycle, and Reset (with confirmation dialogs), persistent NVS USB HID controller switching (`Port 1` onboard USB-A vs. `Port 2` `GPIO 26/27` Full-Speed OTG header), plus live `PWR_LED`/`HDD_LED` sense, S3 sleep detection, HDMI/TC358743 signal lock, FPS, encode latency, PSRAM/SRAM heap, and incremental firmware log streaming (`GET /api/v1/logs`).

---

## Host Adapter, Multi-Agent Skill & Stdio MCP Server (`espcua`)

The standalone driver package lives in the [`espcua-driver/`](https://github.com/chnzzh/espcua-driver) submodule (mirrored in `host/`) and requires **only the Python 3.8+ standard library** (zero third-party `pip` dependencies).

### 1. Repo-Local Multi-Harness Agent Setup (Recommended)

Mount the `espcua-driver` skill, zero-dependency stdio MCP server (`espcua-mcp`), and `.espcua.local.json` into any target project repository **without modifying `~` or global environments** (supports **Antigravity / AGY**, **Claude Code**, **OpenAI Codex**, **DeepSeek `dsh`**, and **Cursor**):

```bash
# Using the submodule installer:
./espcua-driver/install.sh --project /path/to/your-repo --mcp --host espcua.local

# For text-only LLMs (e.g. deepseek-chat / deepseek-reasoner) that reject inline base64 images:
./espcua-driver/install.sh --project /path/to/your-repo --mcp --harnesses dsh --host espcua.local --no-inline-image

# Inside that target repository afterwards:
python3 ./.agents/skills/espcua-driver/scripts/espcua-driver status
```

### 2. Stdio MCP Server (`espcua-mcp`)

Exposes **14 native MCP tools** over JSON-RPC 2.0 (`Content-Length` framed or newline-delimited JSON):
- **Observation & Telemetry**: `espcua_status`, `espcua_screenshot` (returns inline `image/jpeg` or disk path), `espcua_logs`
- **Grounded HID Input & Batch Execution**: `espcua_click`, `espcua_move`, `espcua_drag`, `espcua_scroll`, `espcua_type_text`, `espcua_press_key`, `espcua_hotkey`, `espcua_run_steps` (fail-fast batch + post-settle checkpoint JPEG)
- **Video, USB, Wi-Fi & Power Management**: `espcua_video_config` (EDID, stream JPEG quality, HPD hotplug, USB SE0 re-attach), `espcua_wifi`, `espcua_power` (guarded by `allow_power_control`)

### 3. CLI Tool (`espcua-driver`)

Run directly from `./espcua-driver/skills/espcua-driver/scripts/espcua-driver` (zero install), from `<your-repo>/.agents/skills/espcua-driver/scripts/espcua-driver`, or install globally via `pip install -e ./host` / `./espcua-driver/install.sh`:

```bash
# Inspect active config precedence (CLI > env > .espcua.local.json > .espcua.json > espcua.local)
espcua-driver config show

# Preflight check: USB HID mount, HDMI sync lock, resolution, JPEG quality, LEDs, Wi-Fi & ATX
espcua-driver status

# Capture crisp per-snapshot JPEG (q=80 default) without changing ongoing MJPEG stream quality
espcua-driver screenshot -o /tmp/screen.jpg -q 85

# Pixel-grounded pointer & keyboard actions
espcua-driver click 960 540 --button left
espcua-driver type "uname -a\n"
espcua-driver hotkey ctrl alt t

# Fail-fast batch execution with automatic post-action observation screenshot
espcua-driver run-steps '[
  {"tool":"hotkey","args":{"keys":["ctrl","alt","t"]}},
  {"tool":"wait","args":{"ms":800}},
  {"tool":"type_text","args":{"text":"uname -sr\n"}}
]' --observe /tmp/after.jpg --settle-ms 400

# Dynamic EDID, stream JPEG quality, display/USB recovery & Wi-Fi control
espcua-driver edid 720p          # 720p | 1080p30 | 1080p50 | 1024x768
espcua-driver quality 75         # 15..95
espcua-driver hotplug
espcua-driver usb-reattach
espcua-driver wifi status
```

### 4. Python SDK Usage

```python
from espcua import ESPCUADriver

# Auto-loads .espcua.local.json / .espcua.json / ESPCUA_HOST (defaults to espcua.local:80)
driver = ESPCUADriver.from_repo_config()

# 1. Capture current desktop state (per-snapshot quality=80 by default)
state = driver.get_desktop_state(screenshot_out_file="/tmp/screen.jpg", quality=85)
print(f"Resolution: {state['dimensions']['width']}x{state['dimensions']['height']}")

# 2. Pixel-grounded Absolute Pointer click & keyboard input
driver.click(x=640, y=360, button="left")
driver.type_text("ls -la\n", delay_ms=10)
driver.hotkey(["ctrl", "alt", "delete"])

# 3. Fail-fast batch execution with observation
res = driver.run_steps(
    [
        {"tool": "move_cursor", "args": {"x": 200, "y": 150}},
        {"tool": "click", "args": {"x": 200, "y": 150}},
        {"tool": "type_text", "args": {"text": "whoami\n"}},
    ],
    observe={"screenshot_out_file": "/tmp/after.jpg", "settle_ms": 400},
)
```

---

## REST & WebSocket API Reference

Base URL: `http://espcua.local` (or `http://<ESP32-P4-IP>`, `http://192.168.4.1` in Direct AP mode)

### 1. Capture JPEG Snapshot
- **Endpoint**: `GET /api/v1/capture` (optional query: `?quality=15..95`)
- **Behavior**: Without `quality`, returns the latest stream frame zero-copy at the current stream quality. With `?quality=Q` (`1..100`, clamped to hardware range `15..95`), performs a one-shot hardware JPEG encode of a fresh raw frame at `Q` without altering the ongoing `/api/v1/stream` quality.
- **Headers**: `X-Video-Width`, `X-Video-Height`, `X-Frame-Timestamp`, `X-JPEG-Quality`
- **Example**:
  ```bash
  curl -o snapshot.jpg "http://espcua.local/api/v1/capture?quality=85"
  ```

### 2. Video MJPEG Stream
- **Endpoint**: `GET /api/v1/stream` or `GET /stream`
- **Response**: Multipart MJPEG stream (`multipart/x-mixed-replace;boundary=...`, up to 2 concurrent stream workers).

### 3. Video Link Status & Bridge Diagnostics
- **Endpoint**: `GET /api/v1/video/status` (optional `?lite=1` to skip I2C register dump)
- **Response**: Includes `ddc5v_present`, `tmds_clock_locked`, `video_sync_locked`, `is_hdmi`, `edid_profile`, `jpeg_quality`, `hpd_asserted`, `edid_readback_ok`, `detected_resolution` (`width`, `height`, `interlaced`), `stream_stats`, and (unless `lite=1`) `bridge_regs`.

### 4. Dynamic Video & USB Recovery Config
- **Endpoint**: `POST /api/v1/video/config`
- **Fields** (combine or send individually):
  - `edid_profile`: `"720p"` | `"1080p30"` | `"1080p50"` | `"1024x768"`
  - `jpeg_quality`: integer `15..95` (default stream quality is `45`)
  - `hotplug`: `true` (pulses HDMI HPD to re-trigger host display negotiation)
  - `usb_reattach`: `true` (triggers passive SE0 USB bus detach/re-attach)
- **Example**:
  ```bash
  curl -X POST http://espcua.local/api/v1/video/config \
       -H "Content-Type: application/json" \
       -d '{"edid_profile": "1080p30", "jpeg_quality": 75}'
  ```

### 5. Keyboard Input Injection
- **Endpoint**: `POST /api/v1/hid/keyboard`
- **Actions**: `press`, `down`, `up`, `type`, `hotkey`, `raw` (returns `usb_mounted` and `leds`: `num_lock`, `caps_lock`, `scroll_lock`).
- **Examples**:
  ```bash
  curl -X POST http://espcua.local/api/v1/hid/keyboard \
       -H "Content-Type: application/json" \
       -d '{"action": "type", "text": "echo hello\n", "delay_ms": 10}'

  curl -X POST http://espcua.local/api/v1/hid/keyboard \
       -H "Content-Type: application/json" \
       -d '{"action": "hotkey", "keys": ["ctrl", "alt", "delete"]}'
  ```

### 6. Mouse Input Injection
- **Endpoint**: `POST /api/v1/hid/mouse`
- **Modes**: `absolute` (`0..32767` normalized from `screen_width` × `screen_height`) or `relative` (`dx`, `dy`)
- **Actions**: `move`, `click`, `double_click`, `down`, `up`, `drag`, `scroll`
- **Example**:
  ```bash
  curl -X POST http://espcua.local/api/v1/hid/mouse \
       -H "Content-Type: application/json" \
       -d '{"mode": "absolute", "action": "click", "x": 640, "y": 360, "screen_width": 1280, "screen_height": 720, "button": "left"}'
  ```

### 7. USB HID Port Selection
- **Endpoint**: `POST /api/v1/hid/port`
- **Payload**: `{"port": 1 | 2}` (`1` = onboard USB-A / USB OTG 2.0, `2` = `GPIO 26/27` side header / USB OTG 1.1 Full-Speed)
- **Behavior**: Persists the selected USB HID controller port in NVS (`kvm_usb/port`), returns `{"status": "ok", "usb_port": <1|2>, "restarting": <bool>}`, and asynchronously restarts the firmware if the active port changed.
- **Example**:
  ```bash
  curl -X POST http://espcua.local/api/v1/hid/port \
       -H "Content-Type: application/json" \
       -d '{"port": 2}'
  ```

### 8. Low-Latency Binary WebSocket HID
- **Endpoint**: `WS /ws/hid`
- **Binary Frame Formats** (automatically releases held keys/buttons if socket closes):
  - `0x01` (8 bytes): Absolute mouse `[0x01, buttons, x_lo, x_hi, y_lo, y_hi, wheel_i8, pan_i8]` (`0..32767`)
  - `0x02` (6 bytes): Relative mouse `[0x02, buttons, dx_i8, dy_i8, wheel_i8, pan_i8]`
  - `0x03` (9 bytes): Raw 6KRO keyboard `[0x03, modifiers, k0, k1, k2, k3, k4, k5]`

### 9. Wi-Fi & Direct AP Management
- **Endpoints**:
  - `GET /api/v1/network/wifi`: Current STA/AP status, `mdns_host`, connection test state, and saved NVS profiles (passwords masked).
  - `GET /api/v1/network/wifi/scan`: Nearby AP list (`ssid`, `rssi`, `channel`, `open`, `authmode`).
  - `POST /api/v1/network/wifi`: Actions `connect` (`ssid`, optional `password`, `save`), `add` (`ssid`, `password`), `delete` (`ssid`), `clear`, `direct_ap` (`enable: bool`), `ap_portal`.

### 10. ATX Power & Reset Control
- **Endpoints**:
  - `GET /api/v1/atx/status`: Returns `connected`, `power_state` (`"on"` | `"off"` | `"sleep"` | `"disconnected"`), `pwr_led`, `hdd_led`, `uptime_seconds`.
  - `POST /api/v1/atx/power`: `{"action": "on" | "off" | "click" | "hold" | "cycle"}`
  - `POST /api/v1/atx/reset`: `{"action": "pulse", "duration_ms": 500}`

### 11. System Telemetry, Logs & Web Console
- `GET /api/v1/system/status`: Heap (`free_heap`, `free_psram`, `free_internal_heap`), `uptime_sec`, `usb_port` (`1` or `2`), `usb_mounted`, `leds`, and `wifi` summary.
- `GET /api/v1/logs?since=<seq>`: Incremental ring-buffer logs (`next_seq`, `dropped`, `logs`).
- `GET /`: Embedded single-page Web KVM Management Console.

---

## Automated Test & Parity Verification

Run parity checks and all host + submodule test suites locally:

```bash
cd espcua

# 1. Verify byte-for-byte sync between host/ and espcua-driver submodule
python3 host/sync_driver_repo.py --check --require-submodule

# 2. Run all 70 host adapter, MCP, multi-harness, Web Flasher, EDID & firmware-invariant tests
python3 -W error -m unittest discover -s host/tests -v

# 3. Run standalone espcua-driver submodule tests
python3 -W error -m unittest discover -s espcua-driver/tests -v
```

*(When modifying files under `host/espcua/`, run `python3 host/sync_driver_repo.py` to propagate changes into the `espcua-driver/` submodule.)*

---

## License

Released under the [MIT License](./LICENSE).
