#!/usr/bin/env python3
"""Render Gadget3000's Gray and Aqua UI contact sheets from real LVGL C sources + mock data.

Uses managed_components/lvgl__lvgl (TinyTTF + embedded Inter / JetBrains Mono / Noto Sans SC)
and rsvg-convert to compose standalone 2x5 contact sheet PNGs under docs/previews/.

Run from any directory:
  python3 tools/gen_ui_contact_sheets.py
"""

from __future__ import annotations

import base64
from html import escape
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
LVGL_DIR = ROOT / "managed_components" / "lvgl__lvgl"
OUT_DIR = ROOT / "docs" / "previews"
CJSON_CANDIDATES = (
    Path.home() / "esp" / "esp-idf-5.5.6" / "components" / "json" / "cJSON" / "cJSON.c",
    Path(os.environ.get("IDF_PATH", "")) / "components" / "json" / "cJSON" / "cJSON.c",
)

SCREENS = (
    "Launcher",
    "Markdown Editor",
    "File Manager",
    "ToDo (Nextcloud CalDAV)",
    "Weather",
    "Dictionary",
    "Calendar",
    "Calculator",
    "NetDiag",
    "Timer",
)

THEMES = (
    ("gray", "GRAY / DEFAULT", "#f1f1ef", "#191919", "#626260", "#2a2a2a"),
    ("aqua", "AQUA", "#f1f6fb", "#102f43", "#49677d", "#1768bb"),
)

SCREEN_W, SCREEN_H = 1280, 720
MARGIN, GUTTER, HEADER, CAPTION, ROW_GAP = 48, 48, 208, 48, 48
ROWS = (len(SCREENS) + 1) // 2
SHEET_W = 2 * MARGIN + 2 * SCREEN_W + GUTTER
SHEET_H = HEADER + ROWS * (CAPTION + SCREEN_H) + (ROWS - 1) * ROW_GAP + 96


def rgba_to_png(rgba: bytes, w: int, h: int) -> bytes:
    """Pure-stdlib RGBA -> PNG encoder."""
    def chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    stride = w * 4
    raw = bytearray((stride + 1) * h)
    for y in range(h):
        raw[y * (stride + 1)] = 0
        raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)] = rgba[y * stride : (y + 1) * stride]

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def write_mock_dict(path: Path) -> None:
    """Build a valid G3KDICT1 dictionary file with realistic English entries."""
    entries = [
        (
            "ephemeral",
            "ephemeral",
            "/ɪˈfɛmərəl/\nadjective\n1. lasting for a very short time.\n"
            "  \"fashions are ephemeral: new ones regularly drive out the old\"\n"
            "  Similar: transitory, transient, fleeting, passing, short-lived, momentary\n"
            "2. (chiefly of plants) having a very short life cycle.\n"
            "noun\n1. an ephemeral plant.\n"
            "ORIGIN\nlate 16th cent.: from Greek ephēmeros 'lasting only a day'.",
        ),
        (
            "ephemeris",
            "ephemeris",
            "/ɪˈfɛmərɪs/\nnoun (pl. ephemerides)\n"
            "1. a table or data file giving the calculated positions of a celestial object at regular intervals throughout a period.",
        ),
        (
            "ephemeron",
            "ephemeron",
            "/ɪˈfɛmərɒn/\nnoun\n1. a thing that exists or is used or enjoyed for only a short time.",
        ),
        (
            "epicenter",
            "epicenter",
            "/ˈɛpɪsɛntə/\nnoun\n1. the point on the earth's surface vertically above the focus of an earthquake.\n"
            "2. the central point of something, typically a difficult or unpleasant situation.",
        ),
        (
            "epigram",
            "epigram",
            "/ˈɛpɪɡram/\nnoun\n1. a pithy saying or remark expressing an idea in a clever and amusing way.",
        ),
        (
            "epilogue",
            "epilogue",
            "/ˈɛpɪlɒɡ/\nnoun\n1. a section or speech at the end of a book or play that serves as a comment on or a conclusion to what has happened.",
        ),
    ]
    entries.sort(key=lambda x: x[0])

    raw_block = bytearray()
    recs = bytearray()
    offsets = []
    for k, title, text in entries:
        kb = k.encode("utf-8")
        tb = title.encode("utf-8")
        tx = text.encode("utf-8")
        txt_off = len(raw_block)
        raw_block.extend(tx)
        offsets.append(len(recs))
        recs.extend(struct.pack("<IIHBB", 0, txt_off, len(tx), len(kb), len(tb)))
        recs.extend(kb)
        recs.extend(tb)

    comp = zlib.compress(bytes(raw_block), level=6)
    header_sz = 128
    offsets_off = header_sz
    index_off = offsets_off + len(offsets) * 4
    blocks_tbl_off = index_off + len(recs)
    pad = (4 - (blocks_tbl_off % 4)) % 4
    blocks_tbl_off += pad
    blocks_data_off = blocks_tbl_off + 12

    header = struct.pack(
        "<8sIIIIIII16s64s12s",
        b"G3KDICT1",
        1,
        len(entries),
        1,
        offsets_off,
        index_off,
        blocks_tbl_off,
        blocks_data_off,
        b"NOAD",
        b"New Oxford American",
        b"\x00" * 12,
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as fp:
        fp.write(header)
        fp.write(struct.pack(f"<{len(offsets)}I", *offsets))
        fp.write(recs)
        if pad:
            fp.write(b"\x00" * pad)
        fp.write(struct.pack("<III", blocks_data_off, len(comp), len(raw_block)))
        fp.write(comp)


def populate_mock_sd(sd_root: Path) -> None:
    g3k = sd_root / "Gadget3000"
    notes = g3k / "notes"
    for d in (notes, g3k / "dcim", g3k / "logs", g3k / "apps", g3k / "ssh", sd_root / "dict"):
        d.mkdir(parents=True, exist_ok=True)

    # Mock notes (ordered by mtime so field_notes.md is newest)
    mock_files = [
        ("release_checklist.md", "# Release v1.4 Checklist\n\n- [x] Verify 16 MB partition map\n- [x] Run LVGL host suite\n- [ ] Publish OTA binary\n"),
        ("rack_inventory.csv", "Unit,Host,Role,Port,Status\nU01,10.0.42.1,Edge Router,22,Online\nU02,10.0.42.10,Lab Core,22,Online\nU04,10.0.42.24,ARM64 Builder,2222,Online\n"),
        ("uart_pinout.md", "# Tab5 Ext.Port1 Pinout\n\n- SDA: GPIO 0\n- SCL: GPIO 1\n- INT: GPIO 50\n"),
        ("sprint_plan.md", "# Q1 Field Tooling Sprint\n\nFocus on low-power Wi-Fi wake, SVG weather glyphs, and NetDiag log capture.\n"),
        ("nextcloud_notes.md", "# Nextcloud WebDAV Sync\n\n3-way sync with ETag conflict preservation and notify_push WebSocket wakeups.\n"),
        (
            "field_notes.md",
            "# Tab5 Field Notes — Lab Core\n\n"
            "Quick bench verification for **Gadget3000** on ESP32-P4 + ESP32-C6.\n\n"
            "## Checklist\n"
            "- [x] Verify 1280x720 MIPI-DSI 60 Hz scanout & auto-dim\n"
            "- [x] Confirm Nextcloud CalDAV & WebDAV delta sync\n"
            "- [x] Validate SVG weather icons across Gray / Aqua themes\n"
            "- [ ] Capture 24h battery discharge curve on INA226\n\n"
            "## Quick Flash Command\n"
            "```bash\n"
            "python3 tools/ota_flash.py --host gadget3000.local\n"
            "```\n\n"
            "Notes sync automatically to `/Gadget3000/notes` on save.\n",
        ),
    ]
    base_t = 1798860000
    for idx, (name, body) in enumerate(mock_files):
        p = notes / name
        p.write_text(body, encoding="utf-8")
        os.utime(p, (base_t + idx * 600, base_t + idx * 600))

    # Mock Open-Meteo cache JSON
    weather_json = {
        "latitude": 37.7749,
        "longitude": -122.4194,
        "current": {
            "time": "2027-01-02T14:30",
            "temperature_2m": 19.4,
            "apparent_temperature": 18.6,
            "relative_humidity_2m": 58,
            "wind_speed_10m": 14.2,
            "pressure_msl": 1016.0,
            "weather_code": 2,
        },
        "hourly": {
            "time": [
                "2027-01-02T14:00", "2027-01-02T15:00", "2027-01-02T16:00",
                "2027-01-02T17:00", "2027-01-02T18:00", "2027-01-02T19:00",
                "2027-01-02T20:00", "2027-01-02T21:00", "2027-01-02T22:00",
                "2027-01-02T23:00", "2027-01-03T00:00", "2027-01-03T01:00",
                "2027-01-03T02:00", "2027-01-03T03:00", "2027-01-03T04:00",
                "2027-01-03T05:00", "2027-01-03T06:00", "2027-01-03T07:00",
                "2027-01-03T08:00", "2027-01-03T09:00", "2027-01-03T10:00",
                "2027-01-03T11:00", "2027-01-03T12:00", "2027-01-03T13:00",
            ],
            "temperature_2m": [
                19.4, 20.1, 19.6, 18.2, 17.0, 15.8, 14.9, 14.1,
                13.5, 13.0, 12.6, 12.2, 11.9, 11.7, 11.5, 11.8,
                12.4, 13.6, 15.2, 16.8, 18.0, 19.1, 20.0, 20.4,
            ],
            "weather_code": [
                2, 1, 0, 1, 2, 2, 1, 0,
                0, 0, 1, 3, 45, 45, 45, 3,
                2, 1, 0, 0, 1, 2, 61, 61,
            ],
            "precipitation_probability": [
                10, 5, 0, 5, 15, 20, 10, 5,
                0, 0, 5, 10, 15, 20, 15, 10,
                10, 5, 0, 5, 15, 25, 45, 50,
            ],
        },
        "daily": {
            "time": [
                "2027-01-02", "2027-01-03", "2027-01-04", "2027-01-05",
                "2027-01-06", "2027-01-07", "2027-01-08",
            ],
            "weather_code": [2, 0, 61, 95, 3, 45, 1],
            "temperature_2m_min": [11.5, 10.2, 9.8, 8.6, 10.4, 11.0, 12.1],
            "temperature_2m_max": [20.4, 21.8, 17.2, 15.4, 18.0, 19.2, 22.0],
            "precipitation_probability_max": [20, 5, 75, 90, 30, 15, 10],
        },
    }
    (g3k / ".weather_cache.json").write_text(json.dumps(weather_json), encoding="utf-8")

    # Mock dictionary
    write_mock_dict(sd_root / "dict" / "02_noad.g3kdict")


def write_esp_stubs(inc_dir: Path, sd_root: Path) -> None:
    for sub in ("freertos", "bsp", "driver"):
        (inc_dir / sub).mkdir(parents=True, exist_ok=True)

    # Override app_config.h SD paths to point inside the mock SD sandbox
    (inc_dir / "app_config.h").write_text(
        f'#include "{ROOT / "main" / "app_config.h"}"\n'
        '#undef G3K_SD_MOUNT\n'
        '#undef G3K_DIR_ROOT\n'
        '#undef G3K_DIR_CONFIG\n'
        '#undef G3K_DIR_SSH\n'
        '#undef G3K_SSH_PRIVKEY_PATH\n'
        '#undef G3K_SSH_PUBKEY_PATH\n'
        '#undef G3K_CONFIG_PATH\n'
        '#undef G3K_DIR_NOTES\n'
        '#undef G3K_DIR_DCIM\n'
        '#undef G3K_DIR_LOGS\n'
        '#undef G3K_DIR_APPS\n'
        '#undef G3K_DIR_DICT\n'
        '#undef G3K_DIR_FONTS\n'
        f'#define G3K_SD_MOUNT         "{sd_root}"\n'
        f'#define G3K_DIR_ROOT         "{sd_root}/Gadget3000"\n'
        f'#define G3K_DIR_CONFIG       "{sd_root}/Gadget3000"\n'
        f'#define G3K_DIR_SSH          "{sd_root}/Gadget3000/ssh"\n'
        f'#define G3K_SSH_PRIVKEY_PATH "{sd_root}/Gadget3000/ssh/id_ecdsa"\n'
        f'#define G3K_SSH_PUBKEY_PATH  "{sd_root}/Gadget3000/ssh/id_ecdsa.pub"\n'
        f'#define G3K_CONFIG_PATH      "{sd_root}/Gadget3000/config.json"\n'
        f'#define G3K_DIR_NOTES        "{sd_root}/Gadget3000/notes"\n'
        f'#define G3K_DIR_DCIM         "{sd_root}/Gadget3000/dcim"\n'
        f'#define G3K_DIR_LOGS         "{sd_root}/Gadget3000/logs"\n'
        f'#define G3K_DIR_APPS         "{sd_root}/Gadget3000/apps"\n'
        f'#define G3K_DIR_DICT         "{sd_root}/dict"\n'
        f'#define G3K_DIR_FONTS        "{sd_root}/fonts"\n',
        encoding="utf-8",
    )

    (inc_dir / "sdkconfig.h").write_text("#pragma once\n", encoding="utf-8")
    (inc_dir / "esp_err.h").write_text(
        "#pragma once\n"
        "typedef int esp_err_t;\n"
        "#define ESP_OK 0\n"
        "#define ESP_FAIL -1\n"
        "#define ESP_ERR_NO_MEM 0x101\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return \"ERR\"; }\n",
        encoding="utf-8",
    )
    (inc_dir / "esp_log.h").write_text(
        "#pragma once\n"
        "#define ESP_LOGI(tag, fmt, ...) ((void)0)\n"
        "#define ESP_LOGW(tag, fmt, ...) ((void)0)\n"
        "#define ESP_LOGE(tag, fmt, ...) ((void)0)\n"
        "#define ESP_LOGD(tag, fmt, ...) ((void)0)\n",
        encoding="utf-8",
    )
    (inc_dir / "esp_heap_caps.h").write_text(
        "#pragma once\n"
        "#include <stdlib.h>\n"
        "#define MALLOC_CAP_SPIRAM 1\n"
        "#define MALLOC_CAP_8BIT 2\n"
        "#define MALLOC_CAP_INTERNAL 4\n"
        "#define heap_caps_malloc(s, c) malloc(s)\n"
        "#define heap_caps_calloc(n, s, c) calloc(n, s)\n"
        "#define heap_caps_realloc(p, s, c) realloc(p, s)\n"
        "#define heap_caps_free(p) free(p)\n"
        "static inline size_t heap_caps_get_free_size(uint32_t c) { (void)c; return 24 * 1024 * 1024; }\n",
        encoding="utf-8",
    )
    (inc_dir / "esp_system.h").write_text("#pragma once\nvoid esp_restart(void);\n", encoding="utf-8")
    (inc_dir / "esp_timer.h").write_text("#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n", encoding="utf-8")
    (inc_dir / "esp_crt_bundle.h").write_text(
        "#pragma once\nstatic inline int esp_crt_bundle_attach(void *c) { (void)c; return 0; }\n",
        encoding="utf-8",
    )
    (inc_dir / "esp_http_client.h").write_text(
        "#pragma once\n"
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n"
        "#include \"esp_err.h\"\n"
        "typedef void *esp_http_client_handle_t;\n"
        "typedef enum { HTTP_METHOD_GET = 0 } esp_http_client_method_t;\n"
        "typedef enum { HTTP_EVENT_ON_DATA = 1, HTTP_EVENT_ON_HEADER = 2 } esp_http_client_event_id_t;\n"
        "typedef struct { esp_http_client_event_id_t event_id; void *data; int data_len; void *user_data; const char *header_key; const char *header_value; } esp_http_client_event_t;\n"
        "typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t *evt);\n"
        "typedef struct { const char *url; esp_http_client_method_t method; int timeout_ms; int buffer_size; int buffer_size_tx; int (*crt_bundle_attach)(void *); http_event_handle_cb event_handler; void *user_data; int max_redirection_count; bool disable_auto_redirect; bool skip_cert_common_name_check; } esp_http_client_config_t;\n"
        "static inline esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c) { (void)c; return NULL; }\n"
        "static inline esp_err_t esp_http_client_open(esp_http_client_handle_t h, int w) { (void)h; (void)w; return ESP_FAIL; }\n"
        "static inline int64_t esp_http_client_fetch_headers(esp_http_client_handle_t h) { (void)h; return -1; }\n"
        "static inline int esp_http_client_read(esp_http_client_handle_t h, char *b, int l) { (void)h; (void)b; (void)l; return 0; }\n"
        "static inline esp_err_t esp_http_client_close(esp_http_client_handle_t h) { (void)h; return ESP_OK; }\n"
        "static inline esp_err_t esp_http_client_perform(esp_http_client_handle_t h) { (void)h; return ESP_FAIL; }\n"
        "static inline int esp_http_client_get_status_code(esp_http_client_handle_t h) { (void)h; return -1; }\n"
        "static inline int64_t esp_http_client_get_content_length(esp_http_client_handle_t h) { (void)h; return 0; }\n"
        "static inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t h) { (void)h; return ESP_OK; }\n",
        encoding="utf-8",
    )
    (inc_dir / "esp_netif.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        "#include \"esp_err.h\"\n"
        "typedef struct { uint32_t addr; } esp_ip4_addr_t;\n"
        "typedef struct { esp_ip4_addr_t ip; esp_ip4_addr_t netmask; esp_ip4_addr_t gw; } esp_netif_ip_info_t;\n"
        "typedef struct { struct { esp_ip4_addr_t ip4; } u_addr; } esp_ip_addr_t;\n"
        "typedef struct { esp_ip_addr_t ip; } esp_netif_dns_info_t;\n"
        "typedef enum { ESP_NETIF_DNS_MAIN = 0, ESP_NETIF_DNS_BACKUP = 1 } esp_netif_dns_type_t;\n"
        "typedef void esp_netif_t;\n"
        "#define IPSTR \"%d.%d.%d.%d\"\n"
        "#define IP2STR(ip) (int)((ip)->addr & 0xFF), (int)(((ip)->addr >> 8) & 0xFF), (int)(((ip)->addr >> 16) & 0xFF), (int)(((ip)->addr >> 24) & 0xFF)\n"
        "esp_netif_t *esp_netif_get_handle_from_ifkey(const char *k);\n"
        "esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *ip);\n"
        "esp_err_t esp_netif_get_dns_info(esp_netif_t *n, esp_netif_dns_type_t t, esp_netif_dns_info_t *d);\n",
        encoding="utf-8",
    )
    (inc_dir / "esp_wifi.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        "#include \"esp_err.h\"\n"
        "typedef enum { WIFI_IF_STA = 0 } wifi_interface_t;\n"
        "typedef struct { uint8_t bssid[6]; uint8_t ssid[33]; uint8_t primary; int8_t rssi; } wifi_ap_record_t;\n"
        "esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap);\n"
        "esp_err_t esp_wifi_get_mac(wifi_interface_t ifx, uint8_t mac[6]);\n",
        encoding="utf-8",
    )
    (inc_dir / "bsp" / "esp-bsp.h").write_text(
        "#pragma once\n"
        "#include <stdbool.h>\n"
        "#include \"lvgl.h\"\n"
        "static inline bool bsp_display_lock(unsigned ms) { (void)ms; return true; }\n"
        "static inline void bsp_display_unlock(void) {}\n"
        "static inline lv_indev_t *bsp_display_get_input_dev(void) { return NULL; }\n",
        encoding="utf-8",
    )
    (inc_dir / "freertos" / "FreeRTOS.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        "typedef int BaseType_t;\n"
        "typedef unsigned int UBaseType_t;\n"
        "typedef uint32_t TickType_t;\n"
        "typedef uint32_t configSTACK_DEPTH_TYPE;\n"
        "typedef void *TaskHandle_t;\n"
        "typedef void *SemaphoreHandle_t;\n"
        "typedef void (*TaskFunction_t)(void *);\n"
        "#define pdPASS 1\n"
        "#define pdTRUE 1\n"
        "#define pdFALSE 0\n"
        "#define portMAX_DELAY 0xFFFFFFFFu\n"
        "#define pdMS_TO_TICKS(ms) (ms)\n",
        encoding="utf-8",
    )
    (inc_dir / "freertos" / "semphr.h").write_text(
        "#pragma once\n"
        "#include \"freertos/FreeRTOS.h\"\n"
        "static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)1; }\n"
        "static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)s; (void)t; return pdTRUE; }\n"
        "static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }\n",
        encoding="utf-8",
    )
    (inc_dir / "freertos" / "task.h").write_text(
        "#pragma once\n"
        "#include \"freertos/FreeRTOS.h\"\n"
        "BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out, BaseType_t core);\n"
        "BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out, BaseType_t core, uint32_t caps);\n"
        "static inline BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out) { return xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, 0); }\n"
        "void vTaskDelete(TaskHandle_t t);\n"
        "void vTaskDeleteWithCaps(TaskHandle_t t);\n"
        "static inline void vTaskDelay(TickType_t t) { (void)t; }\n",
        encoding="utf-8",
    )
    (inc_dir / "freertos" / "idf_additions.h").write_text("#pragma once\n#include \"freertos/task.h\"\n", encoding="utf-8")
    (inc_dir / "miniz.h").write_text(
        "#pragma once\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n"
        "#include <zlib.h>\n"
        "#define TINFL_FLAG_PARSE_ZLIB_HEADER 1\n"
        "#define TINFL_DECOMPRESS_MEM_TO_MEM_FAILED ((size_t)-1)\n"
        "static inline size_t tinfl_decompress_mem_to_mem(void *dst, size_t dst_sz, const void *src, size_t src_sz, int flags) {\n"
        "    (void)flags;\n"
        "    uLongf out_len = (uLongf)dst_sz;\n"
        "    if (uncompress((Bytef *)dst, &out_len, (const Bytef *)src, (uLong)src_sz) != Z_OK) return TINFL_DECOMPRESS_MEM_TO_MEM_FAILED;\n"
        "    return (size_t)out_len;\n"
        "}\n",
        encoding="utf-8",
    )
    (inc_dir / "driver" / "jpeg_decode.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        "#include <stddef.h>\n"
        "#include \"esp_err.h\"\n"
        "typedef void *jpeg_decoder_handle_t;\n"
        "typedef enum { JPEG_DOWN_SAMPLING_YUV444 = 0, JPEG_DOWN_SAMPLING_YUV422 = 1, JPEG_DOWN_SAMPLING_YUV420 = 2 } jpeg_down_sampling_type_t;\n"
        "typedef struct { uint32_t width; uint32_t height; jpeg_down_sampling_type_t sample_method; } jpeg_decode_picture_info_t;\n"
        "typedef enum { JPEG_DEC_ALLOC_INPUT_BUFFER = 0, JPEG_DEC_ALLOC_OUTPUT_BUFFER = 1 } jpeg_dec_buf_dir_t;\n"
        "typedef struct { jpeg_dec_buf_dir_t buffer_direction; } jpeg_decode_memory_alloc_cfg_t;\n"
        "typedef struct { int timeout_ms; } jpeg_decode_engine_cfg_t;\n"
        "typedef enum { JPEG_DECODE_OUT_FORMAT_RGB565 = 0 } jpeg_dec_out_fmt_t;\n"
        "typedef enum { JPEG_DEC_RGB_ELEMENT_ORDER_BGR = 0, JPEG_DEC_RGB_ELEMENT_ORDER_RGB = 1 } jpeg_dec_rgb_order_t;\n"
        "typedef enum { JPEG_YUV_RGB_CONV_STD_BT601 = 0 } jpeg_yuv_rgb_conv_std_t;\n"
        "typedef struct { jpeg_dec_out_fmt_t output_format; jpeg_dec_rgb_order_t rgb_order; jpeg_yuv_rgb_conv_std_t conv_std; } jpeg_decode_cfg_t;\n"
        "static inline esp_err_t jpeg_decoder_get_info(const uint8_t *b, uint32_t s, jpeg_decode_picture_info_t *i) { (void)b; (void)s; (void)i; return ESP_FAIL; }\n"
        "static inline void *jpeg_alloc_decoder_mem(size_t s, const jpeg_decode_memory_alloc_cfg_t *c, size_t *cap) { (void)s; (void)c; if (cap) *cap = 0; return NULL; }\n"
        "static inline esp_err_t jpeg_new_decoder_engine(const jpeg_decode_engine_cfg_t *c, jpeg_decoder_handle_t *h) { (void)c; (void)h; return ESP_FAIL; }\n"
        "static inline esp_err_t jpeg_decoder_process(jpeg_decoder_handle_t h, const jpeg_decode_cfg_t *c, const uint8_t *in, uint32_t in_s, uint8_t *out, uint32_t out_s, uint32_t *w) { (void)h; (void)c; (void)in; (void)in_s; (void)out; (void)out_s; (void)w; return ESP_FAIL; }\n"
        "static inline esp_err_t jpeg_del_decoder_engine(jpeg_decoder_handle_t h) { (void)h; return ESP_OK; }\n",
        encoding="utf-8",
    )
    (inc_dir / "jpeg_decoder.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        "#include <stddef.h>\n"
        "#include \"esp_err.h\"\n"
        "typedef enum { JPEG_IMAGE_FORMAT_RGB565 = 0 } esp_jpeg_fmt_t;\n"
        "typedef enum { JPEG_IMAGE_SCALE_0 = 0, JPEG_IMAGE_SCALE_1_2 = 1, JPEG_IMAGE_SCALE_1_4 = 2, JPEG_IMAGE_SCALE_1_8 = 3 } esp_jpeg_image_scale_t;\n"
        "typedef struct { uint8_t *indata; uint32_t indata_size; uint8_t *outbuf; uint32_t outbuf_size; esp_jpeg_fmt_t out_format; esp_jpeg_image_scale_t out_scale; struct { int swap_color_bytes; } flags; } esp_jpeg_image_cfg_t;\n"
        "typedef struct { uint32_t width; uint32_t height; uint32_t output_len; } esp_jpeg_image_output_t;\n"
        "static inline esp_err_t esp_jpeg_get_image_info(const esp_jpeg_image_cfg_t *c, esp_jpeg_image_output_t *o) { (void)c; (void)o; return ESP_FAIL; }\n"
        "static inline esp_err_t esp_jpeg_decode(const esp_jpeg_image_cfg_t *c, esp_jpeg_image_output_t *o) { (void)c; (void)o; return ESP_FAIL; }\n",
        encoding="utf-8",
    )


def build_lvgl(build_dir: Path) -> Path:
    lib = build_dir / "liblvgl.a"
    if lib.is_file():
        return lib
    flags = (
        "-DLV_USE_TINY_TTF=1 "
        "-DLV_TINY_TTF_FILE_SUPPORT=0 "
        "-DLV_COLOR_DEPTH=32 "
        "-DLV_MEM_SIZE=16777216 "
        "-DLV_FONT_MONTSERRAT_14=1 "
        "-DLV_FONT_MONTSERRAT_16=1 "
        "-DLV_FONT_MONTSERRAT_20=1 "
        "-DLV_FONT_MONTSERRAT_24=1"
    )
    subprocess.run(
        [
            "cmake", "-S", str(LVGL_DIR), "-B", str(build_dir),
            "-DLV_CONF_SKIP=ON",
            f"-DCMAKE_C_FLAGS={flags}",
            "-DCONFIG_LV_BUILD_DEMOS=OFF",
            "-DCONFIG_LV_BUILD_EXAMPLES=OFF",
        ],
        check=True,
    )
    subprocess.run(["cmake", "--build", str(build_dir), "--target", "lvgl", "--parallel", "8"], check=True)
    return lib


def sheet_svg(theme: tuple[str, ...], captures: Path) -> str:
    slug, label, background, ink, muted, accent = theme
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" '
        f'width="{SHEET_W}" height="{SHEET_H}" viewBox="0 0 {SHEET_W} {SHEET_H}">',
        f"<title>Gadget3000 — {escape(label)} interface contact sheet</title>",
        f'<rect width="100%" height="100%" fill="{background}"/>',
        f'<g font-family="Inter, Helvetica Neue, Arial, sans-serif" fill="{ink}">',
        f'<text x="{MARGIN}" y="98" font-size="60" font-weight="700">Gadget3000</text>',
        f'<text x="{MARGIN}" y="150" font-size="28" fill="{muted}">Interface contact sheet · M5Stack Tab5 (ESP32-P4)</text>',
        f'<rect x="{SHEET_W - MARGIN - 316}" y="50" width="316" height="52" fill="{accent}"/>',
        f'<text x="{SHEET_W - MARGIN - 292}" y="85" font-size="24" font-weight="700" fill="#ffffff">{escape(label)}</text>',
        f'<text x="{SHEET_W - MARGIN}" y="150" text-anchor="end" font-size="24" fill="{muted}">'
        f'1280 × 720 · Mock data · {len(SCREENS)} views</text>',
        f'<path d="M {MARGIN} 178 H {SHEET_W - MARGIN}" stroke="{muted}" stroke-opacity="0.25"/>',
    ]
    for index, title in enumerate(SCREENS):
        x = MARGIN + (index % 2) * (SCREEN_W + GUTTER)
        y = HEADER + (index // 2) * (CAPTION + SCREEN_H + ROW_GAP)
        rgba = (captures / f"{slug}-{index}.rgba").read_bytes()
        png = rgba_to_png(rgba, SCREEN_W, SCREEN_H)
        encoded = base64.b64encode(png).decode("ascii")
        parts.extend((
            f'<text x="{x}" y="{y + 30}" font-size="22" font-family="JetBrains Mono, monospace" fill="{muted}">{index + 1:02}</text>',
            f'<text x="{x + 56}" y="{y + 30}" font-size="30" font-weight="700">{escape(title)}</text>',
            f'<rect x="{x - 1}" y="{y + CAPTION - 1}" width="{SCREEN_W + 2}" height="{SCREEN_H + 2}" '
            f'fill="none" stroke="{muted}" stroke-opacity="0.32"/>',
            f'<image x="{x}" y="{y + CAPTION}" width="{SCREEN_W}" height="{SCREEN_H}" '
            f'xlink:href="data:image/png;base64,{encoded}"/>',
        ))
    parts.extend((
        f'<text x="{MARGIN}" y="{SHEET_H - 38}" font-size="22" fill="{muted}">'
        "Rendered directly from Gadget3000 LVGL C sources &amp; embedded TrueType fonts · Mock local data</text>",
        "</g></svg>",
    ))
    return "\n".join(parts)


def main() -> None:
    cjson_c = next((p for p in CJSON_CANDIDATES if p.is_file()), None)
    if not cjson_c:
        raise SystemExit("cJSON.c not found in ESP-IDF; set IDF_PATH")
    cjson_inc = cjson_c.parent

    lvgl_build = ROOT / "build" / "sim_lvgl"
    lvgl_lib = build_lvgl(lvgl_build)

    with tempfile.TemporaryDirectory(prefix="g3k-contact-") as td:
        tmp = Path(td)
        sd_root = tmp / "mock_sd"
        inc_dir = tmp / "stubs"
        cap_dir = tmp / "captures"
        cap_dir.mkdir(parents=True, exist_ok=True)

        populate_mock_sd(sd_root)
        write_esp_stubs(inc_dir, sd_root)

        sim_bin = tmp / "preview_sim"
        sources = [
            ROOT / "tools" / "sim" / "preview_sim.c",
            ROOT / "tools" / "sim" / "netdiag_hook.c",
            cjson_c,
            ROOT / "main" / "core" / "theme.c",
            ROOT / "main" / "ui" / "ui_status_icons.c",
            ROOT / "main" / "ui" / "ui_key_icons.c",
            ROOT / "main" / "ui" / "ui_weather_icons.c",
            ROOT / "main" / "ui" / "ui_shell.c",
            ROOT / "main" / "ui" / "ui_launcher.c",
            ROOT / "main" / "ui" / "ui_editor.c",
            ROOT / "main" / "apps" / "app_markdown.c",
            ROOT / "main" / "apps" / "app_files.c",
            ROOT / "main" / "apps" / "app_todo.c",
            ROOT / "main" / "apps" / "app_weather.c",
            ROOT / "main" / "apps" / "app_dict.c",
            ROOT / "main" / "apps" / "app_calendar.c",
            ROOT / "main" / "apps" / "app_calc.c",
            ROOT / "main" / "apps" / "app_timer.c",
        ]
        cmd = [
            "cc", "-O2", "-std=gnu11", "-Wno-deprecated-declarations",
            "-DLV_CONF_SKIP",
            "-DLV_USE_TINY_TTF=1",
            "-DLV_TINY_TTF_FILE_SUPPORT=0",
            "-DLV_COLOR_DEPTH=32",
            "-DLV_MEM_SIZE=16777216",
            "-DLV_FONT_MONTSERRAT_14=1",
            "-DLV_FONT_MONTSERRAT_16=1",
            "-DLV_FONT_MONTSERRAT_20=1",
            "-DLV_FONT_MONTSERRAT_24=1",
            f"-I{inc_dir}",
            f"-I{ROOT / 'main'}",
            f"-I{cjson_inc}",
            f"-I{LVGL_DIR}",
            f"-I{LVGL_DIR / 'include'}",
            f"-I{LVGL_DIR / 'include' / 'lvgl'}",
            *[str(s) for s in sources],
            str(lvgl_lib),
            "-lm", "-lz",
            "-o", str(sim_bin),
        ]
        print("[*] Compiling preview_sim...", flush=True)
        subprocess.run(cmd, check=True)

        print("[*] Rendering 10 views x 2 themes (Gray & Aqua)...", flush=True)
        env = dict(os.environ, TZ="CST-8")
        for theme in THEMES:
            subprocess.run([str(sim_bin), str(ROOT / "assets" / "fonts"), str(cap_dir), theme[0]], check=True, env=env)

        OUT_DIR.mkdir(parents=True, exist_ok=True)
        for theme in THEMES:
            svg_path = tmp / f"sheet-{theme[0]}.svg"
            png_path = OUT_DIR / f"ui-{theme[0]}.png"
            svg_path.write_text(sheet_svg(theme, cap_dir), encoding="utf-8")
            subprocess.run(["rsvg-convert", "-o", str(png_path), str(svg_path)], check=True)
            print(f"[+] Wrote {png_path} ({SHEET_W} x {SHEET_H})", flush=True)


if __name__ == "__main__":
    main()
