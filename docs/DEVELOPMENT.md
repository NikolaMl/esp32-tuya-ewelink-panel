# Development notes

This document is for working on the firmware itself. It covers how the code is organized, what was
learned about the display, the serial debug console and the helper tools.

> **Language note**: code comments and log messages are in **Serbian** (Latin script); identifiers are
> in English. The user interface is bilingual (English / Serbian), see [Translations](#translations).

- [Architecture](#architecture)
- [Source map](#source-map)
- [Display pipeline and flicker](#display-pipeline-and-flicker)
- [Cameras](#cameras)
- [Serial debug console](#serial-debug-console)
- [Tools](#tools)
- [Web app](#web-app)
- [Translations](#translations)
- [Storage](#storage)
- [Diagnostics](#diagnostics)
- [Testing tips](#testing-tips)

---

## Architecture

```
 core 1: Arduino loop task                         core 0: "cloud" task
 ┌────────────────────────────┐   command queue   ┌──────────────────────────────────┐
 │ LVGL (lv_timer_handler)    │ ────────────────▶ │ Wi-Fi, NTP                       │
 │ ui::update(), popups       │                   │ Tuya OpenAPI   (HMAC-SHA256 sign)│
 │ screen power (dim / off)   │                   │ eWeLink API v2 (OAuth2 tokens)   │
 │ debug console (Serial)     │                   │ polling: 10 s active / 5 min idle│
 └─────────────▲──────────────┘                   └───────────────┬──────────────────┘
               │ reads (revision counters)                        │ writes
               │        ┌──────────────────────────┐              │
               └─────── │ DeviceStore  (g_store)   │ ◀────────────┘
                        └──────────────────────────┘
                                     ▲ reads
                        ┌────────────┴─────────────┐
                        │ core 0: "web" task       │  port 80: phone web app + JSON API,
                        │ (WebServer)              │  eWeLink OAuth callback
                        └──────────────────────────┘
```

- **UI task**: the Arduino `loop()` on core 1. It runs LVGL, reads touch, calls `ui::update()`,
  manages the backlight and polls the debug console. It **never waits for the network**; it only puts
  requests on the cloud task's queue (`cloud::requestSet`, `requestCover`, `requestThermostat`,
  `requestAlarm`).
- **Cloud task**: `net/cloud_task.cpp`, core 0, priority 3. It runs Wi-Fi, NTP and polling for both
  clouds, and executes commands.
  - **Optimistic UI**: a command marks the device as `pending` with a short "hold", so the next
    refresh doesn't flip the tile back. The real state is confirmed ~4 s later
    (`CONFIRM_AFTER_CMD_MS`).
  - **Activity**: "active" means within 90 s after the last touch (`ACTIVE_WINDOW_MS`). Going from
    idle to active triggers an immediate refresh.
  - Devices **disabled** in the app are skipped everywhere: no commands, no spec/log queries, no
    alerts.
- **Web task**: `net/web_portal.cpp`, core 0, priority 2. It serves the single-page phone app and its
  JSON API. Anything that must run on the UI side, such as running a scene that may need the alarm
  PIN, is handed over as a request.
- **DeviceStore**: `model/device_store.*` holds the shared state (switches, sensors, covers,
  thermostats, door/motion sensors, smoke detectors, alarm hubs, cloud status) behind a mutex.
  - Every change bumps `revision()`; a change in the set of devices also bumps `layoutRevision()`.
  - The UI rebuilds only when a revision changes, and only the parts whose signature changed. This
    matters a lot for flicker (see below).
- **CloudProvider**: `net/cloud_provider.h` is the common interface for `TuyaClient` and
  `EWeLinkClient` (`fetch`, `setSwitch`, …). Each client owns one keep-alive `HttpsSession`, which
  avoids a ~1 s TLS handshake per command.

## Source map

| Path | What it is |
|---|---|
| `src/main.cpp` | `setup()` / `loop()`, screen power (awake → dim → off; stays awake during alarm/smoke), boot diagnostics |
| `src/board/display.*` | ESP-IDF RGB panel + LVGL display glue (DIRECT mode, double buffer, VSYNC), redraw log, live PCLK change |
| `src/board/touch_gt911.*` | Minimal GT911 I²C driver (polled, no INT pin) |
| `src/model/device_store.*` | Shared device state with revisions, optimistic command state |
| `src/model/settings.*` | NVS-backed settings: Wi-Fi, cloud keys, layout, pages, disabled devices, screen timeouts, alarm PIN hash, per-boot web PIN |
| `src/model/scenes.*` | Scenes (`/scenes.json` in LittleFS), max 16 × 32 actions |
| `src/model/cameras.*` | Dahua camera list (NVS), max 8 |
| `src/model/*.h` | Device models and display helpers: `switch_info`, `cover`, `sensor`, `thermostat`, `binary_sensor`, `smoke`, `alarm`, `device_group` |
| `src/net/cloud_task.*` | Network task: Wi-Fi, NTP, polling, command queue, demo mode |
| `src/net/tuya_client.*` | Tuya OpenAPI: token, signing, device parsing, commands, specifications, DP logs |
| `src/net/ewelink_client.*` | eWeLink API v2: OAuth URL, code exchange, token refresh, devices, commands |
| `src/net/https_session.*` | Keep-alive HTTPS client with the ESP-IDF CA bundle |
| `src/net/camera_stream.*` | Camera tasks: HTTP reader and JPEG decoder (see [Cameras](#cameras)) |
| `src/net/http_digest.*` | HTTP Digest login (MD5 / SHA-256) |
| `src/net/web_portal.*` | Web server, PIN check and lockout, JSON API, photo upload, eWeLink OAuth endpoints |
| `src/net/web_app_html.h` | The whole phone web app (HTML + CSS + JS) as one raw string literal |
| `src/ui/ui.*` | Screen manager, device list (tiles by group), scene execution |
| `src/ui/home_screen.*` | Photo home screen: pages, markers, edit mode, clock, padlock |
| `src/ui/background.*` | Page photos: LittleFS / embedded image → PSRAM buffers, gentle flash reads |
| `src/ui/thermo_popup.*`, `cover_popup.*`, `scenes_popup.*` | Pop-ups over any screen: thermostat, blind, all scenes |
| `src/ui/camera_view.*` | One camera full screen, and the page with all cameras |
| `src/ui/clock_screen.*` | Full-screen clock shown when the panel is not in use (brightness and night hours: `BACKLIGHT_CLOCK*`, `CLOCK_NIGHT_*` in `config.h`) |
| `src/ui/alarm_screen.*`, `pin_prompt.*` | Alarm hub screen and PIN keypad |
| `src/ui/smoke_alert.*` | Full-screen smoke warning on `lv_layer_top` |
| `src/ui/settings_screen.*` | **Settings**: Wi-Fi, Tuya, eWeLink, Devices, Alarm, Web (QR, language) |
| `src/ui/theme.*`, `src/ui/fonts/` | Colours and TinyTTF Montserrat fonts (Serbian Latin + Cyrillic), generated with `tools/bin2c.py` |
| `src/ui/lv_mem_psram.c` | LVGL heap in PSRAM |
| `src/util/crypto.*` | SHA-256 / HMAC-SHA256 (hex, base64), URL encoding, random strings (mbedTLS) |
| `src/util/h264.*` | H.264 Baseline decoder (wrapper around `lib/tinyh264`) and YUV → RGB565 with scaling |
| `src/util/i18n.*` | Interface language and the `TR("srpski", "English")` macro |
| `src/util/restart.*` | Delayed restart (used to apply a language change) |
| `src/util/selftest.*` | Boot-time check of the signing code against known test vectors (`[selftest] SVE OK`) |
| `src/debug/console.*` | Serial debug console (below) |

## Display pipeline and flicker

| | |
|---|---|
| Panel | 800×480 RGB565 over a 16-bit parallel RGB bus (`esp_lcd_panel_rgb`) |
| Framebuffers | **two** full framebuffers in PSRAM, allocated by `display.cpp` (the driver runs with `no_fb`) |
| LVGL | 9.2.2 in `LV_DISPLAY_RENDER_MODE_DIRECT`. LVGL draws straight into the back buffer; when a frame is done it is written back from the cache to PSRAM, and the panel switches to it at the start of the next frame, so there is no tearing. |
| Bounce buffer | `LCD_H_RES * 10` pixels in internal RAM. LCD DMA reads from it, and a second DMA channel (GDMA, memory to memory) refills it from PSRAM. |
| Pixel clock | **14 MHz** (~34 Hz) instead of the stock 16 MHz, to reduce PSRAM pressure (`LCD_PCLK_HZ`; try live with `pclk N`) |
| Photos | each page photo is a 768 KB RGB565 buffer in PSRAM, drawn as an LVGL image |

There are two bounce buffers: while one is sent (0.59 ms at 14 MHz), the other is refilled. If a refill
starts more than one period late, you see **dashes, horizontal shifts or flicker**. Three causes were found
and fixed; keep them in mind when changing UI or display code. The **`lcd`** console command shows
whether any refill was late.

### 1. Late refills and the driver's buffer mix-up

Short horizontal dashes stayed in the same place for seconds on every screen, even on the static clock.

- **Driver bug** (ESP-IDF 5.5.5, [esp-idf #19070](https://github.com/espressif/esp-idf/issues/19070)): after
  one missed DMA interrupt the driver refills the wrong bounce buffer, the one being sent, in every
  frame until another interrupt is missed. `onBounce()` in `display.cpp` ignores the buffer the driver
  passes and picks it from the chunk number. It also detects a missed interrupt from the CPU cycle
  counter and skips the lost chunk, so the picture recovers in the next frame.
- **Slow refills**: the driver copies with the CPU through the data cache. With cameras and TLS
  running, one copy took up to 0.8 ms instead of 0.04 ms. Now GDMA copies it (0.2 ms, at most 0.45 ms under
  load) and the interrupt only starts the transfer. Decoding camera pictures also got faster, because the
  cache is no longer filled with framebuffer data.

GDMA reads PSRAM directly, so a finished frame has to be written back from the cache first
(`esp_cache_msync` in `flushCb`).

### 2. Large redraws over the photo

Redrawing a big area over a PSRAM photo takes about 250 ms of heavy PSRAM traffic. Doing that
repeatedly (for example on every 10 s refresh) shows up as flicker. Common LVGL traps:

- `lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN)` on an object that is **already visible** still
  invalidates it.
- `lv_obj_move_foreground()` invalidates the object even if it is already on top.
- Re-setting a label to the same text, or rebuilding a whole list when one value changed.

That's why the code uses guards like `setVisible()` (change only if different), `setText()` (compare
first) and per-section signatures in `ui.cpp`. Use the **`rf`** console command to log every redraw
with its pixel count, area count and duration. A full-screen redraw every 10 s means something is
invalidating too much.

### 3. Flash access with the cache disabled

While the SPI flash is read or written, the CPU cache is disabled. Code and data that are not in
internal RAM then stall, including the bounce-buffer refill. The Arduino-ESP32 build here does not use
`CONFIG_LCD_RGB_ISR_IRAM_SAFE`, so long flash operations starve the ISR.

- The Arduino `File` API reads through a 4 KB stdio buffer, which means 4 KB flash reads. That was
  enough to cause dashes while a photo loaded.
- **Fix** (`ui/background.cpp`): photos are read with POSIX `open()`/`read()` in **512 B** pieces
  (`readGently`), so each cache-off window stays short. File existence is cached (`stat` once). When
  the phone asks for a photo that is already in PSRAM, it is served from memory instead of flash.
- **Flash writes** (photo upload, saving layout or scenes, NVS) can still cause a brief glitch. This
  is accepted, because writes only happen when you change something.

## Cameras

Dahua cameras are read over plain HTTP on the local network (`net/camera_stream.cpp`):

- **HD**: snapshots of the main stream, `/cgi-bin/snapshot.cgi?channel=N`. If the first one is narrower than
  `CAMERA_HD_MIN_W`, the sub stream video is used instead.
- **SD**: sub stream video, `/cgi-bin/mjpg/video.cgi?channel=N&subtype=1`, MJPEG or H.264 Baseline;
  otherwise snapshots with `&subtype=1`.
- If one snapshot variant fails (older models reject `subtype`), the other one is tried.

**H.264 inside "MJPEG".** An XVR sends whatever codec the sub stream uses through `mjpg/video.cgi`, labelled
`image/jpeg`. After the first two bytes of every frame it inserts JPEG comments (`FF FE`); `classify()` removes
them and what remains is normal Annex-B. Half of the P frames are not used as a reference and are skipped.
When the decoder falls behind, the queue is dropped and decoding continues from the next key frame, so the
picture never lags.

**Decoder speed** (`util/h264.cpp`, `lib/tinyh264`). With the library as shipped, a 45 KB key frame took
1130 ms; now it takes about 430 ms:

- `tools/make_tinyh264.py` moves the per-block functions to IRAM and their tables to DRAM (about 42 KB). Run
  from flash, they kept missing the 16 KB instruction cache.
- Small working structures are allocated in internal RAM, as long as 26 KB stay free.
- The RAM for this comes from mbedTLS: its 16 KB buffers now live in PSRAM (`tlsCalloc` in `main.cpp`). Free
  heap with both clouds connected went from about 14 KB to about 60 KB.

`camera::start()` takes a list of cameras and the size of one picture, so the same code serves one camera
full screen and the page with all cameras. Two tasks, both on core 0, are created on first use: `cam` reads
the cameras one after another and `camdec` decodes the pictures into RGB565 buffers in PSRAM (one more buffer than
there are pictures). The buffers are freed when the cameras close.

- **Scaling** is bilinear inside each JPEG block, after the decoder's own 1/2, 1/4 or 1/8 reduction. Full
  screen never goes below the screen width before scaling, so the picture stays sharp.
- **The next MJPEG frame is read only after the previous one is decoded.** Reading frames that would be
  skipped anyway loads Wi-Fi and PSRAM so much that decoding and drawing get about 3× slower: 1.5
  instead of 4.3 fps with a 12 fps source.
- **The decoder stays on core 0.** Core 1 is busy with LVGL and the bounce-buffer ISR; moving the
  decoder there gave 3.0 instead of 4.3 fps. Compiling JPEGDEC with `-O3` made no real difference.
- **A rejected login is not repeated** until the list changes, or until a camera is opened full screen at least
  10 minutes later (`CAMERA_LOGIN_PAUSE_MS`). Cameras with the same host and account share the result: Dahua
  locks the account after a few failures, which would also lock DMSS. Basic authentication is not supported on purpose,
  because it sends the password in clear text.
- Each video frame is a full-screen redraw (see [above](#1-large-redraws-over-the-photo)).

Typical decode times, including drawing: 352×288 JPEG about 150 ms, 704×576 JPEG about 210–320 ms, 1080p
about 950 ms and 2560×1440 about 1.4 s (both decoded at half size); H.264 704×576 about 480 ms on average.

## Start-up without DNS

The first `hostByName()` after the panel gets an IP address clears the lwIP DNS cache without taking the TCPIP
lock (Arduino core). If SNTP is waiting for its own DNS answer at that moment, its callback runs in the wrong
task and lwIP aborts (`Required to lock TCPIP core functionality`). With a dead DNS server this repeated after
every restart. `startClock()` in `cloud_task.cpp` therefore does one harmless lookup before SNTP starts.

## Serial debug console

The firmware reads simple commands on the USB serial port (115200 baud, one command per line). Replies
start with `@OK` / `@ERR`. The commands are meant for development and screenshots. Demo devices exist
**only in RAM** and are gone after a restart; saved settings, layout, scenes and photos are not
changed.

Every command except `s`/`s2` and `clk` counts as a touch: it wakes the panel and restarts the timeout (the
clock returns the panel to the home screen and would close a pop-up before the screenshot is taken).

### Screenshots

| Command | What it does |
|---|---|
| `s` / `s2` | Screenshot at full / half resolution. Includes the top layer (pop-ups, toasts): its visible children are moved onto the screen for the moment of the snapshot and then back, so no extra 1.5 MB ARGB buffer is needed. If there is no memory for the copy (a camera is open), the framebuffer that is on the screen is sent instead. Sent as RLE + base64 lines `@H … @S <i> … @E`. Use `tools/screenshot.py`. |
| `r N` | Resend chunk N of the last screenshot (used by the tool to repair lines broken by other log output) |

### Demo data (RAM only, until restart)

| Command | What it does |
|---|---|
| `show` | **Showcase** for screenshots: replaces all devices and scenes with demo ones (lights, switches, sockets on both clouds, blinds, temperatures, thermostat, door, motion, smoke, alarm hub, cameras) and places markers on the built-in house image. Only one page is shown, with the built-in image even if a photo was uploaded. **Cloud polling stops** (results of a request already in flight are dropped), so no real device data appears on screen. Saved layout, scenes and photos are not touched; a restart brings everything back. |
| `show d` | Same as `show`, but the demo smoke detector reports smoke (red warning) |
| `d` | Demo switches (Tuya + eWeLink), demo mode on |
| `dc` | Demo blind |
| `ds` / `ds0` | Demo smoke detector with smoke / OK |
| `dsc N` | N demo scenes (0–16) instead of the saved ones, to check the scenes pop-up |
| `dt` | Demo thermostat, door and motion sensor, placed on the current page |
| `dv` / `dm` | Toggle the demo door / motion state |

All demo commands switch on demo mode, which stops cloud polling until the next restart.

### UI navigation

| Command | What it does |
|---|---|
| `h` | Back to the home screen (closes pop-ups, list, settings, alarm screen, edit mode) |
| `g` | Open the device list |
| `gs N` | Scroll the device list (used for screenshots of lower sections) |
| `e` | Home screen edit mode |
| `al KEY` | Open the alarm screen for alarm hub KEY (e.g. `al demo-a1` after `show`) |
| `lang en` / `lang sr` | Save the interface language and restart (same as the selector in settings) |
| `clk` | Show the clock (or turn the screen off, depending on the setting) right away, without waiting for the timeout |
| `rst` | Restart the panel the same way a language change does (web PIN is kept) |
| `m` | Close settings / back to the main screen |
| `p N` | Open **Settings** on tab N without the PIN (0 Wi-Fi, 1 Tuya, 2 eWeLink, 3 Devices, 4 Alarm, 5 Web) |
| `th KEY` | Open the thermostat pop-up for a device key |
| `co KEY` | Open the blind pop-up for a device key |
| `cam N` / `cam a` / `cam x` / `cam` | Open camera N (from 0) / all cameras / close / print state, frame rate and free memory |
| `t X Y` | Injected tap at X, Y |
| `w X1 Y1 X2 Y2` | Injected swipe (400 ms) |

> Injected touches act like real ones. On a panel connected to real devices, a tap can switch a real
> light. Use them only together with demo data.

### Diagnostics

| Command | What it does |
|---|---|
| `rf` | Toggle the redraw log: `[refr] N ms: pixels (%), areas` |
| `pclk N` | Set the pixel clock live, in MHz (6–20) |
| `lcd` | Screen refill since the last `lcd`: frames, missed interrupts, slow copies, longest delay. Missed and slow should be 0; the delay limit is about 585 µs at 14 MHz. |
| `lcd N` | Block interrupts for N µs (up to 5000), to check that the picture recovers |
| `w` | Print the web app URL including the current PIN (`@WEB http://…/?pin=…`) |
| `tp` | Run the Tuya parser on built-in sample responses (`wk`, `wkf`, `kt`, `wkcz`, `mcs`, `pir`, `hps`, `dj`), offline |
| `dl` | Print the last 7 days of smoke-detector DP history from the Tuya cloud |
| `dl <deviceId>` | Print 7 days of DP history of one device (skipped for disabled devices) |
| `ht` | Make a deliberately failing HTTPS request, to test connection recovery (the UI waits ~20 s) |

## Tools

All tools are in `tools/` and use the Python bundled with PlatformIO (`~/.platformio/penv/bin/python`),
which includes `pyserial`.

| Tool | Usage |
|---|---|
| `screenshot.py` | `screenshot.py out.png [--port P] [--cmd "show"] [--cmd "g"] [--wait 1.0] [--full]`: sends the commands, takes a screenshot and writes a PNG. Half resolution by default; `--full` for 800×480. |
| `serial_log.py` | `serial_log.py [port] [seconds]`: resets the board and prints the log with timestamps (non-interactive `pio device monitor`) |
| `make_background.py` | `make_background.py photo.jpg` → `assets/background.rgb565` (scale, center-crop, Floyd–Steinberg dithering to RGB565). `--placeholder` makes a gradient. Uses macOS `sips`. |
| `bin2c.py` | `bin2c.py in.ttf out.c array_name`: embeds a binary (the TTF font) as a C array |

## Web app

- The whole phone app is **one HTML file** embedded as a raw string literal in
  `src/net/web_app_html.h` (`R"HTML( … )HTML"`). There is no build step and no external
  resources, so it works without internet access.
- JSON API (every call needs `?pin=`):

  | Endpoint | Method | Purpose |
  |---|---|---|
  | `/api/state` | GET | everything the app needs: status, settings (no secrets), layout, pages, items, scenes |
  | `/api/layout` | POST | save layout markers |
  | `/api/hidden` | POST | enable / disable a device |
  | `/api/screen` | POST | dim / off timeouts |
  | `/api/tuya`, `/api/ewelink`, `/api/wifi` | POST | accounts and Wi-Fi |
  | `/api/bg?page=N` | GET / POST | download / upload a page photo (raw RGB565) |
  | `/api/bg/reset` | POST | back to the built-in photo |
  | `/api/pages` | POST | add / rename / delete pages |
  | `/api/scenes`, `/api/scenes/run` | POST | save / run scenes |
  | `/api/cameras` | POST | save the camera list; a password that is left out keeps the saved one |
  | `/api/cameras/show`, `/api/cameras/status` | POST, GET | open a camera on the panel / does it work |
  | `/ewelink/start`, `/ewelink/login`, `/ewelink/callback` | GET | eWeLink OAuth flow |

- Items in `/api/state` have a type `t`:

  | `t` | Type |
  |---|---|
  | `s` | sensor |
  | `l` | switch / light |
  | `c` | cover |
  | `d` | smoke |
  | `x` | scene |
  | `a` | alarm |
  | `t` | thermostat |
  | `v` | door |
  | `m` | motion |
  | `k` | camera |

  Each item also has a source `c`: `t` Tuya, `e` eWeLink, `p` panel.

## Translations

Every user-visible string exists in both languages, written in place:

```cpp
#include "util/i18n.h"
lv_label_set_text(title, TR("Podešavanja", "Settings"));
```

- `TR(sr, en)` returns one of two string literals, so the pointer is always valid. Call it at runtime
  (after `settings::begin()`), never in a static initializer or a global array.
- The language is fixed for one boot. Screens are built once, so changing the language saves it to
  NVS and restarts the panel (`restart::soon()`); the web PIN is kept in RTC memory so the phone
  session survives.
- Decimal numbers use `i18n::decimalSep()` (`21,5°` in Serbian, `21.5°` in English).
- The web app uses the same idea in JavaScript (`t(sr, en)`); the language comes from the panel.
- The default for a fresh panel is `UI_DEFAULT_LANGUAGE` in `include/config.h`.
- Log messages and code comments are not translated.

## Storage

| Where | What |
|---|---|
| NVS namespace `settings` | Wi-Fi, Tuya/eWeLink keys, layout positions, pages, disabled devices, screen timeouts, alarm PIN (salt + SHA-256), interface language (`lang`) |
| RTC memory (survives a software restart only) | The current web PIN, so the phone stays logged in when the panel restarts to change language |
| NVS namespace `cameras` | Camera list, including passwords (not encrypted) |
| NVS namespace `ewelink` | eWeLink access/refresh token, region, expiry |
| LittleFS (`spiffs` partition, ~10.9 MB) | `/bg.rgb565`, `/bg1.rgb565` … (768,000 B each), `/scenes.json` |
| Firmware | `assets/background.rgb565` (built-in first-page photo), Montserrat TTF |

The initial layout for a fresh panel comes from `HOME_POSITIONS` (an empty example in `include/config.h`;
put your own device keys in the git-ignored `include/home_positions.h`, which `config.h` includes if it exists), which is also
used by **Default layout** in the web app. Optional name overrides are in `NAME_OVERRIDES`.

## Diagnostics

- **Boot log**: prints the reset reason (`[main] razlog pokretanja: …`). After a crash it also prints
  a summary from the coredump partition: task, PC and backtrace, and whether the dump comes from the
  same firmware build.
  - Decode the addresses:
    ```bash
    xtensa-esp32s3-elf-addr2line -pfiaC -e .pio/build/panel/firmware.elf <addresses>
    ```
  - Full dump:
    ```bash
    esptool read-flash 0xFF0000 0x10000 core.bin
    esp-coredump info_corefile -t raw -c core.bin .pio/build/panel/firmware.elf
    ```
- **Self-test**: at every boot the signing code is checked against test vectors; look for
  `[selftest] SVE OK`.
- **Cloud log**:
  - `[cloud] Tuya: N prekidaca (ms), heap …` on every refresh (log level info).
  - Errors: `[cloud] <cloud> greska: …`.
  - eWeLink linking steps: `[web] eWeLink: …`. OAuth codes and tokens are never printed.
- **First-sight DP dumps**: `[termostat]`, `[vrata]` (door), `[pokret]` (motion) and `[dim]` (smoke)
  lines show all DPs of a newly seen device. Unsupported devices print `[tuya] nije podrzan: …`.

## Testing tips

- **UI without real devices**: `show` (or `d`, `dc`, `ds`, `dt`), then screenshots with
  `tools/screenshot.py`. Polling is paused in demo mode, and commands to `demo-*` keys are handled
  locally.
- **Parser changes**: add a sample JSON to `parseSamples()` in `src/debug/console.cpp` and run `tp`.
- **Web app without the panel**:
  1. Extract the string from `web_app_html.h` into an `index.html`.
  2. Serve it with a tiny mock server (a few lines of Python `http.server`) that returns a saved
     `/api/state` JSON and accepts the POSTs.
  3. Load it in a desktop browser or in headless Chrome
     (`--headless=new --screenshot --window-size=390,844`) for phone-sized screenshots. Headless
     Chrome with `--enable-logging=stderr` also shows JavaScript errors.
- **After changing `web_app_html.h`**, load the app once before flashing. A JS syntax error, for
  example a stray `//` comment that swallows the rest of a line, breaks the whole page.
