#!/usr/bin/env python3
"""Generate ui/main.json and stations_generated.h from stations.json.

Run tools/fetch_font.py and provide ui/logos/<id>.png first (both are embedded into the UI bundle).
Layout notes (480x480 panel with R60 rounded corners): keep important content
inside the visible area; the volume slider sits on the right edge below y=130.
"""
import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
BOLD = "fonts/DejaVuSans-Bold.ttf"
JP_BOLD = "fonts/NotoSansCJKjp-Bold.otf"   # station names (Japanese); SIL OFL 1.1
ID_CHARSET = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-"
STATUS_CHARSET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz "

BG = "#101010"
ORANGE = "#FF5A1F"
OFF_WHITE = "#F6F6F3"
GRAY = "#9A9A96"
DARK_GRAY = "#2A2A28"


def main() -> int:
    if not (HERE / "stations.json").is_file():
        sys.exit("missing stations.json: copy stations.example.json and edit it")
    config = json.loads((HERE / "stations.json").read_text())["stations"]
    stations = [s["id"] for s in config]
    names = [s["name"] for s in config]
    count = len(stations)
    if not (HERE / "ui" / "fonts" / "NotoSansCJKjp-Bold.otf").is_file():
        sys.exit("missing ui/fonts/NotoSansCJKjp-Bold.otf: run tools/fetch_font.py")
    for station_id in stations:
        if not (HERE / "ui" / "logos" / f"{station_id}.png").is_file():
            sys.exit(f"missing ui/logos/{station_id}.png: add one or run tools/make_placeholder_logos.py")

    objs = []

    def add(obj):
        objs.append(obj)
        return len(objs) - 1

    def label(parent, x, y, w, h, text, size, color, **extra):
        return add({"type": "label", "parent": parent, "x": x, "y": y, "w": w, "h": h,
                    "text": text, "font_size": size, "fg_color": color, "font": BOLD,
                    "text_align": "center", **extra})

    # ------------------------------------------------------------ station view
    # One screen: a cyclic horizontal flow of stations (logo card, name, position) that the user
    # swipes, with the playback controls fixed on top. The controller reads the flow's page.
    ascii_printable = "".join(chr(c) for c in range(0x20, 0x7F))
    # The flow covers only the logo and name band (x 0..404, y 120..420), so the control row
    # on top and the volume column on the right never start a swipe. Page coordinates are
    # relative to this viewport.
    flow = add({"type": "page_flow", "parent": -1, "x": 0, "y": 120, "w": 404, "h": 300,
                "name": "stations", "cyclic": True, "bar_height": 0, "enabled": True, "page_count": count,
                "pages": [f"page_{i}" for i in range(count)]})
    for i, (station_id, name) in enumerate(zip(stations, names)):
        page = add({"type": "container", "parent": flow, "x": i * 404, "y": 0, "w": 404, "h": 300,
                    "name": f"page_{i}"})
        add({"type": "container", "parent": page, "x": 48, "y": 10, "w": 348, "h": 180,
             "radius": 28, "bg_color": "#FFFFFF"})
        add({"type": "image", "parent": page, "x": 54, "y": 25, "w": 336, "h": 150,
             "image": f"logos/{station_id}.png", "codec": "speed"})
        label(page, 48, 208, 348, 56, name, 38, OFF_WHITE, font=JP_BOLD, overflow="ellipsis")
        label(page, 48, 270, 348, 30, f"{i + 1} / {count}", 22, GRAY)
    # Fixed controls (painted after the flow, so they stay above it while it moves).
    toggle = add({"type": "button", "parent": -1, "x": 48, "y": 50, "w": 56, "h": 56,
                  "radius": 28, "bg_color": ORANGE, "name": "toggle", "callback": "toggle"})
    pause = add({"type": "container", "parent": toggle, "x": 0, "y": 0, "w": 56, "h": 56,
                 "name": "icon_pause", "bind": "icon_pause", "bind_target": "visible"})
    add({"type": "container", "parent": pause, "x": 17, "y": 16, "w": 8, "h": 24,
         "radius": 2, "bg_color": BG})
    add({"type": "container", "parent": pause, "x": 31, "y": 16, "w": 8, "h": 24,
         "radius": 2, "bg_color": BG})
    label(toggle, 3, 8, 56, 40, "\u25b6", 28, BG, font=JP_BOLD, name="icon_play",
          bind="icon_play", bind_target="visible", hidden=True)
    add({"type": "label", "parent": -1, "x": 116, "y": 64, "w": 250, "h": 30, "text": " ",
         "font_size": 22, "fg_color": ORANGE, "font": BOLD, "text_align": "left",
         "name": "station_status", "bind": "station_status",
         "font_charset": STATUS_CHARSET + "LIVE"})
    label(-1, 404, 104, 56, 24, "VOL", 18, GRAY)
    add({"type": "slider", "parent": -1, "x": 418, "y": 140, "w": 36, "h": 230,
         "vertical": True, "min": 0, "max": 100, "value": 60, "track_size": 12,
         "bg_color": DARK_GRAY, "fg_color": ORANGE, "knob_color": OFF_WHITE,
         "name": "volume", "callback": "volume"})

    # ------------------------------------------------------------ lock view
    # Date, time, the playing station's logo and the playback state on black. The overlay
    # is a vertical two-page flow: swiping the first page up reveals an empty second page,
    # which the controller treats as "unlock". Page 2 has no background so the player view
    # shows through while the lock slides away.
    lock = add({"type": "container", "parent": -1, "x": 0, "y": 0, "w": 480, "h": 480,
                "name": "view_lock", "bind": "view_lock", "bind_target": "visible", "hidden": True})
    lock_flow = add({"type": "page_flow", "parent": lock, "x": 0, "y": 0, "w": 480, "h": 480,
                     "name": "lock_flow", "axis": "vertical", "page_count": 2, "bar_height": 0,
                     "pages": ["lock_page", "lock_open"]})
    # Any tap on the black page wakes a dimmed screen; the badge button toggles playback.
    page = add({"type": "container", "parent": lock_flow, "x": 0, "y": 0, "w": 480, "h": 480,
                "name": "lock_page", "bg_color": "#000000",
                "events": [{"event": "click", "action": "call", "callback": "lock_wake", "arg": 0}]})
    # The date is Korean, e.g. "2026년 12월 13일 (일)": the bundle bakes just these glyphs.
    date_charset = "0123456789 ()" + "년월일화수목금토" + "시간동기중"
    label(page, 20, 68, 440, 38, " ", 28, GRAY, font=JP_BOLD, name="lock_date", bind="lock_date",
          font_charset=date_charset)
    label(page, 40, 108, 400, 116, " ", 104, OFF_WHITE, name="lock_time", bind="lock_time",
          font_charset="0123456789:-")
    # The logo card is its own horizontal flow: while locked, only a swipe on the card changes
    # the station (the station flow behind the lock is disabled). Pages are card-sized.
    card_flow = add({"type": "page_flow", "parent": page, "x": 90, "y": 256, "w": 300, "h": 112,
                     "name": "lock_stations", "cyclic": True, "bar_height": 0, "page_count": count,
                     "pages": [f"lock_card_{i}" for i in range(count)]})
    for i, station_id in enumerate(stations):
        card = add({"type": "container", "parent": card_flow, "x": i * 300, "y": 0, "w": 300, "h": 112,
                    "radius": 24, "bg_color": "#FFFFFF", "name": f"lock_card_{i}"})
        add({"type": "image", "parent": card, "x": 12, "y": 6, "w": 224, "h": 100,
             "image": f"logos/{station_id}.png", "codec": "speed"})
    badge = add({"type": "button", "parent": page, "x": 326, "y": 284, "w": 56, "h": 56,
                 "radius": 28, "bg_color": ORANGE, "name": "lock_toggle", "callback": "lock_toggle"})
    lock_pause = add({"type": "container", "parent": badge, "x": 0, "y": 0, "w": 56, "h": 56,
                      "name": "lock_icon_pause", "bind": "lock_icon_pause", "bind_target": "visible"})
    add({"type": "container", "parent": lock_pause, "x": 17, "y": 17, "w": 7, "h": 22,
         "radius": 2, "bg_color": BG})
    add({"type": "container", "parent": lock_pause, "x": 32, "y": 17, "w": 7, "h": 22,
         "radius": 2, "bg_color": BG})
    label(badge, 2, 8, 56, 40, "\u25b6", 28, BG, font=JP_BOLD, name="lock_icon_play",
          bind="lock_icon_play", bind_target="visible", hidden=True)
    label(page, 40, 378, 400, 30, " ", 22, ORANGE, name="lock_status", bind="lock_status",
          font_charset=STATUS_CHARSET + "LIVE")
    label(page, 140, 412, 200, 30, "^", 30, GRAY)
    label(page, 90, 440, 300, 26, "Swipe up to unlock", 20, GRAY)
    add({"type": "container", "parent": lock_flow, "x": 0, "y": 480, "w": 480, "h": 480,
         "name": "lock_open"})

    scene = {"screen": "radio", "w": 480, "h": 480, "screen_bg": BG, "font": BOLD,
             "default_font_size": 24, "swipe": False, "objects": objs}
    (HERE / "ui" / "main.json").write_text(json.dumps(scene, indent=2, ensure_ascii=False) + "\n")

    ids = ",\n".join(f'    "{i}"' for i in stations)
    name_lines = ",\n".join('    "' + n.replace("\\", "\\\\").replace('"', '\\"') + '"' for n in names)
    (HERE / "stations_generated.h").write_text(
        "// SPDX-License-Identifier: Apache-2.0\n"
        "// Generated by tools/gen_scene.py from stations.json. Do not edit.\n"
        "#pragma once\n\n"
        f"#define APP_RADIO_STATION_COUNT {count}\n\n"
        f"static const char *const k_station_ids[APP_RADIO_STATION_COUNT] = {{\n{ids},\n}};\n\n"
        f"static const char *const k_station_names[APP_RADIO_STATION_COUNT] = {{\n{name_lines},\n}};\n")
    print(f"{count} stations, {len(objs)} objects")
    return 0


if __name__ == "__main__":
    sys.exit(main())
