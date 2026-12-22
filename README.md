# ESP Room Remote CBD (`ES3C40P`)

ESP-IDF + ESP-Matter + LVGL v9 touch firmware for the **LCDWIKI ES3C40P** (4.0" `320×480` IPS capacitive touch display on `ESP32-S3-N16R8`), ported from `esp_sonos_remote`.

## Overview & Features

- **Sonos Local UPnP/SOAP Remote**: SSDP room discovery, Play/Pause, Prev/Next, Shuffle, Mute, responsive optimistic Volume slider/step control (`120 ms` debounce / `1200 ms` poll holdoff), Room selector & Group/Solo volume toggle, and Sonos Favorites (`FV:2`) browser.
- **Full-Screen Album Artwork**: Asynchronous background pipeline (`artwork_mgr`) fetches artwork from **artist + track name** via **Apple iTunes Search API** (`480×480`) → **Deezer Search API** (`500×500`) → **Sonos `upnp:albumArtURI`** → deterministic gradient fallback, decoded via ESP32-S3 ROM `tjpgd` into a 4-slot 8 MB OPI PSRAM LRU cache. Artwork is rendered with **short-side aspect-fit (uncropped full image)** centered on screen, with long-side margins smoothly faded from the image's smoothed edge color to pure black (`#000000`) using 2×2 Bayer dithering.
- **Standalone On-Device Touch Settings**: Built-in Wi-Fi AP scanner, on-screen password keyboard with live connect & rollback (no phone/PC required), Sonos settings, 4-way screen rotation (`0°/90°/180°/270°`), PWM brightness & playback-dim controls, AC IPv4 numeric keypad, system diagnostics, and an optional on-demand SoftAP portal (`RoomRemote-Setup`, `192.168.4.1`).
- **Dual Matter Smart Plug Control with Strict Safety Guards**:
  - **Node 1 — Mac Pro Power**: **Strictly OFF → ON one-way only** (enforced across 4 independent layers; OFF/Toggle impossible from UI, controller, Matter dispatch, or CHIP shell).
  - **Node 2 — Circulator**: **Bidirectional ON / OFF**, plus optional **ECHONET Lite** Home AC (`0x013001`, UDP `3610`) linkage triggered **only on confirmed state transitions (`OFF↔ON`, 3 consecutive polls)** — initial boot sync updates the badge only without sending a command.
  - **Accidental-Press Prevention**: Every plug button requires a **continuous hold ≥ 1.0 s (`1000 ms`)**; taps/holds `< 1.0 s` or slide-outs are silently ignored.
- **4bpp Anti-Aliased Japanese Font Pack**: XIP flash-mapped `EPDF v2` (`Noto Sans CJK JP` 16px / 20px / 26px Bold) stored in a dedicated `4 MB` `fonts` partition with Montserrat fallback for `LV_SYMBOL_*` icons and a per-font 256-slot O(1) PSRAM glyph/bitmap cache for smooth scrolling.

---

## Hardware Specifications & Verified ES3C40P Pinout

- **Board**: LCDWIKI **ES3C40P** (`ESP32-S3-N16R8`: 240 MHz dual-core LX7, 16 MB QIO Flash @ 80 MHz, 8 MB Octal PSRAM @ 80 MHz)
- **Console / Flash**: Native USB-Serial/JTAG (`/dev/ttyACM*`, `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`)

| Subsystem | Signal | GPIO | Notes |
| :--- | :--- | :--- | :--- |
| **Display (`ST7796S`, `320×480` IPS)** | `CS / MOSI / SCLK / MISO` | `10 / 11 / 12 / 13` | `SPI2_HOST` @ 40 MHz, BGR order, IPS color inversion ON |
| | `DC (RS)` | `46` | Strapping pin (weak pull-down at reset) |
| | `RST` | `NC (-1)` | Tied to board `CHIP_PU` / RC reset |
| | `BL` | `45` | `VDD_SPI` strapping pin; Active-HIGH LEDC PWM (5 kHz, 10-bit), enabled last in boot |
| **Touch (`FT6336U`, I2C `0x38`)** | `SCL / SDA / INT / RST` | `15 / 16 / 17 / 18` | Shared `I2C_NUM_0` @ 400 kHz via IDF v5 `driver/i2c_master.h` |
| **Quiescent Unused Peripherals** | `AUDIO_PA_EN` | `1` | FM8002E amp shutdown (Active-LOW enable) — driven **HIGH** at early boot to mute speaker |
| | `RGB_LED` | `42` | WS2812 data — driven **LOW** at early boot |
| **Reserved / Off-Limits** | Flash / OPI PSRAM / USB | `26–32` / `33–37` / `19–20` | Internal QSPI Flash, Octal PSRAM, native USB-Serial/JTAG |

---

## Touch UI Overview (LVGL v9)

A persistent 4-tab bottom dock navigates between views (first boot with no saved Wi-Fi automatically opens **Settings → Wi-Fi**):

1. **`Playing` (Now Playing)**:
   - Edge-to-edge full-screen album artwork with adaptive Portrait (`320×480`) and Landscape (`480×320`) layouts.
   - Tap the top Room pill to switch rooms (2-column grid in landscape), toggle `GRP/SOLO` volume, or rescan; tap the center artwork to toggle unobstructed ambient view (**immediately hides the bottom navigation bar** too).
   - **Auto-Dim / Sleep & Ambient Artwork Mode**: After `sleep_sec` idle while playing (or when tapping the artwork area), smoothly fades PWM to `play_brightness` and switches to pure full-screen artwork with a **top date & 12-hour clock bar** (`Tuesday, 22 December` in landscape / `Tue, 22 Dec` in portrait, synced via SNTP `JST-9`) and minimal bottom title/artist overlay (`DISP_DIM`, no numeric volume text). Long track titles scroll smoothly at a constant `15 px/s` using a single 48-line atomic DMA buffer on Core 1, and artist/album metadata is capped at 2 lines with ellipsis (`...`). When paused/stopped, turns backlight off (`DISP_OFF`). The **first waking touch is absorbed** until release so underlying buttons are never triggered.
2. **`Favs` (Sonos Favorites)**: Scrollable `56 px` touch list of Sonos Favorites (`FV:2`) with active highlight and refresh button.
3. **`Plugs` (Smart Plugs)** — zero-scroll layout (side-by-side 2 columns in landscape, stacked 2 rows in portrait):
   - **Card 1 — Node 1 (Mac Pro)**: Amber-badged **`ON ONLY`** card with a single **`ON`** button.
   - **Card 2 — Node 2 (Circulator)**: Separate **`ON`** and **`OFF`** buttons + live ECHONET Lite AC state badge.
   - All buttons require `>= 1000 ms` continuous press (animated 20 ms progress fill, slide-out/defocus cancels, `1500 ms` post-fire cooldown). Starting a swipe gesture cancels any active hold immediately.
4. **`Setup` (Standalone Settings)** — zero-scroll layouts (2 columns in landscape, compact 1 column in portrait; only the dynamic Wi-Fi AP list scrolls when crowded):
   - **Wi-Fi**: Async AP scan, UTF-8 SSID list, on-screen password keyboard, live connect & NVS save (with rollback on failure), Forget Wi-Fi, and optional `RoomRemote-Setup` SoftAP portal toggle.
   - **Sonos**: Room selector, Rescan, Group/Solo volume, Volume step (`1–10`), Shuffle.
   - **Display**: 4-way rotation (`0°/90°/180°/270°`, instant relayout & artwork resize), Active Brightness (`10–100%`), Playback Dim (`0–100%` with live drag preview), Auto-Sleep (`Off / 15s / 30s / 45s / 60s / 2m / 5m` in 2×4 grid in landscape).
   - **Plugs & AC**: Node 1/Node 2 pairing info and custom **IPv4 Numeric Keypad** for ECHONET Lite AC IP.
   - **Info**: Wi-Fi/IP/RSSI/MAC, Sonos status, free internal SRAM & PSRAM, artwork cache stats, Matter/AC status, and uptime.

### Touch Gestures

- **Horizontal Swipe (X-axis)**: Cycles through the entire UI as a loop:
  `Playing ↔ Favs ↔ Plugs ↔ Setup (Wi-Fi ↔ Sonos ↔ Disp ↔ Plugs ↔ Info) ↔ Playing`
  (Swiping right from `Playing` jumps directly to `Setup → Info`; swiping left from `Info` returns to `Playing`.)
- **Vertical Drag (Y-axis)**:
  - **While Playing**: Adjusts **Sonos Volume** (damped to **±20% max** across the full screen height in both portrait and landscape to prevent accidental loud spikes).
  - **While Stopped / Paused**: Adjusts **Active Brightness** (`10–100%`, persisted to NVS on release).
  - Automatically disabled on scrollable list screens (`Favs`, `Setup → Wi-Fi`) and inside modals/sliders/switches/keyboards.
  - On `Plugs`, starting a drag cancels any in-progress 1 s hold immediately so gestures take priority safely.

---

## Matter Smart Plug Safety & CHIP Shell Reference

> **CRITICAL SAFETY INVARIANT — SLOT ASSIGNMENT**
> - **Node 1 (`target`, NVS `app_cfg/plug_node_id`) = Mac Pro Power**: **OFF → ON ONE-WAY ONLY.**
>   `OFF` and `TOGGLE` are strictly forbidden and blocked in:
>   1. UI (`main/ui_plugs.c` — only an ON button exists)
>   2. App Controller (`main/app_controller.c` — returns `ESP_ERR_NOT_ALLOWED`)
>   3. Matter API & CHIP thread dispatch (`main/matter_controller.cpp` — triple guard before `GetConnectedDevice` and `invoke::send_request`)
>   4. CHIP Shell (`matter esp target test` — only accepts `on` / `1`; rejects `off` / `toggle`)
> - **Node 2 (`target2`, NVS `app_cfg/plug2_node_id`) = Circulator**: **Bidirectional ON / OFF**, and the **only** slot linked to ECHONET Lite AC power monitoring.

Connect via `idf.py -p /dev/ttyACM0 monitor` (native USB-Serial/JTAG) to use the CHIP shell:

```text
# 1. Commission a Matter Wi-Fi Smart Plug over BLE (example node_id=1 or 2)
matter esp controller pairing ble-wifi <node_id> <ssid> <password> <pin_code> <discriminator>
# Or pair an already-on-network plug with manual/QR setup code:
matter esp controller pairing code <node_id> <setup_payload>

# 2. Bind Node 1 — Mac Pro Power (1-way ON ONLY)
matter esp target set <node_id> [endpoint_id]   # default endpoint_id = 1
matter esp target show
matter esp target test on                       # 'off' and 'toggle' are blocked!
matter esp target clear

# 3. Bind Node 2 — Circulator (ON/OFF + ECHONET Lite AC linked)
matter esp target2 set <node_id> [endpoint_id]  # default endpoint_id = 1
matter esp target2 show
matter esp target2 test <on|off|toggle>
matter esp target2 clear

# 4. ECHONET Lite AC Monitor (strictly controls Node 2 only)
matter esp ac set <ac_ipv4>                     # also editable on touchscreen Setup -> Plugs/AC
matter esp ac show
matter esp ac status
matter esp ac clear
```

---

## 4bpp Japanese Font Pack & Partition Table

`main/jp_fonts.bin` (`3.45 MB`, `EPDF v2`) is pre-generated from `NotoSansCJK-Regular.ttc` and `NotoSansCJK-Bold.ttc` (`jp_16_reg` & `jp_20_reg`: full JIS X 0208 Level 1+2 + ASCII/Latin-1/Kana; `jp_26_bold`: full JIS Level 1 with runtime fallback to `jp_20_reg` for rare Level 2 kanji).

To regenerate `main/jp_fonts.bin` (requires Python 3 + Pillow + Noto Sans CJK JP fonts):

```bash
python3 tools/gen_jp_fonts.py
```

### 16 MB Flash Partition Layout (`partitions.csv`)

| Name | Type | SubType | Offset | Size | Purpose |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `esp_secure_cert` | `0x3F` | — | `0x00D000` | `8 KB` | Matter device attestation certs (encrypted) |
| `nvs` | `data` | `nvs` | `0x010000` | `64 KB` | Wi-Fi, Sonos, UI, Matter fabric & plug NVS |
| `nvs_keys` | `data` | `nvs_keys` | `0x020000` | `4 KB` | NVS encryption keys |
| `phy_init` | `data` | `phy` | `0x021000` | `4 KB` | RF PHY calibration data |
| `fctry` | `data` | `nvs` | `0x022000` | `24 KB` | Matter factory NVS |
| `factory` | `app` | `factory` | `0x030000` | **`5 MB`** (`0x500000`) | Application firmware (~2.54 MB) |
| `fonts` | `data` | `0x40` | `0x530000` | **`4 MB`** (`0x400000`) | XIP-mapped `EPDF v2` 4bpp Japanese font pack (`3.45 MB`) |

---

## Build & Flash Instructions

Requires **ESP-IDF v5.3.x** (`~/esp/esp-idf`) and **ESP-Matter `release/v1.4.2`** (`~/esp/esp-matter`).

```bash
source ~/esp/esp-idf/export.sh
source ~/esp/esp-matter/export.sh

idf.py set-target esp32s3
idf.py build
```

### First-Time Flash (Writes Partition Table, App, and 4 MB `fonts` Partition)

```bash
idf.py -p /dev/ttyACM0 erase-flash flash monitor
```

### Fast Incremental App-Only Flash (Preserves NVS, Matter Pairings & `fonts` Partition)

```bash
idf.py -p /dev/ttyACM0 app-flash monitor
```
