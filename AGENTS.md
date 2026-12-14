# AGENTS.md

## Project

XiaoZhi is an ESP-IDF C/C++ voice-assistant firmware supporting many chips, boards, displays, audio devices, and network transports. A build selects exactly one board implementation.

Use the ESP-IDF `release/v6.1` branch when possible. The minimum supported SDK is ESP-IDF v6.0.1. IDF 5.x is not supported.

## Architecture

- `main/application.*`: main event loop, protocol lifecycle, and high-level behavior.
- `main/device_state_machine.*`: legal runtime state transitions.
- `main/boards/common/`: board interfaces and reusable hardware/network helpers.
- `main/boards/**/`: board-specific pins, initialization, and build variants.
- `main/audio/`: codecs, audio tasks, engines, wake words, and queues.
- `main/protocols/`: transport-neutral API plus WebSocket and MQTT/UDP.
- `main/display/` and `main/led/`: reusable UI implementations.
- `main/mcp_server.*`: common device-side MCP tools and dispatch.
- `main/Kconfig.projbuild`: board and feature configuration.
- `main/CMakeLists.txt`: source, board, locale, font, and asset selection.
- `scripts/build.py`: canonical board/variant build entry point.

Read the closest existing implementation before adding a new one. Prefer the narrowest owning layer; do not put board-specific behavior into core modules.

## Required Rules

- Preserve unrelated worktree changes and keep patches focused.
- A build must export exactly one board factory through `DECLARE_BOARD(...)`.
- Never alter an existing board's pins to support different hardware. Add a uniquely named board or release variant; board identity affects OTA compatibility.
- Core code depends on `Board` interfaces, never a concrete board class or board `config.h`.
- Treat camera, backlight, display, LED, battery, and similar capabilities as optional.
- Change runtime state through `Application::SetDeviceState()` and the state machine.
- Callbacks may run outside the main task. Schedule application mutations with `Application::Schedule()` or event bits.
- Do not block the main event loop or audio tasks. Avoid unbounded queues and repeated large allocations in audio paths.
- Keep shared message semantics in `Protocol`; verify both transports when changing its contract.
- Validate network input and preserve `cJSON` ownership. NVS keys are persistent API and require migration when changed.
- Guard target-specific features with Kconfig/component rules. Do not assume every target has PSRAM or S3/P4 resources.
- Do not manually edit generated/vendor output: `build/`, `releases/`, `managed_components/`, `components/`, `sdkconfig*`, `main/assets/lang_config.h`, or generated mmap headers.
- Format only touched C/C++ files with the repository `.clang-format`; avoid unrelated mass formatting.

## Boards and Configuration

Board selection is a coupled chain:

`config.json` -> `scripts/build.py` -> `main/Kconfig.projbuild` -> `main/CMakeLists.txt` -> board source and `config.h`.

When adding a board or variant, update every relevant link in that chain. Include a unique board identity, correct chip target, flash/partition settings, exactly one `DECLARE_BOARD`, and board documentation. Follow `docs/custom-board.md`.

## Commands

Source the intended ESP-IDF environment first:

```sh
source /path/to/esp-idf/export.sh
idf.py --version
```

```sh
# Discover exact board and variant names
python3 scripts/build.py --list-boards

# Canonical variant build (configures build/ + sdkconfig)
python3 scripts/build.py <board-directory> --name <variant-name>

# Incremental firmware build with ninja (preferred after source edits)
ninja -C build

# Flash with esptool (adjust chip/flash size and image paths per board)
python3 -m esptool --chip <chip> -b 460800 --before default-reset --after hard-reset write-flash \
  --flash-mode dio --flash-freq 80m --flash-size <size> \
  0x0 build/bootloader/bootloader.bin \
  0x8000 build/partition_table/partition-table.bin \
  0x15000 build/ota_data_initial.bin \
  0x20000 build/xiaozhi.bin \
  0x800000 build/generated_assets.bin

# Host-side build tests
python3 -m unittest discover -s scripts/tests -v

# Format/check touched files
clang-format -i <files>
clang-format --dry-run -Werror <files>

# Capture serial logs (use a pty so miniterm can open the console)
script -qec "python3 -m serial.tools.miniterm <serial-port> 115200 --raw" /tmp/serial.log
```

The build script changes local `sdkconfig` and build state. Do not assume the build directory still represents a previous target.

## Validation

- Board-only change: build affected variants and smoke-test changed hardware.
- Core, common-board, audio, protocol, display, dependency, Kconfig, or CMake change: run host tests and build representative affected chip/network paths.
- Protocol changes: verify WebSocket and MQTT/UDP when shared behavior changes.
- Audio changes: verify capture, playback, wake/VAD, interruption, reconnect, and applicable AEC modes.
- UI/assets changes: verify applicable no-display/OLED/LVGL paths and partition size.
- Always report what was tested and what still needs physical hardware. A successful build is not hardware validation.

## Web Applications (Frontend)

The device serves four independent web applications, each with distinct functionality but sharing a unified frontend architecture and style:

| Application | Route | Purpose | Key Features |
|-------------|-------|---------|--------------|
| **Music** | `/music` | WebDAV audio player | Source management, track browsing, playback modes, volume, player bar |
| **Radio** | `/radio` | Internet radio | Radio-browser.info search, favorites, playback, volume, player bar |
| **Finance** | `/finance` | Financial data (Fuyao API) | API key config, 6 service toggles (a-share, index, meta, fund, futures, options), tool whitelist, cache/diag |
| **Book** | `/book` | E-book TTS reader | WebDAV source, TTS config (Edge/HTTP), chapter nav, progress, recent books, player bar |

### Shared Frontend Architecture

All pages follow the same patterns:

- **Style variables** (defined in each page's `<style>`):
  ```css
  :root{--bg:#070b14;--card:#111827;--line:#26334a;--fg:#e6edf7;--dim:#94a3b8;--acc:#22d3ee;--ok:#3ecf8e}
  ```
- **Layout**: `max-width:640px`, centered, `padding:16px 14px`, bottom padding for player bar
- **Header**: `<header>` with `<h1>` title + `<nav>` links (Home, Music, Radio, Book, Finance, Config, Logout)
- **FinNav banner**: `<a class="banner" href="https://fn.9418666.xyz">` with title/desc
- **Cards**: `.card` with `border-radius:14px`, `padding:14px`, `margin-bottom:14px`
- **Buttons/Inputs/Selects**: Consistent sizing, colors, focus states
- **Player bar** (Music, Radio, Book): Fixed bottom, progress, volume, controls
- **I18N**: Per-page `I18N` object with `zh`/`en`, `applyLang()`/`applyI18N()` functions
- **Auth**: `fetch(..., {credentials:'include'})` for cookie-based session; 401 → `/login?next=...`
- **Logout**: `POST /api/auth act=logout` → clear cookie → `location.href='/'`

### Implementation Files

| Page | Template Location | Handler |
|------|-------------------|---------|
| Music | `main/web_ui/WebUIRenderer.cc` (`kStyleCss`, `kAppJs`) | `WebUIRenderer::IndexHandler` |
| Radio | `main/radio/radio_index.html` (embedded in `radio_web.cc`) | `RadioWeb::IndexHandler` |
| Finance | `main/finance/finance_index.html` | `FinanceWeb::IndexHandler` |
| Book | `main/web_ui/book_page.cc` (`kBookPageHtml`) | `WebUIRenderer::BookPageHandler` |

### Authentication (Session-Based)

- **Login**: `POST /api/auth` with `act=login&password=...` → sets `xiaozhi_session` (HttpOnly, SameSite=Lax) + `xiaozhi_csrf` cookies
- **Validation**: `web_auth::IsAuthorized(req)` checks Bearer header, `?token=`, or session cookie
- **Session data in cookie**: `session_id|password_hash|created_at|last_access` (hex encoded)
- **Timeouts**: Idle 30 min, Absolute 8 hours (auto-renewed on each request)
- **Password change**: Invalidates all sessions
- **CSRF**: Double-submit pattern via `xiaozhi_csrf` cookie + `GET /api/auth/csrf`

### Adding a New Page

1. Create HTML template in appropriate location (e.g., `main/newpage/newpage_index.html`)
2. Follow shared style variables and layout patterns above
3. Include header with nav, FinNav banner, cards for content
4. Use `credentials:'include'` in all `fetch()` calls
5. Register handler in `WebUIRenderer` or dedicated handler
6. Add route registration in `application.cc` or component's init

## Authoritative Documentation

- Overview and SDK policy: `README.md`
- Board guide: `docs/custom-board.md`
- Audio design: `main/audio/README.md`
- Code style: `docs/code_style.md`
- Protocols: `docs/websocket.md`, `docs/mqtt-udp.md`, `docs/mcp-protocol.md`
- CI matrix: `.github/workflows/build.yml`

Keep detailed or fast-changing information in those files, not here. Add a nested `AGENTS.md` only when a subsystem needs specialized instructions.
