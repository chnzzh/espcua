"""Comprehensive test suite for ESPCUA Host Adapter and CUA-Driver Bridge."""

from __future__ import annotations

import ast
import http.client
import os
import shutil
import socket
import sys
import io
import json
import re
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import urllib.parse
import urllib.request
import urllib.error

# Add host directory to python path
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))

from espcua.keymap import (
    KEYBOARD_MOD_NONE,
    KEYBOARD_MOD_LCTRL,
    KEYBOARD_MOD_LSHIFT,
    KEYBOARD_MOD_LALT,
    KEYBOARD_MOD_LGUI,
    char_to_hid,
    name_to_hid,
    parse_hotkey,
)
from espcua.client import ESPCUAClient, ESPCUAClientError, _should_bypass_proxy
from espcua.config import DEFAULT_HOST, discover_config_files, load_repo_config, write_repo_config
from espcua.adapter import ESPCUADriver
from espcua.mcp_server import ESPCUAMCPServer
from espcua import cli


# Minimal valid JPEG binary for test responses
MOCK_JPEG = bytes([
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x01, 0x00, 0x48,
    0x00, 0x48, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x10, 0x0B, 0x0C, 0x0E, 0x0C, 0x0A, 0x10,
    0x0E, 0x0D, 0x0E, 0x12, 0x11, 0x10, 0x13, 0x18, 0x28, 0x1A, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23,
    0x25, 0x1D, 0x28, 0x3A, 0x33, 0x3D, 0x3C, 0x39, 0x33, 0x38, 0x37, 0x40, 0x48, 0x5C, 0x4E, 0x40,
    0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6D, 0x51, 0x57, 0x5F, 0x62, 0x67, 0x68, 0x67, 0x3E, 0x4D,
    0x71, 0x79, 0x70, 0x64, 0x78, 0x5C, 0x65, 0x67, 0x63, 0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x10,
    0x00, 0x10, 0x01, 0x01, 0x11, 0x00, 0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F,
    0x00, 0xF9, 0xFE, 0x8A, 0x28, 0xAF, 0xFF, 0xD9
])


class MockHTTPResponse:
    """Simulates an http.client.HTTPResponse object."""

    def __init__(self, body: bytes, headers: dict[str, str], status: int = 200):
        self._body = body
        self.headers = headers
        self.status = status

    def read(self) -> bytes:
        return self._body

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        pass


class MockKVMDispatcher:
    """In-memory mock HTTP dispatcher for ESP32-P4 IP-KVM endpoints."""

    default_logs = [
        {"seq": 1, "ts_ms": 1500, "line": "I (1500) MAIN: ESP32-P4 IP-KVM starting..."},
        {"seq": 2, "ts_ms": 2041, "line": "I (2041) C790: TC358743 C790 HDMI bridge initialized successfully"},
        {"seq": 3, "ts_ms": 7187, "line": "I (7187) KVM_NET: Got IPv4 Address: 192.168.1.100"},
    ]
    requests_log = []
    power_state = "on"
    jpeg_quality = 45
    logs = []
    dropped_logs = 0
    wifi_mode = "sta"
    wifi_sta_connected = True
    wifi_sta_ssid = "Lab-WiFi"
    wifi_sta_ip = "192.168.1.100"
    wifi_ap_active = False
    wifi_direct_ap = False
    wifi_test_state = "idle"
    wifi_profiles = []
    wifi_scan_networks = []

    @classmethod
    def reset(cls):
        cls.requests_log = []
        cls.power_state = "on"
        cls.jpeg_quality = 45
        cls.logs = [dict(entry) for entry in cls.default_logs]
        cls.dropped_logs = 0
        cls.wifi_mode = "sta"
        cls.wifi_sta_connected = True
        cls.wifi_sta_ssid = "Lab-WiFi"
        cls.wifi_sta_ip = "192.168.1.100"
        cls.wifi_ap_active = False
        cls.wifi_direct_ap = False
        cls.wifi_test_state = "idle"
        cls.wifi_profiles = [
            {"ssid": "Lab-WiFi", "has_password": True, "is_current": True, "is_last_used": True},
        ]
        cls.wifi_scan_networks = [
            {"ssid": "Lab-WiFi", "rssi": -46, "channel": 6, "open": False, "authmode": 3},
            {"ssid": "Guest-Open", "rssi": -62, "channel": 1, "open": True, "authmode": 0},
        ]

    @classmethod
    def _wifi_status_dict(cls) -> dict:
        return {
            "status": "ok",
            "mode": cls.wifi_mode,
            "sta_connected": cls.wifi_sta_connected,
            "sta_ssid": cls.wifi_sta_ssid,
            "sta_ip": cls.wifi_sta_ip,
            "sta_rssi": -46 if cls.wifi_sta_connected else 0,
            "ap_active": cls.wifi_ap_active,
            "direct_ap_mode": cls.wifi_direct_ap,
            "ap_ssid": "ESPCUA-Setup",
            "ap_ip": "192.168.4.1",
            "ap_clients": 0,
            "mdns_host": "espcua.local",
            "test_state": cls.wifi_test_state,
            "test_ssid": cls.wifi_sta_ssid if cls.wifi_test_state == "testing" else "",
            "last_error": "",
            "profiles": [dict(p) for p in cls.wifi_profiles],
        }

    @classmethod
    def handle_request(cls, req: urllib.request.Request, timeout: float = 5.0):
        url = req.full_url
        method = req.get_method()
        path = req.selector

        # Simulate unreachable port
        if ":65530" in url:
            raise urllib.error.URLError("Connection refused")

        parsed_path = path.split("?")[0]
        body_data = req.data
        parsed_body = json.loads(body_data.decode("utf-8")) if body_data else {}

        cls.requests_log.append({
            "method": method,
            "path": path,
            "url": url,
            "body": parsed_body
        })

        if method == "GET":
            if parsed_path == "/":
                webui_path = os.path.abspath(
                    os.path.join(
                        os.path.dirname(__file__),
                        "..",
                        "..",
                        "components",
                        "kvm_network",
                        "webui",
                        "index.html",
                    )
                )
                if os.path.exists(webui_path) and os.path.getsize(webui_path) > 0:
                    with open(webui_path, "rb") as f:
                        html_bytes = f.read()
                else:
                    html_bytes = (
                        b"<!DOCTYPE html><html><head><meta charset='utf-8'>"
                        b"<title>ESP32-P4 IP-KVM Console</title></head>"
                        b"<body><img id='video-stream' src='/api/v1/stream'></body></html>"
                    )
                headers = {
                    "Content-Type": "text/html; charset=utf-8",
                    "Cache-Control": "no-cache",
                    "Access-Control-Allow-Origin": "*",
                    "Content-Length": str(len(html_bytes)),
                }
                return MockHTTPResponse(html_bytes, headers, 200)
            elif parsed_path == "/api/v1/capture":
                query = path.split("?", 1)[1] if "?" in path else ""
                params = urllib.parse.parse_qs(query, keep_blank_values=True)
                eff_q = cls.jpeg_quality
                if "quality" in params:
                    raw_q = params["quality"][0]
                    try:
                        parsed_q = int(raw_q)
                    except ValueError as exc:
                        raise urllib.error.HTTPError(
                            url,
                            400,
                            "Bad Request",
                            {},
                            io.BytesIO(b'{"status":"error","error":"Invalid quality parameter"}'),
                        ) from exc
                    if parsed_q < 1 or parsed_q > 100:
                        raise urllib.error.HTTPError(
                            url,
                            400,
                            "Bad Request",
                            {},
                            io.BytesIO(b'{"status":"error","error":"Invalid quality parameter"}'),
                        )
                    eff_q = max(15, min(95, parsed_q))
                headers = {
                    "Content-Type": "image/jpeg",
                    "Content-Length": str(len(MOCK_JPEG)),
                    "X-Video-Width": "1920",
                    "X-Video-Height": "1080",
                    "X-Frame-Timestamp": "123456789",
                    "X-JPEG-Quality": str(eff_q),
                }
                return MockHTTPResponse(MOCK_JPEG, headers, 200)
            elif parsed_path == "/api/v1/video/status":
                resp = {
                    "ddc5v_present": True,
                    "tmds_clock_locked": True,
                    "video_sync_locked": True,
                    "is_hdmi": True,
                    "jpeg_quality": cls.jpeg_quality,
                    "detected_resolution": {"width": 1920, "height": 1080, "interlaced": False},
                    "stream_stats": {"current_fps": 30.0, "frames_captured": 1000},
                }
                if "lite=1" not in path:
                    resp["regs"] = {"sys_status": 135}
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/atx/status":
                resp = {
                    "connected": cls.power_state != "disconnected",
                    "power_state": cls.power_state,
                    "pwr_led": (cls.power_state == "on"),
                    "hdd_led": False,
                    "uptime_seconds": 120
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/system/status":
                resp = {
                    "status": "ok",
                    "device": "ESP32-P4-Nano-IPKVM",
                    "free_heap": 250000,
                    "free_psram": 31457280,
                    "free_internal_heap": 250000,
                    "uptime_sec": 120,
                    "wifi": {
                        "mode": cls.wifi_mode,
                        "sta_connected": cls.wifi_sta_connected,
                        "sta_ssid": cls.wifi_sta_ssid,
                        "sta_ip": cls.wifi_sta_ip,
                        "ap_active": cls.wifi_ap_active,
                        "direct_ap_mode": cls.wifi_direct_ap,
                        "mdns_host": "espcua.local",
                    },
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/network/wifi":
                return MockHTTPResponse(
                    json.dumps(cls._wifi_status_dict()).encode("utf-8"),
                    {"Content-Type": "application/json"},
                    200,
                )
            elif parsed_path == "/api/v1/network/wifi/scan":
                resp = {
                    "status": "ok",
                    "networks": [dict(n) for n in cls.wifi_scan_networks],
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/logs":
                query = path.split("?", 1)[1] if "?" in path else ""
                params = urllib.parse.parse_qs(query)
                since_raw = params.get("since", ["0"])[0]
                try:
                    since_seq = max(0, int(since_raw))
                except ValueError:
                    since_seq = 0
                filtered = [entry for entry in cls.logs if entry["seq"] > since_seq][:64]
                if filtered:
                    next_seq = filtered[-1]["seq"]
                elif cls.logs:
                    next_seq = max(since_seq, cls.logs[-1]["seq"])
                else:
                    next_seq = since_seq
                resp = {
                    "status": "ok",
                    "next_seq": next_seq,
                    "dropped": cls.dropped_logs,
                    "logs": filtered,
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif parsed_path == "/api/v1/error/500":
                raise urllib.error.HTTPError(url, 500, "Internal Server Error", {}, io.BytesIO(b"Internal Server Error"))
            else:
                raise urllib.error.HTTPError(url, 404, "Not Found", {}, io.BytesIO(b"Not Found"))

        elif method == "POST":
            if path == "/api/v1/hid/keyboard":
                resp = {
                    "status": "ok",
                    "leds": {"num_lock": False, "caps_lock": False, "scroll_lock": False}
                }
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/hid/mouse":
                return MockHTTPResponse(json.dumps({"status": "ok"}).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/atx/power":
                action = parsed_body.get("action", "click")
                if action in ("on", "click"):
                    cls.power_state = "on"
                elif action in ("off", "hold"):
                    cls.power_state = "off"
                resp = {"status": "ok", "power_state": cls.power_state}
                return MockHTTPResponse(json.dumps(resp).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/atx/reset":
                return MockHTTPResponse(json.dumps({"status": "ok"}).encode("utf-8"), {"Content-Type": "application/json"}, 200)
            elif path == "/api/v1/video/config":
                if "jpeg_quality" in parsed_body:
                    q = int(parsed_body["jpeg_quality"])
                    if q < 15 or q > 95:
                        raise urllib.error.HTTPError(
                            url, 400, "Bad Request", {}, io.BytesIO(b'{"status":"error","error":"ESP_ERR_INVALID_ARG"}')
                        )
                    cls.jpeg_quality = q
                return MockHTTPResponse(
                    json.dumps(
                        {
                            "status": "ok",
                            "edid_profile": parsed_body.get("edid_profile", "720p"),
                            "jpeg_quality": cls.jpeg_quality,
                        }
                    ).encode("utf-8"),
                    {"Content-Type": "application/json"},
                    200,
                )
            elif path == "/api/v1/network/wifi":
                act = parsed_body.get("action")
                if act == "connect":
                    ssid = parsed_body.get("ssid")
                    if not isinstance(ssid, str) or not (1 <= len(ssid.encode("utf-8")) <= 32):
                        raise urllib.error.HTTPError(
                            url, 400, "Bad Request", {}, io.BytesIO(b'{"error":"Invalid ssid"}')
                        )
                    save = bool(parsed_body.get("save", True))
                    existing = next((p for p in cls.wifi_profiles if p["ssid"] == ssid), None)
                    if "password" in parsed_body:
                        has_pw = bool(parsed_body["password"])
                    else:
                        has_pw = bool(existing["has_password"]) if existing else False
                    for p in cls.wifi_profiles:
                        p["is_current"] = False
                        p["is_last_used"] = False
                    if save:
                        if existing:
                            existing["has_password"] = has_pw
                            existing["is_current"] = True
                            existing["is_last_used"] = True
                        elif len(cls.wifi_profiles) < 5:
                            cls.wifi_profiles.append(
                                {"ssid": ssid, "has_password": has_pw, "is_current": True, "is_last_used": True}
                            )
                    cls.wifi_sta_ssid = ssid
                    cls.wifi_sta_connected = True
                    cls.wifi_mode = "testing"
                    cls.wifi_test_state = "testing"
                elif act == "add":
                    ssid = parsed_body.get("ssid")
                    if not isinstance(ssid, str) or not (1 <= len(ssid.encode("utf-8")) <= 32):
                        raise urllib.error.HTTPError(
                            url, 400, "Bad Request", {}, io.BytesIO(b'{"error":"Invalid ssid"}')
                        )
                    has_pw = bool(parsed_body.get("password", ""))
                    existing = next((p for p in cls.wifi_profiles if p["ssid"] == ssid), None)
                    if existing:
                        existing["has_password"] = has_pw
                    elif len(cls.wifi_profiles) < 5:
                        cls.wifi_profiles.append(
                            {"ssid": ssid, "has_password": has_pw, "is_current": False, "is_last_used": False}
                        )
                elif act == "delete":
                    ssid = parsed_body.get("ssid")
                    if not isinstance(ssid, str) or not ssid:
                        raise urllib.error.HTTPError(
                            url, 400, "Bad Request", {}, io.BytesIO(b'{"error":"Invalid ssid"}')
                        )
                    cls.wifi_profiles = [p for p in cls.wifi_profiles if p["ssid"] != ssid]
                elif act == "clear":
                    cls.wifi_profiles = []
                elif act == "direct_ap":
                    if not isinstance(parsed_body.get("enable"), bool):
                        raise urllib.error.HTTPError(
                            url, 400, "Bad Request", {}, io.BytesIO(b'{"error":"Missing enable bool"}')
                        )
                    cls.wifi_direct_ap = parsed_body["enable"]
                    cls.wifi_ap_active = cls.wifi_direct_ap
                    cls.wifi_mode = "ap_direct" if cls.wifi_direct_ap else "sta"
                elif act == "ap_portal":
                    cls.wifi_ap_active = True
                    cls.wifi_mode = "ap_provisioning"
                else:
                    raise urllib.error.HTTPError(
                        url, 400, "Bad Request", {}, io.BytesIO(b'{"error":"Invalid wifi action"}')
                    )
                return MockHTTPResponse(
                    json.dumps(cls._wifi_status_dict()).encode("utf-8"),
                    {"Content-Type": "application/json"},
                    200,
                )
            elif path == "/api/v1/error/400":
                raise urllib.error.HTTPError(url, 400, "Bad Request", {}, io.BytesIO(json.dumps({"error": "Bad request"}).encode("utf-8")))
            else:
                raise urllib.error.HTTPError(url, 404, "Not Found", {}, io.BytesIO(b"Not Found"))

        raise urllib.error.HTTPError(url, 405, "Method Not Allowed", {}, io.BytesIO(b""))


class MockServerTestCase(unittest.TestCase):
    """Base TestCase mocking urllib.request.urlopen."""

    def setUp(self):
        MockKVMDispatcher.reset()
        self.patcher = patch("urllib.request.urlopen", side_effect=MockKVMDispatcher.handle_request)
        self.patcher.start()

    def tearDown(self):
        self.patcher.stop()


# =============================================================================
# 1. Test Keymap Mappings & Translators
# =============================================================================
class TestKeymap(unittest.TestCase):
    """Tests keyboard mapping from ASCII and key names to HID keycodes."""

    def test_lowercase_ascii(self):
        kc, mod = char_to_hid('a')
        self.assertEqual(kc, 0x04)
        self.assertEqual(mod, KEYBOARD_MOD_NONE)

        kc_z, mod_z = char_to_hid('z')
        self.assertEqual(kc_z, 0x1D)
        self.assertEqual(mod_z, KEYBOARD_MOD_NONE)

    def test_uppercase_ascii(self):
        kc, mod = char_to_hid('A')
        self.assertEqual(kc, 0x04)
        self.assertEqual(mod, KEYBOARD_MOD_LSHIFT)

        kc_m, mod_m = char_to_hid('M')
        self.assertEqual(kc_m, 0x10)
        self.assertEqual(mod_m, KEYBOARD_MOD_LSHIFT)

    def test_digits_and_symbols(self):
        # '1' vs '!'
        kc1, mod1 = char_to_hid('1')
        self.assertEqual(kc1, 0x1E)
        self.assertEqual(mod1, KEYBOARD_MOD_NONE)

        kcexcl, modexcl = char_to_hid('!')
        self.assertEqual(kcexcl, 0x1E)
        self.assertEqual(modexcl, KEYBOARD_MOD_LSHIFT)

        # Control characters
        kc_enter, _ = char_to_hid('\n')
        self.assertEqual(kc_enter, 0x28)

        kc_space, _ = char_to_hid(' ')
        self.assertEqual(kc_space, 0x2C)

    def test_special_key_names(self):
        # Enter, Escape, Backspace, Tab
        self.assertEqual(name_to_hid("Enter"), (0x28, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("ESC"), (0x29, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Backspace"), (0x2A, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Tab"), (0x2B, KEYBOARD_MOD_NONE))

        # Function Keys
        self.assertEqual(name_to_hid("F1"), (0x3A, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("F12"), (0x45, KEYBOARD_MOD_NONE))

        # Navigation
        self.assertEqual(name_to_hid("Right"), (0x4F, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Left"), (0x50, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Down"), (0x51, KEYBOARD_MOD_NONE))
        self.assertEqual(name_to_hid("Up"), (0x52, KEYBOARD_MOD_NONE))

    def test_modifiers_and_hotkeys(self):
        # Standalone modifiers
        self.assertEqual(name_to_hid("Ctrl"), (0, KEYBOARD_MOD_LCTRL))
        self.assertEqual(name_to_hid("Alt"), (0, KEYBOARD_MOD_LALT))
        self.assertEqual(name_to_hid("Shift"), (0, KEYBOARD_MOD_LSHIFT))
        self.assertEqual(name_to_hid("Win"), (0, KEYBOARD_MOD_LGUI))

        # Hotkey combination: Ctrl + Alt + Delete
        kcodes, mods = parse_hotkey(["ctrl", "alt", "delete"])
        self.assertEqual(mods, KEYBOARD_MOD_LCTRL | KEYBOARD_MOD_LALT)
        self.assertEqual(kcodes, [0x4C])

        # Hotkey combination: Win + R
        kcodes_r, mods_r = parse_hotkey(["win", "r"])
        self.assertEqual(mods_r, KEYBOARD_MOD_LGUI)
        self.assertEqual(kcodes_r, [0x15])

    def test_edge_cases(self):
        # Empty string
        self.assertEqual(name_to_hid(""), (0, 0))
        self.assertEqual(char_to_hid(""), (0, 0))
        # Multi-char unknown
        self.assertEqual(name_to_hid("NotAKey"), (0, 0))


# =============================================================================
# 2. Test Coordinate Normalization
# =============================================================================
class TestCoordinateNormalization(unittest.TestCase):
    """Tests mapping screen pixel coordinates to 0..32767 absolute HID space."""

    def setUp(self):
        self.driver = ESPCUADriver(host="127.0.0.1", port=80)

    def test_1080p_normalization(self):
        self.driver.screen_width = 1920
        self.driver.screen_height = 1080

        # Top-left (0, 0)
        self.assertEqual(self.driver.normalize_coordinates(0, 0), (0, 0))

        # Center (960, 540)
        x_norm, y_norm = self.driver.normalize_coordinates(960, 540)
        self.assertAlmostEqual(x_norm, 16383, delta=1)
        self.assertAlmostEqual(y_norm, 16383, delta=1)

        # Bottom-right (1920, 1080)
        self.assertEqual(self.driver.normalize_coordinates(1920, 1080), (32767, 32767))

    def test_720p_normalization(self):
        self.driver.screen_width = 1280
        self.driver.screen_height = 720

        # Center (640, 360)
        x_norm, y_norm = self.driver.normalize_coordinates(640, 360)
        self.assertAlmostEqual(x_norm, 16383, delta=1)
        self.assertAlmostEqual(y_norm, 16383, delta=1)

    def test_1024x768_normalization(self):
        self.driver.screen_width = 1024
        self.driver.screen_height = 768

        # Center (512, 384)
        x_norm, y_norm = self.driver.normalize_coordinates(512, 384)
        self.assertAlmostEqual(x_norm, 16383, delta=1)
        self.assertAlmostEqual(y_norm, 16383, delta=1)

    def test_boundary_clamping(self):
        self.driver.screen_width = 1920
        self.driver.screen_height = 1080

        # Negative coordinates
        self.assertEqual(self.driver.normalize_coordinates(-100, -50), (0, 0))

        # Out-of-bounds coordinates
        self.assertEqual(self.driver.normalize_coordinates(2500, 1500), (32767, 32767))


# =============================================================================
# 3. Test ESPCUAClient with Mock Server
# =============================================================================
class TestESPCUAClient(MockServerTestCase):
    """Tests the low-level REST client communicating with the mock dispatcher."""

    def setUp(self):
        super().setUp()
        self.client = ESPCUAClient(host="127.0.0.1", port=80, timeout=2.0)

    def test_capture_endpoint(self):
        jpeg_bytes, headers = self.client.capture()
        self.assertEqual(jpeg_bytes, MOCK_JPEG)
        self.assertEqual(headers.get("X-Video-Width"), "1920")
        self.assertEqual(headers.get("X-Video-Height"), "1080")

    def test_get_video_status(self):
        res = self.client.get_video_status()
        self.assertTrue(res["tmds_clock_locked"])
        self.assertEqual(res["detected_resolution"]["width"], 1920)

    def test_send_keyboard(self):
        res = self.client.send_keyboard({"action": "press", "key": "Enter"})
        self.assertEqual(res["status"], "ok")
        self.assertIn("leds", res)

    def test_send_mouse(self):
        res = self.client.send_mouse({"mode": "absolute", "action": "click", "x": 100, "y": 200})
        self.assertEqual(res["status"], "ok")

    def test_send_power_and_atx_status(self):
        res = self.client.send_power("off")
        self.assertEqual(res["status"], "ok")
        self.assertEqual(res["power_state"], "off")

        status = self.client.get_atx_status()
        self.assertEqual(status["power_state"], "off")

        # Turn back on
        res_on = self.client.send_power("on")
        self.assertEqual(res_on["power_state"], "on")

    def test_send_reset(self):
        res = self.client.send_reset(500)
        self.assertEqual(res["status"], "ok")

    def test_get_system_status(self):
        res = self.client.get_system_status()
        self.assertEqual(res["device"], "ESP32-P4-Nano-IPKVM")

    def test_client_error_handling(self):
        # 400 Bad Request
        with self.assertRaises(ESPCUAClientError) as ctx:
            self.client._request("POST", "/api/v1/error/400")
        self.assertEqual(ctx.exception.status_code, 400)

        # 500 Internal Server Error
        with self.assertRaises(ESPCUAClientError) as ctx:
            self.client._request("GET", "/api/v1/error/500")
        self.assertEqual(ctx.exception.status_code, 500)

        # Connection error (unreachable port simulation)
        bad_client = ESPCUAClient(host="127.0.0.1", port=65530, timeout=0.5)
        with self.assertRaises(ESPCUAClientError):
            bad_client.capture()


# =============================================================================
# 4. Test ESPCUADriver (CUA-Driver Compatible Primitives)
# =============================================================================
class TestESPCUADriver(MockServerTestCase):
    """Tests high-level methods matching CUA-Driver primitives."""

    def setUp(self):
        super().setUp()
        self.driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

    def test_get_desktop_state(self):
        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name

        try:
            state = self.driver.get_desktop_state(screenshot_out_file=tmp_path)
            self.assertEqual(state["status"], "ok")
            self.assertEqual(state["target"]["kind"], "desktop")
            self.assertEqual(state["dimensions"]["width"], 1920)
            self.assertEqual(state["dimensions"]["height"], 1080)
            self.assertEqual(state["power_state"], "on")
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)

    def test_click_and_double_click(self):
        res = self.driver.click(500, 300, button="left", count=1)
        self.assertEqual(res["status"], "ok")
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "click")
        self.assertEqual(last_req["body"]["x"], 500)
        self.assertEqual(last_req["body"]["y"], 300)

        res_dbl = self.driver.double_click(500, 300)
        self.assertEqual(res_dbl["status"], "ok")
        last_req_dbl = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req_dbl["body"]["action"], "double_click")

    def test_right_click_and_move(self):
        res_r = self.driver.right_click(800, 600)
        self.assertEqual(res_r["status"], "ok")
        last_req_r = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req_r["body"]["button"], "right")

        res_mv = self.driver.move_cursor(100, 150)
        self.assertEqual(res_mv["status"], "ok")
        last_req_mv = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req_mv["body"]["action"], "move")

    def test_drag(self):
        res_drag = self.driver.drag(100, 100, 200, 200, steps=3, delay_ms=1)
        self.assertEqual(res_drag["status"], "ok")
        last_req = MockKVMDispatcher.requests_log[-1]["body"]
        self.assertEqual(last_req.get("action"), "drag")
        self.assertEqual(last_req.get("x"), 100)
        self.assertEqual(last_req.get("y"), 100)
        self.assertEqual(last_req.get("x2"), 200)
        self.assertEqual(last_req.get("y2"), 200)
        self.assertEqual(last_req.get("steps"), 3)

    def test_scroll(self):
        res = self.driver.scroll(-5, x=400, y=300)
        self.assertEqual(res["status"], "ok")
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "scroll")
        self.assertEqual(last_req["body"]["wheel"], -5)

    def test_keyboard_actions(self):
        # type_text
        res_type = self.driver.type_text("ls -la\n", delay_ms=5)
        self.assertEqual(res_type["status"], "ok")
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["text"], "ls -la\n")

        # press_key
        res_press = self.driver.press_key("F2")
        self.assertEqual(res_press["status"], "ok")
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["key"], "F2")

        # hotkey
        res_hotkey = self.driver.hotkey(["ctrl", "alt", "del"])
        self.assertEqual(res_hotkey["status"], "ok")
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["keys"], ["ctrl", "alt", "del"])

    def test_power_primitives(self):
        res_on = self.driver.power("on")
        self.assertEqual(res_on["power_state"], "on")

        res_off = self.driver.power("off")
        self.assertEqual(res_off["power_state"], "off")

        res_status = self.driver.power("status")
        self.assertEqual(res_status["power_state"], "off")

        res_reset = self.driver.power("reset")
        self.assertEqual(res_reset["status"], "ok")

        with self.assertRaises(ValueError):
            self.driver.power("invalid_action")

    def test_run_steps_batch(self):
        steps = [
            {"tool": "move_cursor", "args": {"x": 100, "y": 200}},
            {"tool": "click", "args": {"x": 100, "y": 200}},
            {"tool": "type_text", "args": {"text": "echo hello\n"}},
            {"tool": "hotkey", "args": {"keys": ["ctrl", "c"]}},
            {"tool": "scroll", "args": {"delta": 2}},
        ]
        result = self.driver.run_steps(steps, delay_ms=1)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["total_steps"], 5)
        self.assertTrue(all(s["ok"] for s in result["steps"]))

    def test_run_steps_fail_fast_and_observe(self):
        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name
        try:
            steps = [
                {"tool": "click", "args": {"x": 10, "y": 20}},
                {"tool": "nonexistent_tool", "args": {}},
                {"tool": "click", "args": {"x": 30, "y": 40}},
            ]
            res = self.driver.run_steps(
                steps,
                delay_ms=1,
                observe={"screenshot_out_file": tmp_path, "settle_ms": 0},
            )
            self.assertEqual(res["status"], "error")
            self.assertEqual(res["failed_step"], 1)
            self.assertEqual(len(res["steps"]), 2)
            self.assertIn("observation", res)
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)

    def test_dims_cache_across_cli_invocations(self):
        test_host = "192.168.99.99"
        cache_probe = ESPCUADriver(host=test_host, port=80)
        cache_file = cache_probe._dims_cache_path()
        if os.path.exists(cache_file):
            os.remove(cache_file)

        orig_handle = MockKVMDispatcher.handle_request

        def handle_720p(req, timeout=5.0):
            resp = orig_handle(req, timeout)
            if req.selector.startswith("/api/v1/capture"):
                resp.headers["X-Video-Width"] = "1280"
                resp.headers["X-Video-Height"] = "720"
            return resp

        try:
            with patch("urllib.request.urlopen", side_effect=handle_720p):
                with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
                    tmp_path = tmp.name
                try:
                    cli.main(["--host", test_host, "screenshot", "-o", tmp_path])
                finally:
                    if os.path.exists(tmp_path):
                        os.remove(tmp_path)

            driver2 = ESPCUADriver(host=test_host, port=80, auto_sync_dims=True)
            self.assertEqual((driver2.screen_width, driver2.screen_height), (1280, 720))
        finally:
            if os.path.exists(cache_file):
                os.remove(cache_file)


# =============================================================================
# 5. Test CLI Subcommands
# =============================================================================
class TestCLI(MockServerTestCase):
    """Tests the command-line interface execution and argument parsing."""

    def test_cli_click(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "click", "500", "400"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "click")

    def test_cli_type(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "type", "reboot"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["text"], "reboot")

    def test_cli_hotkey(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "hotkey", "ctrl", "alt", "delete"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["keys"], ["ctrl", "alt", "delete"])

    def test_cli_power(self):
        cli.main(["--host", "127.0.0.1", "--port", "80", "--allow-power-control", "power", "cycle"])
        last_req = MockKVMDispatcher.requests_log[-1]
        self.assertEqual(last_req["body"]["action"], "cycle")

    def test_cli_screenshot(self):
        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name

        try:
            cli.main(["--host", "127.0.0.1", "--port", "80", "screenshot", "-o", tmp_path])
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)

    def test_cli_run_steps(self):
        batch = json.dumps([
            {"tool": "click", "args": {"x": 50, "y": 50}},
            {"tool": "press_key", "args": {"key": "Enter"}}
        ])
        cli.main(["--host", "127.0.0.1", "--port", "80", "run-steps", batch])
        self.assertEqual(len(MockKVMDispatcher.requests_log), 2)

    def test_cli_edid_and_run_steps_alias(self):
        cli.main(["edid", "720p", "--host", "127.0.0.1", "--no-wait"])
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/video/config")
        self.assertTrue(MockKVMDispatcher.requests_log[-1]["url"].startswith("http://127.0.0.1:80/"))
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["edid_profile"], "720p")

        cli.main(["--host", "192.168.6.200", "hotplug"])
        self.assertTrue(MockKVMDispatcher.requests_log[-1]["url"].startswith("http://192.168.6.200:80/"))

        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            tmp_path = tmp.name
        try:
            payload = json.dumps({
                "steps": [
                    {"tool": "move", "args": {"x": 100, "y": 200}},
                    {"tool": "click", "args": {"x": 100, "y": 200}},
                ],
                "observe": {"screenshot_out_file": tmp_path, "settle_ms": 0},
            })
            cli.main(["--host", "127.0.0.1", "run_steps", payload])
            self.assertTrue(os.path.exists(tmp_path))
            self.assertEqual(os.path.getsize(tmp_path), len(MOCK_JPEG))
        finally:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)


# =============================================================================
# 6. Real-World Application Workloads (Tier 4)
# =============================================================================
class TestRealWorldWorkloads(MockServerTestCase):
    """Tier 4 end-to-end integration scenarios simulating LLM agents controlling bare-metal PCs."""

    def setUp(self):
        super().setUp()
        self.driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

    def test_scenario_1_cold_boot_and_bios(self):
        """Scenario 1: Motherboard Cold Boot & BIOS Setup.

        Flow: Check initial status (off) -> Power on -> Wait TMDS lock -> Inject F2 to enter BIOS.
        """
        MockKVMDispatcher.power_state = "off"
        # 1. Read power status
        stat = self.driver.power("status")
        self.assertEqual(stat["power_state"], "off")

        # 2. Power on
        pw_res = self.driver.power("on")
        self.assertEqual(pw_res["power_state"], "on")

        # 3. Capture screen to confirm display output
        desktop = self.driver.get_desktop_state()
        self.assertEqual(desktop["dimensions"]["width"], 1920)

        # 4. Repeatedly press F2 to enter BIOS setup
        for _ in range(3):
            res = self.driver.press_key("F2")
            self.assertEqual(res["status"], "ok")

    def test_scenario_2_automated_login(self):
        """Scenario 2: Automated OS Desktop Login.

        Flow: Capture login screen -> Click user password box -> Type credentials -> Press Enter.
        """
        # 1. Capture screen
        state = self.driver.get_desktop_state()
        self.assertEqual(state["status"], "ok")

        # 2. Click password field at center of screen (960, 600)
        click_res = self.driver.click(960, 600, button="left")
        self.assertEqual(click_res["status"], "ok")

        # 3. Type user password
        type_res = self.driver.type_text("SecretPassword123!\n")
        self.assertEqual(type_res["status"], "ok")

    def test_scenario_3_force_shutdown_and_recovery(self):
        """Scenario 3: Emergency Force Shutdown & Recovery.

        Flow: Target machine frozen -> Long power button hold (5s) -> Verify off -> Power on.
        """
        # 1. Force shutdown
        hold_res = self.driver.power("hold")
        self.assertEqual(hold_res["power_state"], "off")

        # 2. Verify state is off
        status_off = self.driver.power("status")
        self.assertEqual(status_off["power_state"], "off")

        # 3. Power back on
        on_res = self.driver.power("on")
        self.assertEqual(on_res["power_state"], "on")

    def test_scenario_4_batch_agent_execution(self):
        """Scenario 4: Batch Action Sequence via run_steps.

        Flow: Multi-step automation script executed in single batch call.
        """
        batch_script = [
            {"tool": "get_desktop_state", "args": {}},
            {"tool": "move_cursor", "args": {"x": 200, "y": 150}},
            {"tool": "click", "args": {"x": 200, "y": 150, "button": "left"}},
            {"tool": "type_text", "args": {"text": "sudo apt update\n"}},
            {"tool": "hotkey", "args": {"keys": ["ctrl", "c"]}},
        ]
        result = self.driver.run_steps(batch_script, delay_ms=1)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(len(result["steps"]), 5)


class TestFirmwareEDIDIntegrity(unittest.TestCase):
    """Verifies that the firmware default EDID table adheres to VESA EDID checksum standards."""

    def test_default_edid_checksum_and_length(self):
        c790_path = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "components", "c790_hdmi", "c790.c")
        )
        self.assertTrue(os.path.exists(c790_path), f"c790.c not found at {c790_path}")
        with open(c790_path, "r", encoding="utf-8") as f:
            content = f.read()

        match = re.search(r"s_default_edid\[128\]\s*=\s*\{([^}]+)\};", content, re.DOTALL)
        self.assertIsNotNone(match, "s_default_edid[128] array declaration not found in c790.c")

        lines = [line.split("//")[0] for line in match.group(1).splitlines()]
        raw_bytes = [x.strip() for x in " ".join(lines).split(",") if x.strip()]
        edid_bytes = [int(x, 16) for x in raw_bytes]

        self.assertEqual(len(edid_bytes), 128, f"Expected 128 bytes, got {len(edid_bytes)}")
        self.assertEqual(edid_bytes[127], 0xAC, f"Expected checksum 0xAC, got 0x{edid_bytes[127]:02X}")
        self.assertEqual(sum(edid_bytes) % 256, 0, f"VESA EDID checksum failed: sum mod 256 is {sum(edid_bytes) % 256}")

    def test_c790_program_edid_runtime_validation(self):
        c790_path = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "components", "c790_hdmi", "c790.c")
        )
        with open(c790_path, "r", encoding="utf-8") as f:
            content = f.read()

        self.assertIn("c790_program_edid", content)
        self.assertIn("csum != 0", content, "Runtime checksum validation missing in c790_program_edid")
        self.assertIn("EDID base block checksum invalid", content)

    def test_all_edid_profiles_checksum_and_unique_identities(self):
        c790_path = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "components", "c790_hdmi", "c790.c")
        )
        with open(c790_path, "r", encoding="utf-8") as f:
            content = f.read()

        identities = set()
        for sym in ("s_edid_720p", "s_edid_1080p30", "s_edid_1080p50", "s_edid_1024x768"):
            m = re.search(rf"{sym}\[256\]\s*=\s*\{{([^}}]+)\}};", content, re.DOTALL)
            self.assertIsNotNone(m, f"{sym}[256] not found in c790.c")
            b = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1))]
            self.assertEqual(len(b), 256, f"{sym} length {len(b)} != 256")
            self.assertEqual(sum(b[:128]) % 256, 0, f"{sym} base checksum invalid")
            self.assertEqual(sum(b[128:]) % 256, 0, f"{sym} CEA checksum invalid")

            prod_id = b[10] | (b[11] << 8)
            serial_id = b[12] | (b[13] << 8) | (b[14] << 16) | (b[15] << 24)
            mon_name = None
            for off in (54, 72, 90, 108):
                if b[off] == 0 and b[off + 1] == 0 and b[off + 3] == 0xFC:
                    mon_name = bytes(b[off + 5:off + 18]).decode("ascii", errors="ignore").strip()
            self.assertIsNotNone(mon_name, f"{sym} missing 0xFC monitor name descriptor")
            identities.add((prod_id, serial_id, mon_name))
            if sym != "s_edid_1024x768":
                self.assertEqual(b[36] & 0x08, 0, f"{sym} must not advertise 1024x768 in Established Timings II")

        self.assertEqual(len(identities), 4, "All 4 EDID profiles must have distinct (prod, serial, name)")

    def test_firmware_concurrency_and_bounds_remediation(self):
        """Validates that DMA bounds, triple-buffering, HID mutex, HTTP TCP loop, and ATX filter are in place."""
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

        # 1. MIPI-CSI pipeline
        mipi_c = os.path.join(repo_root, "components", "mipi_csi_stream", "mipi_csi_stream.c")
        with open(mipi_c, "r", encoding="utf-8") as f:
            mipi_text = f.read()
        self.assertIn("MAX_RAW_BUFFER_SIZE", mipi_text)
        self.assertIn("raw_dma_capacity", mipi_text)
        self.assertIn("NUM_JPEG_BUFFERS 3", mipi_text)
        self.assertIn("cam_mutex", mipi_text)
        self.assertIn("jpeg_ref_counts", mipi_text)
        self.assertIn("mipi_csi_stream_capture_snapshot", mipi_text)
        self.assertIn("mipi_csi_stream_release_snapshot", mipi_text)
        self.assertIn("snapshot_jpeg_buf", mipi_text)
        self.assertIn("snapshot_in_progress", mipi_text)
        self.assertIn("jpeg_qualities", mipi_text)

        # 2. USB HID
        hid_c = os.path.join(repo_root, "components", "usb_hid", "usb_hid.c")
        with open(hid_c, "r", encoding="utf-8") as f:
            hid_text = f.read()
        self.assertIn("keyboard_press_unlocked", hid_text)
        self.assertIn("usb_hid_mouse_drag", hid_text)
        self.assertIn("usb_hid_wait_led_change", hid_text)
        self.assertIn("DCD_EVENT_UNPLUGGED", hid_text)
        self.assertIn("usb_notify_host_unplugged", hid_text)
        self.assertIn("usb_hid_set_host_video_present", hid_text)
        self.assertIn("HID_REPORT_TYPE_OUTPUT", hid_text)
        self.assertIn(".bcdUSB", hid_text)
        self.assertIn("tud_hid_report_complete_cb", hid_text)
        self.assertIn("HID_CMD_LIVENESS_PROBE", hid_text)
        self.assertIn("HID_CMD_LOG_EVENT", hid_text)
        self.assertIn("s_watchdog_defer_count", hid_text)
        self.assertIn("doepctl0_reg", hid_text)
        self.assertIn("tinyusb_driver_uninstall", hid_text)
        self.assertNotIn("usbtrdtim = 9", hid_text)
        self.assertIn("s_hid_driver_alive", hid_text)
        self.assertIn("tud_dwc2_setup_dma_error_cb", hid_text)
        self.assertIn("s_unarmed_susp_ticks", hid_text)
        self.assertIn("s_remote_wakeup_en", hid_text)
        self.assertIn("usb_watchdog_next_delay_us", hid_text)
        self.assertNotIn("leaving watchdog dormant", hid_text)
        self.assertNotIn("dcd_edpt_close_all", hid_text)
        ev_cb_body = hid_text.split("static void usb_hid_event_cb(", 1)[1].split("uint8_t const *tud_hid_descriptor_report_cb(", 1)[0]
        set_rep_body = hid_text.split("void tud_hid_set_report_cb(", 1)[1].split("void tud_hid_report_complete_cb(", 1)[0]
        dma_err_cb_body = hid_text.split("void tud_dwc2_setup_dma_error_cb(", 1)[1].split("static esp_err_t usb_install_tinyusb_fs(", 1)[0]
        self.assertNotIn("ESP_LOG", ev_cb_body)
        self.assertNotIn("ESP_LOG", set_rep_body)
        self.assertNotIn("ESP_LOG", dma_err_cb_body)
        self.assertEqual(hid_text.count("xSemaphoreTake(s_hid_mutex"), 5)

        sdk_defaults = os.path.join(repo_root, "sdkconfig.defaults")
        with open(sdk_defaults, "r", encoding="utf-8") as f:
            sdk_defaults_text = f.read()
        self.assertIn("CONFIG_TINYUSB_MODE_DMA=y", sdk_defaults_text)
        self.assertNotIn("CONFIG_TINYUSB_MODE_SLAVE=y", sdk_defaults_text)

        # 3. KVM Network
        kvm_c = os.path.join(repo_root, "components", "kvm_network", "kvm_network.c")
        with open(kvm_c, "r", encoding="utf-8") as f:
            kvm_text = f.read()
        self.assertIn("while (total_received < total_len)", kvm_text)
        self.assertIn("mipi_csi_stream_release_frame", kvm_text)
        self.assertIn("mipi_csi_stream_capture_snapshot", kvm_text)
        self.assertIn("mipi_csi_stream_release_snapshot", kvm_text)
        self.assertIn('"X-JPEG-Quality"', kvm_text)
        self.assertIn('httpd_query_key_value(query, "quality"', kvm_text)
        self.assertIn('"drag"', kvm_text)
        self.assertIn("if (x < 0) x = 0;", kvm_text)
        self.assertIn("else if (x > screen_w) x = screen_w;", kvm_text)

        # 4. ATX Control
        atx_c = os.path.join(repo_root, "components", "atx_control", "atx_control.c")
        with open(atx_c, "r", encoding="utf-8") as f:
            atx_text = f.read()
        self.assertIn("SAMPLE_WINDOW_SIZE 100", atx_text)
        self.assertIn("transitions >= 4 && transitions <= 16", atx_text)
        self.assertIn("ATX_STATE_DISCONNECTED", atx_text)

    def test_atx_s3_sleep_detector_simulation(self):
        """Simulates ATX S3 sleep detector state machine across 1Hz, 2Hz, step-edge, and steady states."""
        window_size = 100
        samples = [0] * window_size
        sample_idx = 0

        def step(pwr_raw: bool) -> str:
            nonlocal sample_idx
            samples[sample_idx] = 1 if pwr_raw else 0
            sample_idx = (sample_idx + 1) % window_size

            high_count = sum(samples)
            transitions = sum(
                1 for i in range(window_size) if samples[i] != samples[(i + 1) % window_size]
            )

            if (
                transitions >= 4
                and transitions <= 16
                and high_count >= (window_size * 0.2)
                and high_count <= (window_size * 0.8)
            ):
                return "sleep"
            elif high_count > (window_size * 0.8):
                return "on"
            else:
                return "off"

        # 1. Steady OFF (all 0s)
        for _ in range(window_size):
            state = step(False)
        self.assertEqual(state, "off")

        # 2. Cold Boot Step-Edge (0 -> 1): must smoothly transition off -> on without transient sleep
        for _ in range(window_size):
            step(False)
        observed_states = []
        for _ in range(window_size * 2):
            st = step(True)
            observed_states.append(st)
        self.assertNotIn("sleep", observed_states, "Cold boot step-edge must never trigger false sleep")
        self.assertEqual(observed_states[-1], "on", "Cold boot step-edge must settle in 'on'")

        # 3. Standard ACPI S3 Sleep (1 Hz square wave: 500ms ON / 500ms OFF = 25 samples ON / 25 samples OFF)
        for i in range(window_size * 3):
            pwr_level = (i % 50) < 25
            state = step(pwr_level)
        self.assertEqual(state, "sleep", "1Hz square wave (ACPI S3 sleep) must report 'sleep'")

        # 4. Fast Sleep Blinking (2 Hz square wave: 250ms ON / 250ms OFF = 12 samples ON / 13 samples OFF)
        for i in range(window_size * 3):
            pwr_level = (i % 25) < 12
            state = step(pwr_level)
        self.assertEqual(state, "sleep", "2Hz square wave must report 'sleep'")

    def test_firmware_mouse_coordinate_clamping(self):
        """Validates that firmware coordinate clamping strictly handles negative, zero, boundary, and overflow coords."""
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        kvm_c = os.path.join(repo_root, "components", "kvm_network", "kvm_network.c")
        self.assertTrue(os.path.exists(kvm_c), f"kvm_network.c not found at {kvm_c}")
        with open(kvm_c, "r", encoding="utf-8") as f:
            kvm_text = f.read()

        # Static code assertions verifying pre-scaling clamping exists in kvm_network.c
        self.assertIn("if (x < 0) x = 0;", kvm_text)
        self.assertIn("else if (x > screen_w) x = screen_w;", kvm_text)
        self.assertIn("if (y < 0) y = 0;", kvm_text)
        self.assertIn("else if (y > screen_h) y = screen_h;", kvm_text)

        self.assertIn("if (x2 < 0) x2 = 0;", kvm_text)
        self.assertIn("else if (x2 > screen_w) x2 = screen_w;", kvm_text)
        self.assertIn("if (y2 < 0) y2 = 0;", kvm_text)
        self.assertIn("else if (y2 > screen_h) y2 = screen_h;", kvm_text)

        # Firmware normalization simulation adhering to C integer semantics and bit widths
        def firmware_normalize(x, y, sw=1920, sh=1080):
            # Clamping logic from firmware
            if x < 0:
                x = 0
            elif x > sw:
                x = sw
            if y < 0:
                y = 0
            elif y > sh:
                y = sh

            # Emulate uint64_t multiplication and uint16_t conversion
            mask64 = 0xFFFFFFFFFFFFFFFF
            abs_x = (((x & mask64) * 32767) // sw) & 0xFFFF
            abs_y = (((y & mask64) * 32767) // sh) & 0xFFFF
            if abs_x > 32767:
                abs_x = 32767
            if abs_y > 32767:
                abs_y = 32767
            return abs_x, abs_y

        # Negative coordinates: must clamp strictly to 0 without wrap-around
        self.assertEqual(firmware_normalize(-1, -100), (0, 0))
        self.assertEqual(firmware_normalize(-1, -1), (0, 0))
        self.assertEqual(firmware_normalize(-50, -50), (0, 0))
        self.assertEqual(firmware_normalize(-100, -100), (0, 0))
        self.assertEqual(firmware_normalize(-1920, -1080), (0, 0))

        # Origin / Zero coordinates
        self.assertEqual(firmware_normalize(0, 0), (0, 0))

        # Boundary coordinates
        self.assertEqual(firmware_normalize(1920, 1080), (32767, 32767))
        self.assertEqual(firmware_normalize(1919, 1079), (32749, 32736))

        # Out-of-bounds coordinates: must clamp strictly to 32767 without wrap-around
        self.assertEqual(firmware_normalize(2500, 1500), (32767, 32767))
        self.assertEqual(firmware_normalize(3840, 2160), (32767, 32767))
        self.assertEqual(firmware_normalize(5000, 3000), (32767, 32767))
        self.assertEqual(firmware_normalize(5000, 100000), (32767, 32767))
        self.assertEqual(firmware_normalize(100000, 5000), (32767, 32767))
        self.assertEqual(firmware_normalize(65535, 65535), (32767, 32767))
        self.assertEqual(firmware_normalize(100000, 100000), (32767, 32767))


class TestWebUIAndLogs(MockServerTestCase):
    """Tests Web KVM Management Console (GET /) and incremental firmware logs (GET /api/v1/logs)."""

    def setUp(self):
        super().setUp()
        self.client = ESPCUAClient(host="127.0.0.1", port=80, timeout=2.0)

    def test_root_webui_endpoint(self):
        body, headers, status = self.client._request("GET", "/")
        self.assertEqual(status, 200)
        self.assertIn("text/html", headers.get("Content-Type", ""))
        html_text = body.decode("utf-8")
        self.assertIn("<!doctype html>", html_text.lower())
        self.assertIn("/api/v1", html_text)
        self.assertIn("/stream", html_text)

        webui_path = os.path.abspath(
            os.path.join(
                os.path.dirname(__file__),
                "..",
                "..",
                "components",
                "kvm_network",
                "webui",
                "index.html",
            )
        )
        if os.path.exists(webui_path) and os.path.getsize(webui_path) > 0:
            with open(webui_path, "rb") as f:
                disk_bytes = f.read()
            self.assertEqual(body, disk_bytes)
            for endpoint_part in (
                "/stream",
                "/hid/mouse",
                "/hid/keyboard",
                "/atx/power",
                "/logs",
            ):
                self.assertIn(endpoint_part, html_text)
            self.assertIn("if (!pt.inside) return;", html_text)
            self.assertIn("disconnected", html_text)
            self.assertIn("shouldToggleOff", html_text)
            self.assertIn("未连接 (N/C)", html_text)

    def test_atx_disconnected_status_propagation(self):
        MockKVMDispatcher.power_state = "disconnected"
        driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

        p_stat = driver.power("status")
        self.assertEqual(p_stat["power_state"], "disconnected")
        self.assertFalse(p_stat["connected"])

        state = driver.get_desktop_state()
        self.assertEqual(state["power_state"], "disconnected")
        self.assertFalse(state["atx_connected"])

    def test_get_logs_full_and_incremental(self):
        # 1. Fetch all logs from seq 0
        res0 = self.client.get_logs(since=0)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/logs?since=0")
        self.assertEqual(res0["status"], "ok")
        self.assertEqual(res0["next_seq"], 3)
        self.assertEqual(res0["dropped"], 0)
        self.assertEqual(len(res0["logs"]), 3)
        self.assertEqual([entry["seq"] for entry in res0["logs"]], [1, 2, 3])

        # 2. Fetch incremental logs after seq 2
        res2 = self.client.get_logs(since=2)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/logs?since=2")
        self.assertEqual(res2["status"], "ok")
        self.assertEqual(res2["next_seq"], 3)
        self.assertEqual(res2["dropped"], 0)
        self.assertEqual(len(res2["logs"]), 1)
        self.assertEqual(res2["logs"][0]["seq"], 3)
        self.assertIn("KVM_NET", res2["logs"][0]["line"])

        # 3. Caught-up poll returns empty list and preserves next_seq
        res3 = self.client.get_logs(since=3)
        self.assertEqual(res3["status"], "ok")
        self.assertEqual(res3["next_seq"], 3)
        self.assertEqual(res3["logs"], [])

        # 4. Negative 'since' clamps cleanly to 0
        res_neg = self.client.get_logs(since=-5)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/logs?since=0")
        self.assertEqual(len(res_neg["logs"]), 3)

    def test_skill_portability_and_launcher(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        skill_dir = os.path.join(repo_root, "espcua-driver", "skills", "espcua-driver")
        if not os.path.isdir(skill_dir):
            self.skipTest("espcua-driver submodule is not initialized")
        for rel_path in ("SKILL.md", os.path.join("references", "WORKFLOW.md")):
            fpath = os.path.join(skill_dir, rel_path)
            self.assertTrue(os.path.exists(fpath), f"Missing skill file: {fpath}")
            with open(fpath, "r", encoding="utf-8") as f:
                text = f.read()
            self.assertNotIn("/Users/", text, f"Hardcoded home path found in {rel_path}")
            self.assertNotIn(".venv/bin", text, f"Hardcoded .venv path found in {rel_path}")

        launcher_path = os.path.join(skill_dir, "scripts", "espcua-driver")
        self.assertTrue(os.path.exists(launcher_path), f"Missing launcher: {launcher_path}")
        proc = subprocess.run(
            [sys.executable, launcher_path, "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("run-steps", proc.stdout)

    def test_cli_update_without_git_returns_nonzero(self):
        with patch("espcua.cli._find_git_repo", return_value=None), patch(
            "espcua.cli._detect_isolated_tool_env", return_value=None
        ):
            rc = cli.main(["update"])
        self.assertEqual(rc, 1)


class TestSDKAuditRegressions(MockServerTestCase):
    """Regression tests covering Python 3.8+ annotations, client errors, CLI exit codes, and adapter edge cases."""

    def setUp(self):
        super().setUp()
        self.driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0)

    def test_python38_future_annotations_and_setup_packaging(self):
        host_dir = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
        pkg_dir = os.path.join(host_dir, "espcua")
        for fname in ("__init__.py", "client.py", "adapter.py", "cli.py", "keymap.py"):
            fpath = os.path.join(pkg_dir, fname)
            with open(fpath, "r", encoding="utf-8") as f:
                tree = ast.parse(f.read(), filename=fpath)
            has_future = any(
                isinstance(n, ast.ImportFrom)
                and n.module == "__future__"
                and any(alias.name == "annotations" for alias in n.names)
                for n in tree.body
            )
            self.assertTrue(has_future, f"{fname} missing 'from __future__ import annotations' for Python 3.8+")

        setup_path = os.path.join(host_dir, "setup.py")
        with open(setup_path, "r", encoding="utf-8") as f:
            setup_src = f.read()
        self.assertIn('find_packages(include=["espcua*"])', setup_src)

    def test_client_timeout_disconnect_json_and_url_normalization(self):
        c_url = ESPCUAClient(host="http://192.168.1.250:8080/", port=80, timeout=5.0)
        self.assertEqual(c_url.host, "192.168.1.250")
        self.assertEqual(c_url.port, 8080)
        self.assertEqual(c_url.base_url, "http://192.168.1.250:8080")

        c_v6 = ESPCUAClient(host="::1", port=8080, timeout=5.0)
        self.assertEqual(c_v6.base_url, "http://[::1]:8080")

        # Socket read timeout after TCP connect must raise ESPCUAClientError
        with patch("urllib.request.urlopen", side_effect=socket.timeout("timed out")):
            with self.assertRaises(ESPCUAClientError) as ctx_to:
                c_url.get_system_status()
            self.assertIn("timed out", str(ctx_to.exception))

        # Remote disconnect must raise ESPCUAClientError
        with patch(
            "urllib.request.urlopen",
            side_effect=http.client.RemoteDisconnected("Remote end closed connection"),
        ):
            with self.assertRaises(ESPCUAClientError) as ctx_disc:
                c_url.get_system_status()
            self.assertIn("Transport error", str(ctx_disc.exception))

        # Malformed JSON and non-object JSON must raise ESPCUAClientError
        with patch(
            "urllib.request.urlopen",
            return_value=MockHTTPResponse(b"not-json", {"Content-Type": "application/json"}, 200),
        ):
            with self.assertRaises(ESPCUAClientError):
                c_url.get_system_status()

        with patch(
            "urllib.request.urlopen",
            return_value=MockHTTPResponse(b"[1, 2, 3]", {"Content-Type": "application/json"}, 200),
        ):
            with self.assertRaises(ESPCUAClientError):
                c_url.get_system_status()

        # Slow firmware endpoints scale timeout above 5.0s default while keeping sub-5s test timeouts intact
        observed_timeouts: list[float] = []

        def record_timeout(req, timeout=5.0):
            observed_timeouts.append(timeout)
            return MockKVMDispatcher.handle_request(req, timeout=timeout)

        with patch("urllib.request.urlopen", side_effect=record_timeout):
            c_default = ESPCUAClient(host="127.0.0.1", port=80, timeout=5.0)
            c_default.send_power("hold")
            self.assertGreaterEqual(observed_timeouts[-1], 8.0)
            c_default.send_power("cycle")
            self.assertGreaterEqual(observed_timeouts[-1], 12.0)
            c_default.send_keyboard({"action": "type", "text": "x" * 220, "delay_ms": 10})
            self.assertGreater(observed_timeouts[-1], 8.0)

            c_fast = ESPCUAClient(host="127.0.0.1", port=80, timeout=0.5)
            c_fast.send_power("cycle")
            self.assertEqual(observed_timeouts[-1], 0.5)

    def test_cli_run_steps_nonzero_exit_and_env_validation(self):
        ok_steps = json.dumps([{"tool": "click", "args": {"x": 10, "y": 20}}])
        rc_ok = cli.main(["--host", "127.0.0.1", "run-steps", ok_steps, "--delay-ms", "0"])
        self.assertEqual(rc_ok, 0)

        bad_steps = json.dumps([
            {"tool": "click", "args": {"x": 10, "y": 20}},
            {"tool": "unknown_step_tool", "args": {}},
        ])
        out_buf = io.StringIO()
        with patch("sys.stdout", out_buf):
            rc_err = cli.main(["--host", "127.0.0.1", "run-steps", bad_steps, "--delay-ms", "0"])
        self.assertEqual(rc_err, 1)
        parsed_out = json.loads(out_buf.getvalue())
        self.assertEqual(parsed_out["status"], "error")
        self.assertEqual(parsed_out["failed_step"], 1)

        # Partial --screen-width without --screen-height must return 1
        err_buf = io.StringIO()
        with patch("sys.stderr", err_buf):
            rc_dim = cli.main(["--host", "127.0.0.1", "--screen-width", "1280", "click", "10", "20"])
        self.assertEqual(rc_dim, 1)
        self.assertIn("--screen-width and --screen-height", err_buf.getvalue())

        # Empty ESPCUA_HOST / ESPCUA_PORT env vars must not crash CLI startup
        with patch.dict(os.environ, {"ESPCUA_HOST": "", "ESPCUA_PORT": ""}, clear=False):
            rc_env = cli.main(["--host", "127.0.0.1", "click", "10", "20"])
        self.assertEqual(rc_env, 0)

        # Username containing 'uv' must not falsely trigger uv tool upgrade
        self.assertIsNone(cli._detect_isolated_tool_env("/Users/yuvraj/.pyenv/versions/3.12/bin/python3"))
        self.assertEqual(
            cli._detect_isolated_tool_env("/Users/alice/.local/share/uv/tools/espcua/bin/python"),
            "uv",
        )
        self.assertEqual(
            cli._detect_isolated_tool_env("/home/alice/.local/pipx/venvs/espcua/bin/python"),
            "pipx",
        )

    def test_run_steps_observe_exception_preserves_completed_steps(self):
        with patch.object(self.driver, "get_desktop_state", side_effect=ESPCUAClientError("HTTP 500 capture failed")):
            res = self.driver.run_steps(
                [
                    {"tool": "click", "args": {"x": 100, "y": 100}},
                    {"tool": "press_key", "args": {"key": "Enter"}},
                ],
                delay_ms=0,
                observe=True,
                settle_ms=0,
            )
        self.assertEqual(res["status"], "error")
        self.assertNotIn("failed_step", res)
        self.assertEqual(len(res["steps"]), 2)
        self.assertTrue(all(s["ok"] for s in res["steps"]))
        self.assertEqual(res["observation"]["status"], "error")
        self.assertIn("HTTP 500", res["observation"]["error"])

        # Step failure + observation failure preserves both failed_step and partial steps
        with patch.object(self.driver, "get_desktop_state", side_effect=ESPCUAClientError("Connection lost")):
            res2 = self.driver.run_steps(
                [
                    {"tool": "click", "args": {"x": 10, "y": 10}},
                    {"tool": "bad_tool", "args": {}},
                    {"tool": "click", "args": {"x": 20, "y": 20}},
                ],
                delay_ms=0,
                observe="/tmp/nonexistent_dir/obs.jpg",
                settle_ms=0,
            )
        self.assertEqual(res2["status"], "error")
        self.assertEqual(res2["failed_step"], 1)
        self.assertEqual(len(res2["steps"]), 2)
        self.assertTrue(res2["steps"][0]["ok"])
        self.assertFalse(res2["steps"][1]["ok"])
        self.assertEqual(res2["observation"]["status"], "error")

    def test_ensure_dims_retries_until_valid_resolution(self):
        drv = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0, auto_sync_dims=True)
        calls = {"n": 0}

        def flaky_video_status():
            calls["n"] += 1
            if calls["n"] == 1:
                raise ESPCUAClientError("Temporary network glitch")
            if calls["n"] == 2:
                return {"video_sync_locked": False, "detected_resolution": {"width": 0, "height": 0}}
            return {"video_sync_locked": True, "detected_resolution": {"width": 1280, "height": 720}}

        with patch.object(drv.client, "get_video_status", side_effect=flaky_video_status):
            drv.click(100, 100)
            self.assertFalse(drv._dims_synced)
            self.assertEqual((drv.screen_width, drv.screen_height), (1920, 1080))

            drv.click(100, 100)
            self.assertFalse(drv._dims_synced)
            self.assertEqual((drv.screen_width, drv.screen_height), (1920, 1080))

            drv.click(100, 100)
            self.assertTrue(drv._dims_synced)
            self.assertEqual((drv.screen_width, drv.screen_height), (1280, 720))
            self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["screen_width"], 1280)
            self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["screen_height"], 720)

            # Subsequent click does not re-query video_status once synced
            drv.click(200, 200)
            self.assertEqual(calls["n"], 3)

    def test_scroll_inplace_relative_and_clamping(self):
        # Scroll without coordinates uses relative mode (never warps cursor to 0,0)
        self.driver.scroll(-5)
        body_rel = MockKVMDispatcher.requests_log[-1]["body"]
        self.assertEqual(body_rel["mode"], "relative")
        self.assertEqual(body_rel["action"], "scroll")
        self.assertEqual(body_rel["wheel"], -5)
        self.assertNotIn("x", body_rel)

        # Clamping out-of-range deltas to [-127, 127]
        self.driver.scroll(500)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["wheel"], 127)

        self.driver.scroll(-500, x=640, y=360)
        body_abs = MockKVMDispatcher.requests_log[-1]["body"]
        self.assertEqual(body_abs["mode"], "absolute")
        self.assertEqual(body_abs["x"], 640)
        self.assertEqual(body_abs["y"], 360)
        self.assertEqual(body_abs["wheel"], -127)

        with self.assertRaises(ValueError):
            self.driver.scroll(-3, x=100)

    def test_hotkey_and_press_key_aliases_punctuation_and_f13_f24(self):
        # CUA / Playwright aliases normalize to firmware-native hotkey strings
        self.driver.hotkey(["super", "option", "ArrowDown"])
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "hotkey", "keys": ["win", "alt", "down"]},
        )

        # '+'-joined chord string expands cleanly
        self.driver.hotkey(["ctrl+alt+delete"])
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "hotkey", "keys": ["ctrl", "alt", "delete"]},
        )

        # Punctuation '+' hotkey ('ctrl++' / ['ctrl', '+']) translates via keymap to atomic numeric press
        self.driver.hotkey(["ctrl++"])
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "press", "key": 0x2E, "modifiers": ["ctrl", "shift"], "hold_ms": 100},
        )

        self.driver.hotkey(["ctrl", "-"])
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "press", "key": 0x2D, "modifiers": ["ctrl"], "hold_ms": 100},
        )

        # F13-F24 and keypad keys translate via keymap
        self.driver.hotkey(["ctrl", "F13"])
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "press", "key": 0x68, "modifiers": ["ctrl"], "hold_ms": 100},
        )

        self.driver.press_key("kp_plus")
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "press", "key": 0x57},
        )

        self.driver.press_key("ArrowUp", modifiers=["super"])
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "press", "key": "up", "modifiers": ["gui"]},
        )

        # Right-hand modifier + multi-key F14+F15 uses raw report + guaranteed up release
        self.driver.hotkey(["rctrl", "F14", "F15"])
        self.assertEqual(MockKVMDispatcher.requests_log[-2]["body"]["action"], "raw")
        self.assertEqual(MockKVMDispatcher.requests_log[-2]["body"]["modifiers"], 0x10)
        self.assertEqual(MockKVMDispatcher.requests_log[-2]["body"]["keycodes"], [0x69, 0x6A])
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"]["action"], "up")

        # Unknown key names raise ValueError instead of silently sending keycode 0
        with self.assertRaises(ValueError):
            self.driver.press_key("NotARealKey")
        with self.assertRaises(ValueError):
            self.driver.hotkey(["ctrl", "NotARealKey"])

    def test_localhost_tunnel_wait_and_auto_sync_not_skipped(self):
        sleep_calls: list[float] = []
        with patch("espcua.adapter.time.sleep", side_effect=lambda s: sleep_calls.append(s)):
            res = self.driver.run_steps(
                [{"tool": "wait", "args": {"ms": 45}}],
                delay_ms=0,
                observe=True,
                settle_ms=120,
            )
            self.assertEqual(res["status"], "ok")
            self.assertIn(0.045, sleep_calls)
            self.assertIn(0.12, sleep_calls)

            sleep_calls.clear()
            edid_res = self.driver.set_edid("720p", wait_lock_sec=0.8)
            self.assertIn("detected_resolution", edid_res)
            self.assertTrue(len(sleep_calls) >= 1)

        # When transport is NOT mocked (e.g. real ssh -L port forward on 127.0.0.1), CLI enables auto_sync_dims
        captured_sync: list[bool] = []
        orig_init = ESPCUADriver.__init__

        def spy_init(drv_self, *a, **kw):
            captured_sync.append(bool(kw.get("auto_sync_dims")))
            orig_init(drv_self, *a, **kw)

        with patch("espcua.cli._is_mock_transport", return_value=False), patch(
            "espcua.adapter._is_mock_transport", return_value=True
        ), patch.object(ESPCUADriver, "__init__", spy_init):
            rc = cli.main(["--host", "127.0.0.1", "--port", "8080", "hotplug"])
        self.assertEqual(rc, 0)
        self.assertEqual(captured_sync, [True])

    def test_skill_bundled_sdk_parity_and_standalone_import(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        host_pkg = os.path.join(repo_root, "host", "espcua")
        skill_dir = os.path.join(repo_root, "espcua-driver", "skills", "espcua-driver")
        if not os.path.isdir(skill_dir):
            self.skipTest("espcua-driver submodule is not initialized")
        skill_pkg = os.path.join(skill_dir, "scripts", "espcua")
        self.assertTrue(os.path.isdir(skill_pkg), "Bundled scripts/espcua missing in espcua-driver/skills/espcua-driver")

        for fname in ("__init__.py", "adapter.py", "cli.py", "client.py", "keymap.py"):
            with open(os.path.join(host_pkg, fname), "rb") as fa, open(
                os.path.join(skill_pkg, fname), "rb"
            ) as fb:
                self.assertEqual(fa.read(), fb.read(), f"Skill bundled {fname} drifted from host/espcua/{fname}")

        # Copy skill to an isolated temp directory outside the repo and verify both launcher & PYTHONPATH work
        with tempfile.TemporaryDirectory() as tmpdir:
            isolated_skill = os.path.join(tmpdir, "espcua-driver")
            shutil.copytree(skill_dir, isolated_skill)
            isolated_scripts = os.path.join(isolated_skill, "scripts")
            isolated_launcher = os.path.join(isolated_scripts, "espcua-driver")

            clean_env = {"PATH": os.environ.get("PATH", ""), "HOME": tmpdir}
            proc_cli = subprocess.run(
                [sys.executable, "-S", isolated_launcher, "--help"],
                capture_output=True,
                text=True,
                env=clean_env,
                check=False,
            )
            self.assertEqual(proc_cli.returncode, 0, proc_cli.stderr)
            self.assertIn("run-steps", proc_cli.stdout)

            sdk_env = dict(clean_env, PYTHONPATH=isolated_scripts)
            proc_sdk = subprocess.run(
                [
                    sys.executable,
                    "-S",
                    "-c",
                    "import sys; sys.path.insert(0, "
                    + repr(isolated_scripts)
                    + "); from espcua import ESPCUADriver, ESPCUAClientError; print(ESPCUADriver.__name__)",
                ],
                capture_output=True,
                text=True,
                env=sdk_env,
                check=False,
            )
            self.assertEqual(proc_sdk.returncode, 0, proc_sdk.stderr)
            self.assertEqual(proc_sdk.stdout.strip(), "ESPCUADriver")

    def test_webui_blocks_synthetic_post_drag_copy_probes(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        webui_path = os.path.join(repo_root, "components", "kvm_network", "webui", "index.html")
        with open(webui_path, "r", encoding="utf-8") as f:
            html_text = f.read()
        self.assertIn("physModMask", html_text)
        self.assertIn("synthCopyWarnTs", html_text)
        self.assertIn("lastDragEndTs", html_text)
        self.assertIn("scheduleMetaKeyRelease", html_text)


class TestWiFiManagement(MockServerTestCase):
    """Tests Runtime Multi-Wi-Fi & Direct AP endpoints across ESPCUAClient, ESPCUADriver, and CLI."""

    def setUp(self):
        super().setUp()
        self.client = ESPCUAClient(host="127.0.0.1", port=80, timeout=5.0)
        self.driver = ESPCUADriver(host="127.0.0.1", port=80, timeout=5.0)

    def test_client_wifi_endpoints_and_timeout_floors(self):
        observed_timeouts: list[float] = []

        def record_timeout(req, timeout=5.0):
            observed_timeouts.append(timeout)
            return MockKVMDispatcher.handle_request(req, timeout=timeout)

        with patch("urllib.request.urlopen", side_effect=record_timeout):
            st = self.client.get_wifi_status()
            self.assertEqual(st["status"], "ok")
            self.assertEqual(st["mdns_host"], "espcua.local")
            self.assertEqual(observed_timeouts[-1], 5.0)

            scan = self.client.scan_wifi()
            self.assertEqual(scan["status"], "ok")
            self.assertEqual(len(scan["networks"]), 2)
            self.assertGreaterEqual(observed_timeouts[-1], 10.0)

            cfg = self.client.configure_wifi({"action": "direct_ap", "enable": True})
            self.assertTrue(cfg["direct_ap_mode"])
            self.assertGreaterEqual(observed_timeouts[-1], 8.0)

            # Sub-5s explicit timeouts remain unscaled
            fast_client = ESPCUAClient(host="127.0.0.1", port=80, timeout=0.5)
            fast_client.scan_wifi()
            self.assertEqual(observed_timeouts[-1], 0.5)
            fast_client.configure_wifi({"action": "ap_portal"})
            self.assertEqual(observed_timeouts[-1], 0.5)

        with self.assertRaises(ESPCUAClientError) as ctx:
            self.client.configure_wifi({"action": "unknown"})
        self.assertEqual(ctx.exception.status_code, 400)

    def test_driver_wifi_methods_and_validation(self):
        st = self.driver.wifi_status()
        self.assertEqual(st["sta_ssid"], "Lab-WiFi")

        scan = self.driver.wifi_scan()
        self.assertEqual(scan["networks"][0]["ssid"], "Lab-WiFi")

        # 1. Connect with explicit password + save=True
        self.driver.wifi_connect("Office-5G", password=" WPA2Pass! ", save=True)
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "connect", "ssid": "Office-5G", "password": " WPA2Pass! ", "save": True},
        )

        # 2. Connect with password=None omits 'password' so firmware reuses stored NVS credentials
        self.driver.wifi_connect("Office-5G", password=None, save=True)
        body_stored = MockKVMDispatcher.requests_log[-1]["body"]
        self.assertEqual(body_stored, {"action": "connect", "ssid": "Office-5G", "save": True})
        self.assertNotIn("password", body_stored)

        # 3. Connect to open network (password="") without saving
        self.driver.wifi_connect("Guest-Open", password="", save=False)
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "connect", "ssid": "Guest-Open", "password": "", "save": False},
        )

        # 4. Add, delete, direct_ap, ap_portal, clear
        res_add = self.driver.wifi_add("Backup-Net", password="backup-key")
        self.assertTrue(any(p["ssid"] == "Backup-Net" and p["has_password"] for p in res_add["profiles"]))

        res_del = self.driver.wifi_delete("Backup-Net")
        self.assertFalse(any(p["ssid"] == "Backup-Net" for p in res_del["profiles"]))

        res_dap = self.driver.wifi_direct_ap(True)
        self.assertTrue(res_dap["direct_ap_mode"])
        self.assertEqual(res_dap["mode"], "ap_direct")

        res_dap_off = self.driver.wifi_direct_ap(False)
        self.assertFalse(res_dap_off["direct_ap_mode"])
        self.assertEqual(res_dap_off["mode"], "sta")

        res_portal = self.driver.wifi_ap_portal()
        self.assertTrue(res_portal["ap_active"])
        self.assertEqual(res_portal["mode"], "ap_provisioning")

        res_clr = self.driver.wifi_clear()
        self.assertEqual(res_clr["profiles"], [])

        # 5. Bounds validation on SSID (1..32 bytes) and password (<=64 bytes)
        with self.assertRaises(ValueError):
            self.driver.wifi_connect("")
        with self.assertRaises(ValueError):
            self.driver.wifi_add("S" * 33, "pw")
        with self.assertRaises(ValueError):
            self.driver.wifi_connect("ValidSSID", password="P" * 65)

    def test_cli_wifi_subcommands(self):
        # wifi status with --host after leaf subcommand (mDNS espcua.local)
        buf = io.StringIO()
        with patch("sys.stdout", buf):
            rc = cli.main(["wifi", "status", "--host", "espcua.local"])
        self.assertEqual(rc, 0)
        self.assertTrue(MockKVMDispatcher.requests_log[-1]["url"].startswith("http://espcua.local:80/"))
        self.assertEqual(json.loads(buf.getvalue())["mdns_host"], "espcua.local")

        # wifi scan
        buf = io.StringIO()
        with patch("sys.stdout", buf):
            rc = cli.main(["--host", "127.0.0.1", "wifi", "scan"])
        self.assertEqual(rc, 0)
        self.assertEqual(len(json.loads(buf.getvalue())["networks"]), 2)

        # wifi connect with --password
        with patch("sys.stdout", io.StringIO()):
            rc = cli.main(["--host", "127.0.0.1", "wifi", "connect", "HomeWiFi", "--password", "secret123"])
        self.assertEqual(rc, 0)
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "connect", "ssid": "HomeWiFi", "password": "secret123", "save": True},
        )

        # wifi connect omitting both --password and --open (uses stored NVS password)
        with patch("sys.stdout", io.StringIO()):
            rc = cli.main(["--host", "127.0.0.1", "wifi", "connect", "HomeWiFi"])
        self.assertEqual(rc, 0)
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "connect", "ssid": "HomeWiFi", "save": True},
        )
        self.assertNotIn("password", MockKVMDispatcher.requests_log[-1]["body"])

        # wifi connect --open --no-save
        with patch("sys.stdout", io.StringIO()):
            rc = cli.main(["--host", "127.0.0.1", "wifi", "connect", "Guest-Open", "--open", "--no-save"])
        self.assertEqual(rc, 0)
        self.assertEqual(
            MockKVMDispatcher.requests_log[-1]["body"],
            {"action": "connect", "ssid": "Guest-Open", "password": "", "save": False},
        )

        # Mutually exclusive --password + --open rejected by argparse
        with patch("sys.stderr", io.StringIO()), self.assertRaises(SystemExit) as ctx_ex:
            cli.main(["--host", "127.0.0.1", "wifi", "connect", "Net", "--password", "pw", "--open"])
        self.assertEqual(ctx_ex.exception.code, 2)

        # wifi add, delete, direct-ap on/off, ap-portal, clear
        with patch("sys.stdout", io.StringIO()):
            self.assertEqual(cli.main(["--host", "127.0.0.1", "wifi", "add", "CafeOpen"]), 0)
            self.assertEqual(
                MockKVMDispatcher.requests_log[-1]["body"],
                {"action": "add", "ssid": "CafeOpen", "password": ""},
            )
            self.assertEqual(
                cli.main(["--host", "127.0.0.1", "wifi", "add", "CorpNet", "--password", "corp123"]), 0
            )
            self.assertEqual(
                MockKVMDispatcher.requests_log[-1]["body"],
                {"action": "add", "ssid": "CorpNet", "password": "corp123"},
            )
            self.assertEqual(cli.main(["--host", "127.0.0.1", "wifi", "delete", "CafeOpen"]), 0)
            self.assertEqual(
                MockKVMDispatcher.requests_log[-1]["body"],
                {"action": "delete", "ssid": "CafeOpen"},
            )
            self.assertEqual(cli.main(["--host", "127.0.0.1", "wifi", "direct-ap", "on"]), 0)
            self.assertEqual(
                MockKVMDispatcher.requests_log[-1]["body"],
                {"action": "direct_ap", "enable": True},
            )
            self.assertEqual(cli.main(["--host", "127.0.0.1", "wifi", "direct-ap", "off"]), 0)
            self.assertEqual(
                MockKVMDispatcher.requests_log[-1]["body"],
                {"action": "direct_ap", "enable": False},
            )
            self.assertEqual(cli.main(["--host", "127.0.0.1", "wifi", "ap-portal"]), 0)
            self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"], {"action": "ap_portal"})
            self.assertEqual(cli.main(["--host", "127.0.0.1", "wifi", "clear"]), 0)
            self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"], {"action": "clear"})

    def test_mdns_local_ipv4_fastpath_proxy_bypass_and_cache_invalidation(self):
        import threading

        # 1. _should_bypass_proxy unit coverage
        for local_host in (
            "espcua.local",
            "ESPCUA.LOCAL.",
            "localhost",
            "127.0.0.1",
            "::1",
            "192.168.4.1",
            "192.168.6.146",
            "10.0.0.5",
            "172.16.5.9",
            "169.254.10.20",
            "fe80::1%en0",
        ):
            self.assertTrue(_should_bypass_proxy(local_host), f"Expected proxy bypass for {local_host}")
        for public_host in ("8.8.8.8", "172.32.0.1", "api.example.com", ""):
            self.assertFalse(_should_bypass_proxy(public_host), f"Unexpected proxy bypass for {public_host}")

        # 2. Real-urlopen mDNS IPv4 fast-path + system proxy bypass + Host header + cache invalidation
        self.patcher.stop()
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.bind(("127.0.0.1", 0))
        srv.listen(4)
        port = srv.getsockname()[1]
        wire_requests: list[str] = []

        def serve_two_then_drop():
            for idx in range(3):
                try:
                    conn, _ = srv.accept()
                except OSError:
                    return
                raw_req = conn.recv(2048).decode("utf-8", errors="replace")
                wire_requests.append(raw_req)
                if idx < 2:
                    body = b'{"status":"ok","mdns_host":"espcua.local"}'
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                        + str(len(body)).encode("ascii")
                        + b"\r\nConnection: close\r\n\r\n"
                        + body
                    )
                conn.close()
            srv.close()

        t = threading.Thread(target=serve_two_then_drop, daemon=True)
        t.start()
        dns_calls: list[str] = []

        def fake_gethostbyname(hostname: str) -> str:
            dns_calls.append(hostname)
            return "127.0.0.1"

        try:
            # Point HTTP_PROXY at an unreachable dead port to prove ProxyHandler({}) bypasses proxies
            with patch("socket.gethostbyname", side_effect=fake_gethostbyname), patch.dict(
                os.environ,
                {"HTTP_PROXY": "http://127.0.0.1:65531", "http_proxy": "http://127.0.0.1:65531"},
                clear=False,
            ):
                mdns_client = ESPCUAClient(host="espcua.local", port=port, timeout=1.5)
                res1 = mdns_client.get_wifi_status()
                self.assertEqual(res1["mdns_host"], "espcua.local")
                self.assertEqual(dns_calls, ["espcua.local"])
                self.assertEqual(mdns_client._mdns_ipv4, "127.0.0.1")

                # Second call reuses cached IPv4 without extra gethostbyname lookup
                res2 = mdns_client.get_wifi_status()
                self.assertEqual(res2["status"], "ok")
                self.assertEqual(len(dns_calls), 1)
                self.assertIn(f"Host: espcua.local:{port}\r\n", wire_requests[0])

                # Third call hits remote disconnect -> raises ESPCUAClientError AND invalidates cached IPv4
                with self.assertRaises(ESPCUAClientError) as ctx_err:
                    mdns_client.get_wifi_status()
                self.assertIn("http://espcua.local:", str(ctx_err.exception))
                self.assertIsNone(mdns_client._mdns_ipv4)
        finally:
            try:
                srv.close()
            except OSError:
                pass
            self.patcher.start()


class TestRepoConfigQualityAndMCP(MockServerTestCase):
    """Tests repo-level configuration discovery, jpeg_quality, power guardrails, stdio MCP, and repo installer."""

    def test_repo_config_discovery_precedence_and_git_boundary(self):
        with tempfile.TemporaryDirectory() as outer:
            # Put an unrelated config above the repo's .git boundary — discovery MUST stop at .git
            with open(os.path.join(outer, ".espcua.json"), "w", encoding="utf-8") as f:
                json.dump({"host": "outer-should-not-leak.local"}, f)

            repo = os.path.join(outer, "my-repo")
            sub = os.path.join(repo, "packages", "app")
            os.makedirs(os.path.join(repo, ".git"), exist_ok=True)
            os.makedirs(sub, exist_ok=True)

            # 1. No config inside repo -> stops at .git and returns built-in default espcua.local
            self.assertEqual(discover_config_files(sub), [])
            cfg_default = load_repo_config(start_dir=sub, environ={})
            self.assertEqual(cfg_default["host"], DEFAULT_HOST)
            self.assertEqual(cfg_default["port"], 80)
            self.assertEqual(cfg_default["timeout"], 5.0)
            self.assertIsNone(cfg_default["allow_power_control"])

            # 2. Shared .espcua.json at repo root
            with open(os.path.join(repo, ".espcua.json"), "w", encoding="utf-8") as f:
                json.dump(
                    {
                        "host": "shared-kvm.local",
                        "port": 8080,
                        "timeout": 7.5,
                        "allow_power_control": False,
                        "default_edid": "720p",
                    },
                    f,
                )
            cfg_shared = load_repo_config(start_dir=sub, environ={})
            self.assertEqual(cfg_shared["host"], "shared-kvm.local")
            self.assertEqual(cfg_shared["port"], 8080)
            self.assertEqual(cfg_shared["timeout"], 7.5)
            self.assertIs(cfg_shared["allow_power_control"], False)
            self.assertEqual(cfg_shared["default_edid"], "720p")

            # 3. Local .espcua.local.json overrides shared .espcua.json
            with open(os.path.join(repo, ".espcua.local.json"), "w", encoding="utf-8") as f:
                json.dump({"host": "192.168.6.146", "port": 80}, f)
            cfg_local = load_repo_config(start_dir=sub, environ={})
            self.assertEqual(cfg_local["host"], "192.168.6.146")
            self.assertEqual(cfg_local["port"], 80)
            self.assertIs(cfg_local["allow_power_control"], False)
            self.assertEqual(len(cfg_local["config_files"]), 2)

            # 4. Env overrides local config, and explicit args override env
            cfg_env = load_repo_config(
                start_dir=sub,
                environ={"ESPCUA_HOST": "10.0.0.55", "ESPCUA_PORT": "9000", "ESPCUA_ALLOW_POWER_CONTROL": "true"},
            )
            self.assertEqual(cfg_env["host"], "10.0.0.55")
            self.assertEqual(cfg_env["port"], 9000)
            self.assertIs(cfg_env["allow_power_control"], True)

            cfg_arg = load_repo_config(
                start_dir=sub,
                host="192.168.4.1",
                port=81,
                allow_power_control=False,
                environ={"ESPCUA_HOST": "10.0.0.55", "ESPCUA_ALLOW_POWER_CONTROL": "true"},
            )
            self.assertEqual(cfg_arg["host"], "192.168.4.1")
            self.assertEqual(cfg_arg["port"], 81)
            self.assertIs(cfg_arg["allow_power_control"], False)

            # 5. Malformed JSON raises clear ValueError
            bad_cfg = os.path.join(sub, ".espcua.local.json")
            with open(bad_cfg, "w", encoding="utf-8") as f:
                f.write("{broken json")
            with self.assertRaises(ValueError):
                load_repo_config(start_dir=sub, environ={})
            os.remove(bad_cfg)

            # 6. CLI `config init` and `config show`
            init_dir = os.path.join(repo, "sub_init")
            os.makedirs(os.path.join(init_dir, ".git"), exist_ok=True)
            out_init = io.StringIO()
            with patch("sys.stdout", out_init):
                rc_init = cli.main(["--cwd", init_dir, "config", "init", "--host", "192.168.6.146"])
            self.assertEqual(rc_init, 0)
            written_path = json.loads(out_init.getvalue())["path"]
            self.assertTrue(written_path.endswith(".espcua.local.json"))

            # Refuses overwrite without --force
            with patch("sys.stderr", io.StringIO()):
                self.assertEqual(cli.main(["--cwd", init_dir, "config", "init", "--host", "espcua.local"]), 1)

            out_show = io.StringIO()
            with patch("sys.stdout", out_show), patch.dict(
                os.environ, {"ESPCUA_HOST": "", "ESPCUA_PORT": "", "ESPCUA_ALLOW_POWER_CONTROL": ""}, clear=False
            ):
                rc_show = cli.main(["--cwd", init_dir, "config", "show"])
            self.assertEqual(rc_show, 0)
            shown = json.loads(out_show.getvalue())
            self.assertEqual(shown["host"], "192.168.6.146")
            self.assertIs(shown["allow_power_control"], False)

    def test_jpeg_quality_lite_status_and_power_guardrail(self):
        drv = ESPCUADriver(host="127.0.0.1", port=80, timeout=2.0, allow_power_control=False)

        # 1. Lite video status hits ?lite=1 and skips I2C regs
        st_lite = drv.get_status(lite=True)
        self.assertIn("lite=1", MockKVMDispatcher.requests_log[-2]["path"])
        self.assertNotIn("regs", st_lite["video"])
        st_full = drv.get_status(lite=False)
        self.assertIn("regs", st_full["video"])

        # 2. jpeg_quality SDK, bounds validation, run_steps, and CLI
        res_q = drv.set_jpeg_quality(75)
        self.assertEqual(res_q["jpeg_quality"], 75)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["body"], {"jpeg_quality": 75})

        for invalid_q in (14, 96, True, "bad"):
            with self.assertRaises(ValueError):
                drv.set_jpeg_quality(invalid_q)  # type: ignore[arg-type]

        rs_res = drv.run_steps([{"tool": "quality", "args": {"quality": 60}}], delay_ms=0)
        self.assertEqual(rs_res["status"], "ok")
        self.assertEqual(MockKVMDispatcher.jpeg_quality, 60)

        out_cli = io.StringIO()
        with patch("sys.stdout", out_cli):
            rc_q = cli.main(["--host", "127.0.0.1", "quality", "80"])
        self.assertEqual(rc_q, 0)
        self.assertEqual(json.loads(out_cli.getvalue())["jpeg_quality"], 80)

        # 2b. Per-snapshot /api/v1/capture?quality=Q works without altering stream quality
        MockKVMDispatcher.jpeg_quality = 45
        _, hdr_default = drv.client.capture()
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/capture?quality=80")
        self.assertEqual(hdr_default.get("X-JPEG-Quality"), "80")
        self.assertEqual(MockKVMDispatcher.jpeg_quality, 45)

        _, hdr_stream = drv.client.capture(quality=None)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/capture")
        self.assertEqual(hdr_stream.get("X-JPEG-Quality"), "45")

        _, hdr_low = drv.client.capture(quality=5)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/capture?quality=15")
        self.assertEqual(hdr_low.get("X-JPEG-Quality"), "15")

        _, hdr_high = drv.client.capture(quality=100)
        self.assertEqual(MockKVMDispatcher.requests_log[-1]["path"], "/api/v1/capture?quality=95")
        self.assertEqual(hdr_high.get("X-JPEG-Quality"), "95")

        with self.assertRaises(ValueError):
            drv.client.capture(quality=True)  # type: ignore[arg-type]

        with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
            shot_path = tmp.name
        try:
            out_shot = io.StringIO()
            with patch("sys.stdout", out_shot):
                rc_shot = cli.main(["--host", "127.0.0.1", "screenshot", "-o", shot_path, "-q", "85", "--json"])
            self.assertEqual(rc_shot, 0)
            shot_meta = json.loads(out_shot.getvalue())
            self.assertEqual(shot_meta["jpeg_quality"], 85)
            self.assertEqual(MockKVMDispatcher.jpeg_quality, 45)

            out_obs = io.StringIO()
            with patch("sys.stdout", out_obs):
                rc_obs = cli.main([
                    "--host", "127.0.0.1", "run-steps",
                    '[{"tool":"wait","args":{"ms":0}}]',
                    "--observe", shot_path, "--settle-ms", "0", "--observe-quality", "90",
                ])
            self.assertEqual(rc_obs, 0)
            obs_meta = json.loads(out_obs.getvalue())
            self.assertEqual(obs_meta["observation"]["jpeg_quality"], 90)
            self.assertEqual(MockKVMDispatcher.jpeg_quality, 45)
        finally:
            if os.path.exists(shot_path):
                os.remove(shot_path)

        # 3. Power guardrail: allow_power_control=False permits status, blocks mutating calls unless force=True
        self.assertEqual(drv.power("status")["power_state"], "on")
        req_count_before = len(MockKVMDispatcher.requests_log)
        for blocked in ("on", "off", "click", "hold", "cycle", "reset"):
            with self.assertRaises(PermissionError):
                drv.power(blocked)
        self.assertEqual(len(MockKVMDispatcher.requests_log), req_count_before)

        # Explicit force=True bypasses guardrail
        res_force = drv.power("off", force=True)
        self.assertEqual(res_force["power_state"], "off")

        # CLI guardrail via repo config + --force-power override
        with tempfile.TemporaryDirectory() as repo:
            os.makedirs(os.path.join(repo, ".git"), exist_ok=True)
            write_repo_config(repo, host="127.0.0.1", allow_power_control=False)
            req_before_cli = len(MockKVMDispatcher.requests_log)
            err_buf = io.StringIO()
            with patch("sys.stderr", err_buf):
                rc_blocked = cli.main(["--cwd", repo, "power", "reset"])
            self.assertEqual(rc_blocked, 1)
            self.assertIn("allow_power_control=false", err_buf.getvalue())
            self.assertEqual(len(MockKVMDispatcher.requests_log), req_before_cli)

            with patch("sys.stdout", io.StringIO()):
                rc_forced = cli.main(["--cwd", repo, "power", "reset", "--force-power"])
            self.assertEqual(rc_forced, 0)

    def test_mcp_server_protocol_tools_and_stdio_framing(self):
        import base64

        with tempfile.TemporaryDirectory() as repo:
            os.makedirs(os.path.join(repo, ".git"), exist_ok=True)
            write_repo_config(repo, host="127.0.0.1", allow_power_control=False)
            drv = ESPCUADriver.from_repo_config(cwd=repo)
            srv = ESPCUAMCPServer(drv)

            # 1. initialize, notification, ping, tools/list
            r_init = srv.handle_message(
                {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-03-26"}}
            )
            self.assertIsNotNone(r_init)
            self.assertEqual(r_init["result"]["protocolVersion"], "2025-03-26")
            self.assertEqual(r_init["result"]["serverInfo"]["name"], "espcua-mcp")
            self.assertIsNone(srv.handle_message({"jsonrpc": "2.0", "method": "notifications/initialized"}))
            self.assertEqual(srv.handle_message({"jsonrpc": "2.0", "id": 2, "method": "ping"})["result"], {})

            r_list = srv.handle_message({"jsonrpc": "2.0", "id": 3, "method": "tools/list"})
            tool_names = [t["name"] for t in r_list["result"]["tools"]]
            self.assertEqual(len(tool_names), 14)
            for expected in ("espcua_status", "espcua_screenshot", "espcua_run_steps", "espcua_wifi", "espcua_power"):
                self.assertIn(expected, tool_names)

            # 2. espcua_status includes repo config metadata
            r_st = srv.handle_message(
                {"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "espcua_status", "arguments": {"lite": True}}}
            )
            self.assertFalse(r_st["result"]["isError"])
            st_data = json.loads(r_st["result"]["content"][0]["text"])
            self.assertEqual(st_data["config"]["host"], "127.0.0.1")
            self.assertIs(st_data["config"]["allow_power_control"], False)

            # 3. espcua_screenshot returns JSON metadata + valid base64 JPEG block + optional file
            shot_path = os.path.join(repo, "shot.jpg")
            r_shot = srv.handle_message(
                {
                    "jsonrpc": "2.0",
                    "id": 5,
                    "method": "tools/call",
                    "params": {"name": "espcua_screenshot", "arguments": {"screenshot_out_file": shot_path}},
                }
            )
            self.assertFalse(r_shot["result"]["isError"])
            blocks = r_shot["result"]["content"]
            self.assertEqual(len(blocks), 2)
            self.assertEqual(blocks[1]["type"], "image")
            self.assertEqual(blocks[1]["mimeType"], "image/jpeg")
            self.assertEqual(base64.b64decode(blocks[1]["data"]), MOCK_JPEG)
            self.assertEqual(os.path.getsize(shot_path), len(MOCK_JPEG))

            # 4. espcua_run_steps returns step results + inline observation JPEG
            r_steps = srv.handle_message(
                {
                    "jsonrpc": "2.0",
                    "id": 6,
                    "method": "tools/call",
                    "params": {
                        "name": "espcua_run_steps",
                        "arguments": {
                            "steps": [
                                {"tool": "click", "args": {"x": 100, "y": 200}},
                                {"tool": "quality", "args": {"quality": 70}},
                            ],
                            "delay_ms": 0,
                            "observe": True,
                            "settle_ms": 0,
                            "quality": 85,
                        },
                    },
                }
            )
            self.assertFalse(r_steps["result"]["isError"])
            self.assertEqual(len(r_steps["result"]["content"]), 2)
            self.assertEqual(r_steps["result"]["content"][1]["mimeType"], "image/jpeg")
            self.assertEqual(MockKVMDispatcher.jpeg_quality, 70)
            steps_payload = json.loads(r_steps["result"]["content"][0]["text"])
            self.assertEqual(steps_payload["observation"]["jpeg_quality"], 85)

            # 5. espcua_video_config & espcua_wifi & espcua_logs
            r_vc = srv.handle_message(
                {
                    "jsonrpc": "2.0",
                    "id": 7,
                    "method": "tools/call",
                    "params": {"name": "espcua_video_config", "arguments": {"jpeg_quality": 55, "hotplug": True}},
                }
            )
            self.assertFalse(r_vc["result"]["isError"])
            self.assertEqual(MockKVMDispatcher.jpeg_quality, 55)

            r_wifi = srv.handle_message(
                {
                    "jsonrpc": "2.0",
                    "id": 8,
                    "method": "tools/call",
                    "params": {"name": "espcua_wifi", "arguments": {"action": "status"}},
                }
            )
            self.assertFalse(r_wifi["result"]["isError"])
            self.assertEqual(json.loads(r_wifi["result"]["content"][0]["text"])["mdns_host"], "espcua.local")

            # 6. espcua_power blocked by repo guardrail unless force=True
            r_pwr_blk = srv.handle_message(
                {
                    "jsonrpc": "2.0",
                    "id": 9,
                    "method": "tools/call",
                    "params": {"name": "espcua_power", "arguments": {"action": "off"}},
                }
            )
            self.assertTrue(r_pwr_blk["result"]["isError"])
            self.assertIn("allow_power_control=false", r_pwr_blk["result"]["content"][0]["text"])

            r_pwr_ok = srv.handle_message(
                {
                    "jsonrpc": "2.0",
                    "id": 10,
                    "method": "tools/call",
                    "params": {"name": "espcua_power", "arguments": {"action": "status"}},
                }
            )
            self.assertFalse(r_pwr_ok["result"]["isError"])

            # 7. Unknown tool / method errors
            r_bad_tool = srv.handle_message(
                {"jsonrpc": "2.0", "id": 11, "method": "tools/call", "params": {"name": "nope"}}
            )
            self.assertEqual(r_bad_tool["error"]["code"], -32602)
            r_bad_method = srv.handle_message({"jsonrpc": "2.0", "id": 12, "method": "does/not/exist"})
            self.assertEqual(r_bad_method["error"]["code"], -32601)

            # 8. Stdio loop with newline-delimited JSON and Content-Length framing
            in_jsonl = io.BytesIO(
                (
                    json.dumps({"jsonrpc": "2.0", "id": 1, "method": "ping"})
                    + "\n"
                    + json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"})
                    + "\n"
                    + "{not-json}\n"
                ).encode("utf-8")
            )
            out_jsonl = io.BytesIO()
            self.assertEqual(srv.serve(in_jsonl, out_jsonl), 0)
            lines = [json.loads(line) for line in out_jsonl.getvalue().decode("utf-8").splitlines() if line.strip()]
            self.assertEqual(len(lines), 2)
            self.assertEqual(lines[0]["id"], 1)
            self.assertEqual(lines[1]["error"]["code"], -32700)

            cl_payload = json.dumps({"jsonrpc": "2.0", "id": 99, "method": "ping"}).encode("utf-8")
            in_cl = io.BytesIO(f"Content-Length: {len(cl_payload)}\r\n\r\n".encode("ascii") + cl_payload)
            out_cl = io.BytesIO()
            self.assertEqual(srv.serve(in_cl, out_cl), 0)
            raw_cl = out_cl.getvalue().decode("utf-8")
            self.assertTrue(raw_cl.startswith("Content-Length: "))
            self.assertEqual(json.loads(raw_cl.split("\r\n\r\n", 1)[1])["id"], 99)

    def test_repo_first_installer_isolation_and_package_parity(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        host_pkg = os.path.join(repo_root, "host", "espcua")
        standalone_repo = os.path.join(repo_root, "espcua-driver")
        ws_skill_pkg = os.path.join(standalone_repo, "skills", "espcua-driver", "scripts", "espcua")
        if not os.path.isdir(ws_skill_pkg):
            self.skipTest("espcua-driver submodule is not initialized")

        # 1. Byte-for-byte parity between host/espcua and submodule bundled skill package
        host_files = sorted(f for f in os.listdir(host_pkg) if f.endswith(".py"))
        ws_files = sorted(f for f in os.listdir(ws_skill_pkg) if f.endswith(".py"))
        self.assertEqual(host_files, ws_files)
        for fname in host_files:
            with open(os.path.join(host_pkg, fname), "rb") as f1, open(os.path.join(ws_skill_pkg, fname), "rb") as f2:
                self.assertEqual(f1.read(), f2.read(), f"Bundled skill mismatch for {fname}")

        # 2. Bundled espcua-mcp launcher runs cleanly
        mcp_launcher = os.path.join(standalone_repo, "skills", "espcua-driver", "scripts", "espcua-mcp")
        proc_mcp = subprocess.run([sys.executable, mcp_launcher, "--help"], capture_output=True, text=True, check=False)
        self.assertEqual(proc_mcp.returncode, 0, proc_mcp.stderr)
        self.assertIn("espcua-mcp", proc_mcp.stdout)

        # 3. Repo-first install.py isolation: zero global writes under mocked HOME
        installer = os.path.join(standalone_repo, "install.py")
        if os.path.isfile(installer):
            with tempfile.TemporaryDirectory() as tmp:
                fake_home = os.path.join(tmp, "home")
                target_repo = os.path.join(tmp, "app-repo")
                os.makedirs(fake_home, exist_ok=True)
                os.makedirs(target_repo, exist_ok=True)
                with open(os.path.join(target_repo, ".gitignore"), "w", encoding="utf-8") as f:
                    f.write("node_modules/\n")
                with open(os.path.join(target_repo, ".mcp.json"), "w", encoding="utf-8") as f:
                    json.dump({"mcpServers": {"other": {"command": "echo", "args": ["hi"]}}}, f)

                env = dict(os.environ)
                env["HOME"] = fake_home
                res = subprocess.run(
                    [
                        sys.executable,
                        installer,
                        "--project",
                        target_repo,
                        "--mcp",
                        "--claude-project",
                        "--host",
                        "192.168.6.146",
                    ],
                    capture_output=True,
                    text=True,
                    env=env,
                    check=False,
                )
                self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
                # Zero global CLI / agent skill directories written in fake HOME
                for forbidden in (".local", ".gemini", ".claude", ".codex", ".agents"):
                    self.assertFalse(
                        os.path.exists(os.path.join(fake_home, forbidden)),
                        f"Repo-local install polluted global path {forbidden}",
                    )

                # Repo skill, claude skill, merged .mcp.json, .espcua.local.json, and .gitignore updated cleanly
                self.assertTrue(os.path.isfile(os.path.join(target_repo, ".agents", "skills", "espcua-driver", "scripts", "espcua-mcp")))
                self.assertTrue(os.path.isfile(os.path.join(target_repo, ".claude", "skills", "espcua-driver", "SKILL.md")))
                with open(os.path.join(target_repo, ".mcp.json"), "r", encoding="utf-8") as f:
                    mcp_cfg = json.load(f)
                self.assertIn("other", mcp_cfg["mcpServers"])
                self.assertEqual(
                    mcp_cfg["mcpServers"]["espcua"]["args"],
                    [".agents/skills/espcua-driver/scripts/espcua-mcp"],
                )
                with open(os.path.join(target_repo, ".espcua.local.json"), "r", encoding="utf-8") as f:
                    local_cfg = json.load(f)
                self.assertEqual(local_cfg["host"], "192.168.6.146")
                self.assertIs(local_cfg["allow_power_control"], False)
                with open(os.path.join(target_repo, ".gitignore"), "r", encoding="utf-8") as f:
                    self.assertIn(".espcua.local.json", f.read().splitlines())

                # Uninstall cleans espcua while preserving pre-existing MCP server
                res_un = subprocess.run(
                    [sys.executable, installer, "--project", target_repo, "--mcp", "--uninstall"],
                    capture_output=True,
                    text=True,
                    env=env,
                    check=False,
                )
                self.assertEqual(res_un.returncode, 0, res_un.stderr + res_un.stdout)
                self.assertFalse(os.path.exists(os.path.join(target_repo, ".agents", "skills", "espcua-driver")))
                self.assertFalse(os.path.exists(os.path.join(target_repo, ".claude", "skills", "espcua-driver")))
                self.assertFalse(os.path.exists(os.path.join(target_repo, ".agents", "plugins", "espcua-driver")))
                self.assertFalse(os.path.exists(os.path.join(target_repo, ".codex", "config.toml")))
                self.assertFalse(os.path.exists(os.path.join(target_repo, ".dsh")))
                with open(os.path.join(target_repo, ".mcp.json"), "r", encoding="utf-8") as f:
                    mcp_after = json.load(f)
                self.assertIn("other", mcp_after["mcpServers"])
                self.assertNotIn("espcua", mcp_after["mcpServers"])

    def test_multi_harness_setup_cli_codex_toml_merge_and_text_only_mcp(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = os.path.join(tmp, "multi-repo")
            os.makedirs(os.path.join(repo, ".git"), exist_ok=True)
            os.makedirs(os.path.join(repo, ".agents", "skills", "espcua-driver", "scripts"), exist_ok=True)
            os.makedirs(os.path.join(repo, ".codex"), exist_ok=True)
            with open(os.path.join(repo, ".agents", "skills", "espcua-driver", "SKILL.md"), "w", encoding="utf-8") as f:
                f.write("---\nname: espcua-driver\ndescription: test\n---\n")
            with open(os.path.join(repo, ".gitignore"), "w", encoding="utf-8") as f:
                f.write("dist/\n")
            # Pre-existing Codex settings & another MCP server must survive surgical merge + uninstall
            with open(os.path.join(repo, ".codex", "config.toml"), "w", encoding="utf-8") as f:
                f.write(
                    '# Project defaults\nmodel = "o4-mini"\n\n'
                    '[mcp_servers.existing_srv]\ncommand = "npx"\nargs = ["-y", "demo"]\n'
                )

            out_setup = io.StringIO()
            with patch("sys.stdout", out_setup):
                rc = cli.main([
                    "setup",
                    "--project", repo,
                    "--harnesses", "all",
                    "--host", "192.168.6.146",
                    "--no-inline-image",
                    "--gitignore",
                ])
            self.assertEqual(rc, 0)
            setup_res = json.loads(out_setup.getvalue())
            self.assertEqual(setup_res["harnesses"], ["agy", "claude", "codex", "dsh", "cursor"])

            # Verify AGY workspace plugin, Claude .mcp.json + symlink, Codex TOML, dsh files, Cursor .cursor/mcp.json
            agy_mcp = os.path.join(repo, ".agents", "plugins", "espcua-driver", "mcp_config.json")
            self.assertTrue(os.path.isfile(agy_mcp))
            with open(agy_mcp, "r", encoding="utf-8") as f:
                self.assertEqual(
                    json.load(f)["mcpServers"]["espcua"]["args"],
                    ["../../skills/espcua-driver/scripts/espcua-mcp"],
                )

            self.assertTrue(os.path.isfile(os.path.join(repo, ".claude", "skills", "espcua-driver", "SKILL.md")))
            self.assertTrue(os.path.isfile(os.path.join(repo, ".dsh", "skills", "espcua-driver", "SKILL.md")))
            self.assertTrue(os.path.isfile(os.path.join(repo, ".dsh", "mcp.json")))
            self.assertTrue(os.path.isfile(os.path.join(repo, ".dsh", "cordis.espcua.yml")))
            self.assertTrue(os.path.isfile(os.path.join(repo, ".cursor", "mcp.json")))

            with open(os.path.join(repo, ".codex", "config.toml"), "r", encoding="utf-8") as f:
                toml_txt = f.read()
            self.assertIn('model = "o4-mini"', toml_txt)
            self.assertIn("[mcp_servers.existing_srv]", toml_txt)
            self.assertIn("[mcp_servers.espcua]", toml_txt)

            # Text-only DeepSeek mode: mcp_include_image=False omits image block and auto-saves screenshot_out_file
            drv = ESPCUADriver.from_repo_config(cwd=repo)
            srv = ESPCUAMCPServer(drv)
            self.assertFalse(srv.default_include_image)

            r_shot = srv.handle_message({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "espcua_screenshot"}})
            self.assertFalse(r_shot["result"]["isError"])
            shot_blocks = r_shot["result"]["content"]
            self.assertEqual(len(shot_blocks), 1)
            self.assertEqual(shot_blocks[0]["type"], "text")
            shot_meta = json.loads(shot_blocks[0]["text"])
            self.assertTrue(shot_meta["screenshot_out_file"] and os.path.isfile(shot_meta["screenshot_out_file"]))
            os.remove(shot_meta["screenshot_out_file"])

            r_obs = srv.handle_message({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "tools/call",
                "params": {"name": "espcua_run_steps", "arguments": {"steps": [{"tool": "wait", "args": {"ms": 0}}], "settle_ms": 0}},
            })
            self.assertEqual(len(r_obs["result"]["content"]), 1)
            obs_meta = json.loads(r_obs["result"]["content"][0]["text"])["observation"]
            self.assertTrue(obs_meta["screenshot_out_file"] and os.path.isfile(obs_meta["screenshot_out_file"]))
            os.remove(obs_meta["screenshot_out_file"])

            # Teardown removes espcua from all 5 harnesses while keeping existing Codex settings & canonical skill
            with patch("sys.stdout", io.StringIO()):
                rc_un = cli.main(["setup", "--project", repo, "--harnesses", "all", "--uninstall", "--remove-local-config"])
            self.assertEqual(rc_un, 0)
            self.assertTrue(os.path.isfile(os.path.join(repo, ".agents", "skills", "espcua-driver", "SKILL.md")))
            self.assertFalse(os.path.exists(os.path.join(repo, ".agents", "plugins", "espcua-driver")))
            self.assertFalse(os.path.exists(os.path.join(repo, ".claude", "skills", "espcua-driver")))
            self.assertFalse(os.path.exists(os.path.join(repo, ".dsh")))
            self.assertFalse(os.path.exists(os.path.join(repo, ".cursor")))
            self.assertFalse(os.path.exists(os.path.join(repo, ".espcua.local.json")))
            with open(os.path.join(repo, ".codex", "config.toml"), "r", encoding="utf-8") as f:
                toml_after = f.read()
            self.assertIn('model = "o4-mini"', toml_after)
            self.assertIn("[mcp_servers.existing_srv]", toml_after)
            self.assertNotIn("[mcp_servers.espcua]", toml_after)

    def test_web_flasher_manifest_and_partition_offsets(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        flasher_dir = os.path.join(repo_root, "docs", "flasher")
        boards_dir = os.path.join(repo_root, "boards")
        html_path = os.path.join(flasher_dir, "index.html")
        svg_path = os.path.join(flasher_dir, "flash-button.svg")

        expected_boards = ("p4-nano-c6-v1", "p4-nano-c6-v3", "p4-nano-wifi6-db")
        for board_id in expected_boards:
            bfile = os.path.join(boards_dir, f"{board_id}.defaults")
            self.assertTrue(os.path.isfile(bfile), f"Missing board profile: {bfile}")

            mpath = os.path.join(flasher_dir, f"manifest-{board_id}.json")
            with open(mpath, "r", encoding="utf-8") as f:
                manifest = json.load(f)
            self.assertEqual(len(manifest["builds"]), 1)
            build = manifest["builds"][0]
            self.assertEqual(build["chipFamily"], "ESP32-P4")
            offsets = {p["path"]: p["offset"] for p in build["parts"]}
            self.assertEqual(
                offsets,
                {
                    f"firmware/{board_id}/bootloader.bin": 0x2000,
                    f"firmware/{board_id}/partition-table.bin": 0x8000,
                    f"firmware/{board_id}/espcua.bin": 0x10000,
                },
            )

        with open(os.path.join(boards_dir, "p4-nano-c6-v1.defaults"), "r", encoding="utf-8") as f:
            c6_v1 = f.read()
        self.assertIn("CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y", c6_v1)
        self.assertIn("CONFIG_SLAVE_IDF_TARGET_ESP32C6=y", c6_v1)
        self.assertIn("CONFIG_ESP_HOSTED_CP_TARGET_ESP32C6=y", c6_v1)

        with open(os.path.join(boards_dir, "p4-nano-wifi6-db.defaults"), "r", encoding="utf-8") as f:
            c5_db = f.read()
        self.assertIn("CONFIG_SLAVE_IDF_TARGET_ESP32C5=y", c5_db)
        self.assertIn("CONFIG_ESP_HOSTED_CP_TARGET_ESP32C5=y", c5_db)

        # Ensure NVS partition at 0x9000..0xEFFF is never overwritten during non-erase upgrades
        with open(os.path.join(repo_root, "partitions.csv"), "r", encoding="utf-8") as f:
            part_csv = f.read()
        self.assertIn("nvs,      data, nvs,     0x9000,   0x6000", part_csv)
        self.assertIn("factory,  app,  factory, 0x10000,", part_csv)

        with open(html_path, "r", encoding="utf-8") as f:
            html = f.read()
        self.assertIn("installSerialPortLifecycleGuard", html)
        self.assertIn("<esp-web-install-button", html)
        self.assertIn('id="board-select"', html)
        self.assertIn(">⚡ Flash Firmware</button>", html)

        with open(svg_path, "r", encoding="utf-8") as f:
            svg = f.read()
        self.assertIn("<svg", svg)
        self.assertEqual(svg.count("<text "), 1, "SVG button must contain only a single label without small subtitle text")
        self.assertIn(">Flash Firmware</text>", svg)
        self.assertTrue(all(ord(ch) < 128 for ch in svg), "SVG button text must be pure ASCII English")

    def test_usb_hid_dual_port_firmware_and_webui_invariants(self):
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        with open(os.path.join(repo_root, "components", "usb_hid", "include", "usb_hid.h"), "r", encoding="utf-8") as f:
            hid_h = f.read()
        self.assertIn("USB_HID_PORT_USB_A = 1", hid_h)
        self.assertIn("USB_HID_PORT_SIDE_HEADER = 2", hid_h)
        self.assertIn("usb_hid_get_port", hid_h)
        self.assertIn("usb_hid_save_port", hid_h)

        with open(os.path.join(repo_root, "components", "usb_hid", "usb_hid.c"), "r", encoding="utf-8") as f:
            hid_c = f.read()
        self.assertIn("TINYUSB_PORT_HIGH_SPEED_0, &USB_DWC_HS, 1", hid_c)
        self.assertIn("TINYUSB_PORT_FULL_SPEED_0, &USB_DWC_FS, 3", hid_c)

        with open(os.path.join(repo_root, "components", "kvm_network", "kvm_network.c"), "r", encoding="utf-8") as f:
            net_c = f.read()
        self.assertIn('"/api/v1/hid/port"', net_c)
        self.assertIn("schedule_delayed_restart(", net_c)
        self.assertNotIn("cJSON_ParseWithOpts(body, NULL, true)", net_c)

        with open(os.path.join(repo_root, "components", "kvm_network", "webui", "index.html"), "r", encoding="utf-8") as f:
            webui = f.read()
        self.assertIn(".btn:disabled{", webui)
        self.assertIn("`USB: P${port} · ${pillMount}`", webui)
        self.assertIn("'/api/v1/hid/port'", webui)


if __name__ == "__main__":
    unittest.main()
