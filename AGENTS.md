# AGENTS.md

Guidance for coding agents working on LightDraw. User-facing documentation is in [README.md](README.md); this file covers how the project is built, how it works inside, and the pitfalls found so far.

## What it is

ESP32 firmware (PlatformIO, Arduino framework) that drives a 50-LED WS2812 string on a Christmas tree (pole with four branches) and serves a single-page web app for drawing on it. The page talks to the board over a WebSocket (`/ws`) and a few HTTP endpoints.

- `src/main.cpp`: the whole firmware
- `html/interface.html`: the whole web app (HTML, CSS, JS in one file, no external dependencies). It is compiled into the firmware (`board_build.embed_txtfiles`), so **every change to the page needs a firmware rebuild and upload**
- `html/favicon.ico`: embedded too (`board_build.embed_files`)
- `tools/mock_server.py`: stand-in for the board to test the page without hardware (Python standard library only)
- `tools/merge_bin.py`, `.github/workflows/build.yml`: merged flash image and CI build/release, see "CI and releases"
- `docs/LightDraw_Wiring.png`: wiring; LED data line on GPIO 12

## Build and upload

PlatformIO comes from the VS Code extension and is **not on PATH**. Use the full path (Git Bash):

```
~/.platformio/penv/Scripts/pio.exe run              # build
~/.platformio/penv/Scripts/pio.exe run -t upload    # flash over USB
~/.platformio/penv/Scripts/pio.exe device monitor   # serial log, 115200 baud
```

- PlatformIO Core 6.2.0 is the newest available; `pio upgrade` does nothing.
- The esptool package needs the Python module `intelhex`, which was missing from PlatformIO's environment (build failed at `bootloader.bin` with `No module named 'intelhex'`). Fixed with `~/.platformio/penv/Scripts/python.exe -m pip install intelhex`. Repeat this if the PlatformIO environment is ever recreated.
- Occasional `Error 1` on WiFi library files right after changing dependencies was a file lock; a second build succeeded.
- Flash use is about 81% of the 1.25 MB app partition, mostly the embedded page (about 65 KB).
- `tools/merge_bin.py` (PlatformIO `extra_scripts`) writes `.pio/build/esp32dev/lightdraw-esp32dev-merged.bin` after every build: bootloader, partitions, boot_app0 and app in one image for offset 0x0. Offsets come from the platform (`FLASH_EXTRA_IMAGES`, `ESP32_APP_OFFSET`). `merge_bin` fills gaps with 0xFF, so flashing the merged image also wipes NVS (0x9000).

## CI and releases

`.github/workflows/build.yml` builds on every push to `main`, on pull requests and manually; the files are kept as run artifact `lightdraw-firmware`. Pushing a tag `v*` (for example `git tag v1.0.0 && git push origin v1.0.0`) also creates a GitHub release with `lightdraw-esp32dev-merged.bin`, `lightdraw-esp32dev-firmware.bin` and `SHA256SUMS.txt`. CI installs `intelhex` next to PlatformIO for the same reason as above.

## Dependencies and why they are pinned

| Library | Version | Why |
|---|---|---|
| platform `espressif32` | 6.12.0 | Arduino core 2.0.17. Unpinned, it drifted from the 2021 version |
| `fastled/FastLED` | 3.7.8 | 3.10.x has a new channel driver that logged `driver.cpp.hpp(63): ERROR: Timeout occurred while waiting for condition` on every `show()` and stalled the network task. 3.7.8 uses the classic RMT driver |
| `esp32async/AsyncTCP` | ^3.4.0 | Maintained successor of me-no-dev's library |
| `esp32async/ESPAsyncWebServer` | ^3.8.0 (3.12.1) | 3.6.0 lost WebSocket frame sync when a frame header was split across TCP packets (garbage opcodes, every connection dropped). 3.12 handles split masks |
| `tzapu/WiFiManager` | ^2.0.17 | Wi-Fi setup portal. Replaced the archived `khoih-prog/ESPAsync_WiFiManager`, which pulled in me-no-dev/AsyncTCP 3.3.2 (incompatible with ESPAsyncWebServer 3.8+, and `lib_ignore` cannot tell the two AsyncTCP owners apart) |

Removed on purpose: `me-no-dev/ESP Async WebServer` (gone from the registry), `lorol/LITTLEFS` (LittleFS is built into the core and is no longer used at all), `ArduinoJson` (was unused), `ESPAsyncDNSServer`, `ESP_DoubleResetDetector` (replaced by own code).

**Include order matters:** `WiFiManager.h` must be included before `ESPAsyncWebServer.h`. Otherwise `HTTP_GET`/`HTTP_POST` are ambiguous between the core's WebServer and the async server.

## Firmware architecture (`src/main.cpp`)

**Threads.** HTTP and WebSocket handlers run in the AsyncTCP task; `loop()` runs in the Arduino task. Rule: **only `loop()` calls FastLED** (`show()`, brightness, correction). Handlers only change data and set flags:

- `setLED()` writes `leds[]` and sets `ledsChanged`; `loop()` sends at most every `SHOW_INTERVAL_MS` (15 ms), so changes in between are batched.
- `setLED()` also sets `ledsUnsaved` and `lastLedChangeMs`; once changes have paused for `LED_SAVE_DELAY_MS` (5 s), `loop()` stores `leds[]` in NVS (`saveLEDState()`, skipped if equal to `savedLeds`, the last stored copy). Saving after a pause instead of on every change keeps flash wear low (one write per drawing session). `setup()` restores and shows it right after FastLED starts, before Wi-Fi.
- Color settings go through `pendingColorSettings` (guarded by a `portMUX` spinlock) and `colorSettingsChanged`; `loop()` applies them.

**Two LED buffers.** `leds[]` holds the colors as chosen in the page (screen colors; `/status` returns these). `ledsOut[]` is what FastLED sends: `leds[]` through a 256-entry gamma table, built in `applyColorSettings()`. White balance (`setCorrection`), brightness and the current limit (`setMaxPowerInVoltsAndMilliamps`) are applied by FastLED on top.

**Double reset** opens the Wi-Fi setup portal. A flag in NVS is set at boot and cleared `DRD_TIMEOUT_MS` (10 s) later in `loop()`; if it is still set at the next boot, the board was reset twice. Otherwise `autoConnect()` uses the saved Wi-Fi and opens the portal only if that fails. Portal: AP `LightDraw_<chip id>`, password `light_draw`, 192.168.100.1, gives up after 180 s and continues without Wi-Fi.

**Persistent storage** is NVS via `Preferences`, namespace `lightdraw`:

| Key | Content |
|---|---|
| `resetflag` | double reset detection |
| `layout` | mapped LED positions, JSON text (max `LAYOUT_MAX_LENGTH` 3500; NVS strings hold about 4000 bytes) |
| `gamma`, `balance`, `brightness`, `maxma` | color settings |
| `palette` | the page's 6 palette colors, JSON text `["#rrggbb", ...]` (max `PALETTE_MAX_LENGTH` 200) |
| `leds` | the drawing (screen colors), blob of `NUM_LEDS` * 3 bytes; ignored if the size does not match |

A first boot logs `nvs_get_blob len fail: gamma NOT_FOUND` (and the same for `leds`); that is harmless. The `esp_core_dump_flash: Incorrect size of core dump image` line at boot is harmless too.

**Serving the page.** `/` streams the embedded page straight from flash (`beginResponse(..., const uint8_t*, len)` gives an `AsyncProgmemResponse`). Do **not** use `request->send(200, "text/html", (const char*)...)`: it copies the page into a `String`, and once the page outgrew the largest free heap block (35 KB worked, 65 KB did not) the board sent an **empty page** without any error. `embed_txtfiles` appends a terminating 0, hence `end - start - 1`.

## Board API

| Endpoint | Purpose |
|---|---|
| `GET /` | the page |
| `GET /status` | `{"data": [{"id", "r", "g", "b"}, ...]}`: current screen colors |
| `POST /led` | form `id, red, green, blue`: set one LED (forwarded to all pages) |
| `GET /settings` | chip id, SSID, IP, MAC, uptime (ms), LED count, data pin |
| `GET /layout` | saved LED positions `[[id, x, y], ...]`, 404 if none |
| `POST /layout` | form `layout=<json>`; empty value deletes it (back to default) |
| `GET /palette` | saved palette `["#rrggbb", ...]`, 404 if none |
| `POST /palette` | form `palette=<json>`, only characters of a list of color strings accepted; empty value deletes it |
| `GET /color` | `{gamma, red, green, blue, brightness, maxMilliamps, leds}` |
| `POST /color` | any of those fields; applied immediately, stored only with `save=1` (the page uses unsaved posts for live preview) |
| `WS /ws` | LED commands, see below |

**WebSocket protocol.** Text messages of one or more commands separated by `;`: `id=<n>&r=<0-255>&g=<0-255>&b=<0-255>`. Parsed strictly with `sscanf` (`applyCommand`). Rules in `onWsEvent`:

- Messages split across several frames or TCP chunks are reassembled per client (`wsPending`, max `WS_MAX_MESSAGE` 2048 bytes).
- Pieces of control frames (opcodes 8 to 10) that reach the data event are ignored.
- Anything else that is not text, or a command that does not parse, means the stream is out of sync: `resyncClient()` closes the connection. The page reconnects within 1 s and reloads `/status`. Serial shows `ws[n] ... closing connection to resync`.
- Valid messages are forwarded to all **other** clients (`broadcastExcept`), never echoed to the sender: a late echo would undo newer strokes while drawing fast.
- `setCloseClientOnQueueFull(true)`: a client that cannot keep up is closed (and resyncs on reconnect) instead of silently missing changes.

## Web app (`html/interface.html`)

Rewritten from scratch in this session; dark theme, floating panels. Main parts of the script:

- `LEDModel`: the tree. `getDimensions()`, `getLEDs()`, `drawModel(context)` are the interface the README documents for custom models. Default LED positions are spread evenly along `wirePath`; a saved layout (`[[id, x, y]]`) overrides positions. `drawModel` draws rods, and the LED wire wound around the pole and branches (`drawWound`) and hanging between branch tips on both sides (`drawDrape`).
- `LightCanvas`: view, input, rendering.
  - View: `screen = model * scale + offset` in CSS pixels, plus `mirror`. `fit()` leaves margins for the panels; zoom is limited to 0.5x to 8x of the fit scale. After the user zooms or pans, resize and model changes keep the view.
  - Input uses **Pointer Events only** (`touch-action: none` on the canvas). One pointer draws (or taps in mapping mode); a second finger turns the gesture into a pinch (zoom and pan around the midpoint). Middle or right mouse button, or Space + drag, pans. Wheel and trackpad pinch (`ctrlKey`) zoom around the cursor.
  - Strokes use coalesced events and segment distance tests (`paintAlong`), so fast strokes do not skip LEDs.
  - `drawingEnabled = false` blocks drawing (calibration); `tapListener` switches to tap mode (mapping).
- Sending: `queueLedChange()` collects changes and `sendLedChanges()` sends one batched message at most every 40 ms (max 50 commands). This keeps the message rate low, which is what made the WebSocket reliable.
- `WebSocketConnection`: reconnects 1 s after any close. Every (re)connect reloads `/status`.
- Features: palette of 6 colors plus picker (stored on the board via `/palette` and in `localStorage`; the local copy shows until the board answers, and a custom local palette is uploaded if the board has none yet. Brush size and LED numbers stay in `localStorage` only, under `lightdraw.*`), brush sizes, mirror, all off, **Map LEDs** (board lights one LED white, the user taps its position; saved via `/layout`; the drawing is put back afterwards without reloading `/status`, which could arrive before the board has it again), **Color calibration** (test patterns white / gray steps / colors / drawing, sliders posting to `/color`), device info dialog, offline pill.

## Testing without hardware

```
python tools/mock_server.py --port 8765    # http://localhost:8765
```

The mock implements every endpoint above, the WebSocket protocol (including batches and forwarding to other clients) and prints each LED change. It reads `interface.html` on every request, so page edits show after a reload. It keeps the LEDs in memory only (no restore after restarting the mock). It does **not** reproduce firmware memory limits (see "Serving the page") or the ESP32 frame parsing.

Browser tests were done with headless Chrome driven over the DevTools protocol (`chrome.exe --headless=new --remote-debugging-port=9333`) by small Python scripts. Use real input events (`Input.dispatchMouseEvent`, `Input.dispatchTouchEvent` with `Emulation.setTouchEmulationEnabled`), then compare page state (`lightCanvas.leds`, `lightCanvas.view`) with the mock's `/status`, and take screenshots at 1000x800 and 390x780 (device scale 2). These scripts were scratch files and are not in the repo.

On Windows, Python's `ThreadingHTTPServer` lets two processes bind the same port, so a forgotten mock instance silently receives the test traffic. Check with `Get-NetTCPConnection -LocalPort 8765 -State Listen` before starting another.

## Conventions

- Files use **CRLF** line endings (including `tools/mock_server.py`). Tools that write LF turn every line into a diff; convert back before finishing.
- `interface.html` is UTF-8 (served with `charset=utf-8`).
- Comments explain why, in the style already in the code; keep the README in sync for user-visible changes.
- Do not commit without being asked. Nothing from this session is committed yet (all on `main`, working tree only).

## Hardware notes

- 50 LEDs, color order GRB (verified: red and green are correct), data on GPIO 12, 5 V.
- Default current limit 250 mA; adjustable up to 4000 mA in the calibration panel. USB supplies at most 500 mA.
- LEDs only emit light: dark colors (brown, olive, navy) show as dim orange, yellow, blue.

## Open ideas

- Gzip the embedded page at build time (65 KB to about 15 KB): faster loading, less flash.
- Push saved layout and color settings to other open pages (today they update only after a reload).
- The default `wirePath` does not match the real string; real positions come from **Map LEDs**.
