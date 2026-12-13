# MimiClaw on ESP32-C5 (NM-CYD-C5)

A port of [MimiClaw](https://github.com/memovai/mimiclaw) to the **ESP32-C5**,
built and tested on the **NM-CYD-C5** "Cheap Yellow Display" board: a 2.8"
ST7789 screen with XPT2046 resistive touch. Upstream supports the ESP32-S3
only. This fork keeps the S3 build working and adds:

- **ESP32-C5 target**: single-core RISC-V at 240 MHz, 16 MB flash, 8 MB PSRAM.
- **Touch-screen UI**: chat log, preset "Ask" prompts, status page, touch
  calibration; the screen stays on (optional idle timeout).
- **MCP client**: the agent can call tools from remote
  [Model Context Protocol](https://modelcontextprotocol.io) servers over
  Streamable HTTP.
- **Trip-planner skill**: uses Google Flights and Airbnb MCP servers.

## Hardware

| | |
|---|---|
| Chip | ESP32-C5HR8 (rev v1.0), 16 MB flash, 8 MB in-package quad PSRAM |
| Board | NM-CYD-C5 (2.8" 240x320 ST7789, XPT2046 touch, WS2812 LED, speaker) |
| USB | Native USB Serial/JTAG, shows up as `/dev/ttyACM0` (303a:1001) |

NM-CYD-C5 pin map used by the firmware:

| Function | GPIO |
|---|---|
| SPI SCK / MOSI / MISO | 6 / 7 / 2 (GPIO 9 on some units; detected at boot) |
| LCD CS / DC / backlight (PWM) | 23 / 24 / 25 |
| Touch CS | 1 |
| SD card CS | 10 |
| Speaker / RGB LED / mic (ADC) | 26 / 27 / 3 |
| Free for the agent's GPIO tools | 3, 4, 5, 8, 11, 12 |

The agent's GPIO policy blocks the display, touch, SD, USB (13/14), PSRAM
(15) and flash (16–22) pins.

> Packaged skills such as `led-blink` and `gpio-control` use GPIO 38 from the
> S3 boards, which doesn't exist on the C5. Ask the agent to use one of the
> free pins above instead.

## Build and flash

Requirements: ESP-IDF **v5.5** with the RISC-V toolchain.

```bash
. ~/esp/esp-idf-v5.5.5/export.sh
idf.py set-target esp32c5        # picks up sdkconfig.defaults.esp32c5
idf.py build
idf.py -p /dev/ttyACM0 flash     # first time: writes NVS, app and SPIFFS
```

For later updates, flash only the app so you keep your settings and the
agent's memory:

```bash
idf.py -p /dev/ttyACM0 app-flash
```

> If you change `sdkconfig.defaults.esp32c5`, delete `sdkconfig` and run
> `idf.py set-target esp32c5` again, or the old values stay in place.

The display UI is enabled by `CONFIG_MIMI_DISPLAY_NM_CYD_C5` (menuconfig →
MimiClaw). It is on by default for the C5. Turn it off for a bare C5 module.

## First setup

Open the serial console (`idf.py -p /dev/ttyACM0 monitor`) and enter these
commands. Settings are saved in NVS.

```text
set_wifi <ssid> <password>
set_model_provider openai
set_openai_url https://api.deepseek.com/chat/completions   # any OpenAI-compatible API
set_api_key <your key>
set_model deepseek-flash
set_tg_token <telegram bot token>                          # optional
```

Use `set_model_provider anthropic` or `gemini` for those providers. On first
boot without Wi-Fi, the screen shows the captive-portal setup instead.

> Opening the serial port can reset the board. Wait for `MimiClaw ready`
> before you type.

## Touch screen

![Home tab](assets/nm-cyd-c5-home.png)

- **Home** (default): clock, date, current weather with an icon, today's
  high and low, the next two days, and a month calendar with today marked.
  Tap the weather to refresh it.
- **Chat**: mirrors Telegram, web and console conversations.
- **Ask**: one-tap prompts, read from `/spiffs/screen_prompts.txt` (one per
  line) or built-in defaults.
- **Status**: Wi-Fi and IP, AI model and key status, Telegram, free memory and uptime.

Weather comes from [Open-Meteo](https://open-meteo.com) (free, no key),
every 30 minutes. It uses plain HTTP to avoid a TLS handshake in the C5's
small internal RAM; the data is public. By default the place follows the
board's public IP (city-level, from [ip-api.com](https://ip-api.com), checked
at boot and every 12 hours). Set it by hand with `weather_loc <city>` (looked
up by name) or `weather_loc <lat> <lon> [name]`, and go back with
`weather_loc auto`. `weather` prints the current data and the mode.

The agent has a matching `get_weather` tool (`{"location"?: city, "days"?: 1-7}`):
without a location it uses the board's own place, so "do I need an umbrella
tomorrow?" just works; with one it looks the city up.

`screenshot [home|chat|ask|status]` dumps the screen over USB;
`scripts/screenshot.py home out.png` turns it into a PNG.

Console commands: `touch_cal` runs a 3-point calibration (stored in NVS),
`touch_raw` prints raw touch readings, and `screen <0-100>|on|off` sets the brightness.
The screen stays on all the time by default. `screen_timeout <minutes>` turns the backlight off after that long idle (a touch wakes it); `screen_timeout never` goes back to always on. The setting is saved. The clock
syncs from `pool.ntp.org`. The timezone is set by `MIMI_TIMEZONE` in
`main/mimi_config.h` (default: Central European Time).

The text font is Terminus 16 (SIL OFL). It is generated into
`main/display/font_terminus16.h` by `scripts/gen_font_terminus16.py` and
covers ASCII and Latin-1. Emoji are dropped.

## MCP client

Remote MCP tools appear to the model as ordinary tools named
`mcp_<server>_<tool>`. The client speaks MCP Streamable HTTP (JSON-RPC over
POST, JSON or SSE replies, `Mcp-Session-Id`, protocol `2025-06-18`), and it
works over both `https://` and plain `http://` on your LAN.

```text
mcp_add <name> <url> [bearer-token]     # e.g. mcp_add deepwiki https://mcp.deepwiki.com/mcp
mcp_header <name> <Header> [value]      # extra header, e.g. an API key
mcp_list                                # servers, tools, free internal/DMA RAM
mcp_refresh                             # reconnect and re-list tools
mcp_remove <name>
```

The config is stored in `/spiffs/config/mcp.json`. You can limit a server to
some of its tools with a `"tools": [...]` allowlist.

Limits: 6 servers, 32 MCP tools, 256 KB per response, 30 s timeout. Each tool
adds to every LLM request, so allowlist large servers. Each HTTPS server also
uses DMA-capable RAM for TLS, so check `mcp_list` after adding one.

### Servers that only run locally (stdio)

Most MCP servers start as a local program (`npx …`, `uvx …`), which the board
can't run. Run them on a PC or server, expose them over HTTP, and add them
with `mcp_add`. For example, the travel servers used by the trip planner:

```bash
# Google Flights via SerpAPI (free key: 250 searches/month at serpapi.com)
export SERPAPI_API_KEY=...        # better: keep it in a chmod 600 .env file
npx -y supergateway \
  --stdio "uvx --from git+https://github.com/HaroldLeo/google-flights-mcp mcp-server-google-flights" \
  --outputTransport streamableHttp --stateful --port 8301 --streamableHttpPath /mcp
# Airbnb: stdio server wrapped by supergateway
npx -y supergateway --stdio "npx -y @openbnb/mcp-server-airbnb" \
  --outputTransport streamableHttp --stateful --port 8302 --streamableHttpPath /mcp
```

```text
mcp_add flights http://<pc-ip>:8301/mcp
mcp_add airbnb  http://<pc-ip>:8302/mcp
```

Scraper-only flight servers fail from Switzerland and the EU, where Google
shows a cookie-consent page first; SerpAPI avoids that.

Only expose these servers on a network you trust: plain HTTP has no
authentication.

## Trip-planner skill

`spiffs_data/skills/trip-planner/SKILL.md` teaches the agent to plan a trip:

1. It asks only for what's missing (destination or dates).
2. It searches flights and Airbnb stays within your budget.
3. It replies with a "cheapest" and a "best value" option, with totals.
4. It saves the trip you pick to memory.

It never books or pays.

Try: *"Plan a weekend in Lisbon for 2 people in March, budget 600 EUR."*

The skill is included in the SPIFFS image. To add or update a skill without
reflashing, upload it over the serial console with `wf_open <path>`,
`wf_data <base64 chunk>` (repeat) and `wf_close`.

## How the C5 port fits in memory

On the C5, IRAM and DRAM share one SRAM pool. FreeRTOS task stacks and TLS
need DMA-capable internal RAM. Upstream's S3 settings ran out of it and the
board reboot-looped. `sdkconfig.defaults.esp32c5` fixes this:

- `.bss` goes to PSRAM (`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`), and
  large static buffers are marked `EXT_RAM_BSS_ATTR`.
- Wi-Fi and LWIP allocate from PSRAM (`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP`).
- Wi-Fi, LWIP, FreeRTOS and ringbuffer code runs from flash instead of IRAM.
  This frees about 27 KB of SRAM.

When idle with Wi-Fi, Telegram, the display and one HTTPS MCP server, about
40–57 KB of internal RAM is free. If TLS fails with `-0x0001` or a task fails
to start, internal or DMA RAM has run out.

Because the C5 has one core, `MIMI_AGENT_CORE` is 0 when
`CONFIG_FREERTOS_NUMBER_OF_CORES == 1`.

## Status

Tested on one NM-CYD-C5:
- boot, Wi-Fi, Telegram
- DeepSeek (OpenAI-compatible API)
- display and touch detection
- MCP tool calls against DeepWiki

The trip planner needs the two travel servers to be running. The ESP32-S3
build is unchanged.

## Credits and license

MIT, same as upstream. © 2026 Ziboyan Wang and the MimiClaw contributors;
the C5 port, display UI and MCP client were added in this fork. The Terminus
font is under the SIL Open Font License.
