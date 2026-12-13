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
  UTC+9, change `setenv("TZ", ...)` in `main/main.c`).

## Server contract

The player issues `GET <base>/stream/<id>.aac` over HTTPS and expects:

- `200` with an endless AAC stream in ADTS framing (it is decoded with SBR enabled, so HE-AAC works;
  other AAC profiles are untested).
- On any other status the player shows an error and retries; a short plain-text body, if present, is
  logged to help debugging.
- Optionally, a short burst of audio right after connecting makes playback start faster.
- Optionally, token authentication: define `STREAM_TOKEN` in `stream_config.local.h` and each request
  carries `Authorization: Bearer <token>`. The token is compiled into the firmware.

The server can produce that stream from anything: a live source, or files transcoded to AAC and sent as one
continuous stream. There is no seek, duration or playlist support: stopping drops the connection and
playing again reconnects.

## Setup

1. **Stream server URL** (private, never commit it):
   ```sh
   cp components/app_stream/stream_config.example.h components/app_stream/stream_config.local.h
   # edit STREAM_BASE_URL in the new file
   ```
2. **Streams**: copy `components/app_radio/stations.example.json` to `stations.json` and list your
   ids and names.
3. **Logos and font**:
   ```sh
   python components/app_radio/tools/make_placeholder_logos.py   # or put your own PNGs in ui/logos/<id>.png
   python components/app_radio/tools/fetch_font.py               # Noto Sans CJK JP Bold (OFL 1.1)
   python components/app_radio/tools/gen_scene.py                # generates ui/main.json and stations_generated.h
   ```
4. Build and install with the workspace tool (see below). Wi-Fi must already be set up in Vibe Mode.

`stream_config.local.h`, `stations.json` and the generated files are git-ignored on purpose.

## Build, simulate, install

From the ESP-Mosaico workspace root (this project lives under `projects/`):

```sh
python mosaico.py project sim --project projects/stream-radio --interactive
python mosaico.py iris system-update --project projects/stream-radio
```

Use `system-update` for new apps or changed resources/layouts. The same GSP scene and portable C
controller run in the PC simulator (`components/app_radio/host`) and on the device; the host adapter
plays a scripted state sequence instead of real audio.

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
