# stream_radio

A small internet-radio style player for the **ESP-Mosaico** (ESP32-S31, 480×480 touch AMOLED).
It plays continuous **AAC (ADTS)** streams served over HTTPS by a server you run, and shows them in a
touch UI built with GSP. Think of it as a sample for trying "play a stream from my own backend" on
the device.

> This repository contains no streams, logos or server code. You bring your own server and
> content; only play audio you have the right to play.

## What it does

- One screen: swipe the logo area left/right to pick a stream; the last one is remembered.
- Play/pause button and a volume slider. Swiping while playing switches to the new stream after
  about 0.7 s; swiping while stopped only changes the selection.
- Lock screen (AI button): date, time, the current stream's logo and its state. The screen dims after
  5 s and brightens on touch; swipe up (or press AI again) to unlock. The logo card can still be
  swiped there to change stream.
- Boot button: stop and return to Vibe Mode.
- Wi-Fi credentials come from Vibe Mode's shared settings; the clock is set over NTP (fixed to
  UTC+9, change `setenv("TZ", ...)` in `main/main.c`). The lock screen writes the date in Korean.
- The volume starts at 60 on every start; it is not saved.

## Server contract

The player issues `GET <base>/stream/<id>.aac` over HTTPS and expects:

- A certificate that chains to a public CA (the ESP-IDF certificate bundle). A self-signed
  certificate is rejected.
- `200` with an endless AAC stream in ADTS framing (it is decoded with SBR enabled, so HE-AAC works;
  other AAC profiles are untested). Redirects are not followed, so answer on the requested URL.
- Response headers within about 3 s. If no audio arrives for 9 s, the player reconnects.
- On any other status the player retries with a 1–8 s backoff and shows `Error` after about 60 s of
  continuous failure. The start of a short plain-text body, if present, is written to the device log,
  so never put secrets in it.
- Optionally, a short burst of audio right after connecting makes playback start faster: playback
  begins once 40 KB are buffered (about 6.5 s of audio at 49 kbps).
- Optionally, token authentication: define `STREAM_TOKEN` in `stream_config.local.h` and each request
  carries `Authorization: Bearer <token>`. The token is compiled into the firmware.

The server can produce that stream from anything: a live source, or files transcoded to AAC and sent as one
continuous stream. There is no seek, duration or playlist support: stopping drops the connection and
playing again reconnects.

## Setup

This is a project for the [ESP-Mosaico vibe workspace](https://github.com/esp-mosaico/esp-mosaico-vibe);
it does not build on its own. Set up the workspace first (its README covers Python and the pinned
ESP-IDF), then clone this repository into its `projects/` folder:

```sh
# from the workspace root
git submodule update --init submodule/esp-mosaico-utils submodule/esp-mosaico-bsp
git clone https://github.com/yeremiel/stream-radio.git projects/stream-radio
cd projects/stream-radio
```

The commands in this section run from the project folder.

1. **Stream server URL** (private, never commit it):
   ```sh
   cp components/app_stream/stream_config.example.h components/app_stream/stream_config.local.h
   # edit STREAM_BASE_URL in the new file
   ```
2. **Streams**: copy `components/app_radio/stations.example.json` to `stations.json` next to it and
   list your ids and names. An id is used as it is in the URL and in file names, so stick to letters,
   digits, `-` and `_`.
3. **Logos and font**:
   ```sh
   python components/app_radio/tools/make_placeholder_logos.py   # or put your own PNGs in ui/logos/<id>.png
   python components/app_radio/tools/fetch_font.py               # Noto Sans CJK JP Bold (OFL 1.1)
   python components/app_radio/tools/gen_scene.py                # generates ui/main.json and stations_generated.h
   ```
   Your own logos are PNG files of 336×150 pixels.
4. Build and install with the workspace tool (see below). Wi-Fi must already be set up in Vibe Mode.

`stream_config.local.h`, `stations.json` and the generated files are git-ignored on purpose.

## Build, simulate, install

From the ESP-Mosaico workspace root (this project lives under `projects/`):

```sh
python mosaico.py project sim --project projects/stream-radio --interactive
python mosaico.py iris system-update --project projects/stream-radio
```

Use `system-update` for new apps or changed resources/layouts, including any change to the stream
list or logos (run `gen_scene.py` again first). The same GSP scene and portable C
controller run in the PC simulator (`components/app_radio/host`) and on the device; the host adapter
plays a scripted state sequence instead of real audio.

## Troubleshooting

The status next to the play button says where it is:

| Status | Meaning and what to check |
| --- | --- |
| `Connecting` | Waiting for Wi-Fi or the server. Check the Wi-Fi settings in Vibe Mode and the URL. |
| `Buffering` | Connected, filling the buffer. If it stays, the server sends audio too slowly. |
| `Reconnecting` | The stream dropped or stalled; it retries by itself. |
| `Error` | It gave up: no Wi-Fi, or about 60 s of failed requests. Press play to try again. |

The device log shows the HTTP status of a refused request (`401` usually means a missing or wrong
token). From the workspace root:

```sh
python mosaico.py iris logs --project projects/stream-radio --snapshot
```

## Layout

- `components/app_radio`: scene generator, portable UI controller and the PC simulator adapter.
- `components/app_stream`: Wi-Fi, HTTPS stream download, AAC decode and speaker output.
- `components/app_display`: BSP-to-GSP display and touch glue.
- `components/app_config`: reads the shared settings stored by Vibe Mode.
- `main`: device startup, buttons, brightness, NTP and remembering the last stream.

## Known limits

- The UI bundle must fit the 1 MiB `ui_apps` partition: many streams or large logos will not.
- Stream names are baked into the UI at build time (no dynamic fonts on this device yet), so the
  list is static.
- Only AAC (ADTS) is decoded.

## License

Apache-2.0 for the code. The bundled DejaVu fonts keep their own license (`components/app_radio/ui/fonts/LICENSE`).
