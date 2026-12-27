#!/usr/bin/env python3
"""Check the installed Groundhog identity contract without a graphical session."""

import configparser
import re
from pathlib import Path
import sys
import xml.etree.ElementTree as ET

build = Path(sys.argv[1])
data = Path(sys.argv[2])
app_id = "org.nostr.Groundhog"
# Accept either the top-level CMake build directory or its Groundhog subdir.
if not (build / f"{app_id}.desktop").is_file():
    build = build / "gnome" / "groundhog"

desktop = configparser.ConfigParser(interpolation=None)
desktop.optionxform = str
desktop.read(build / f"{app_id}.desktop", encoding="utf-8")
entry = desktop["Desktop Entry"]
assert entry["Type"] == "Application"
assert entry["Exec"] == "groundhog %U"
assert entry["Icon"] == app_id
assert entry["DBusActivatable"] == "true"
# nostr-dispatcher is the only system handler for NIP-21. Groundhog still
# accepts an explicit `groundhog nostr:npub1...` invocation via %U.
assert "x-scheme-handler/nostr" not in entry.get("MimeType", "")

service = configparser.ConfigParser(interpolation=None)
service.optionxform = str
service.read(build / f"{app_id}.service", encoding="utf-8")
assert service["D-BUS Service"]["Name"] == app_id
assert service["D-BUS Service"]["Exec"].endswith("/groundhog")

meta = ET.parse(data / f"{app_id}.metainfo.xml").getroot()
assert meta.findtext("id") == app_id
assert meta.find("launchable").text == f"{app_id}.desktop"
assert meta.find("launchable").attrib["type"] == "desktop-id"

schema = ET.parse(data / f"{app_id}.gschema.xml").getroot().find("schema")
assert schema.attrib == {"id": app_id, "path": "/org/nostr/Groundhog/"}
keys = {key.attrib["name"]: key for key in schema.findall("key")}
# check_privacy.py (groundhog-privacy-static) pins the complete key set with
# types and defaults; this only requires the identity-contract keys.
assert set(keys) >= {
    "current-npub", "current-backend", "backend-migration-version",
    "signer-method", "notifications-enabled",
    "notification-privacy", "sound-enabled", "window-width",
    "window-height", "window-maximized", "discovery-relays",
}
assert keys["current-npub"].findtext("default") == "''"
assert keys["notification-privacy"].findtext("default") == "'hidden'"
assert keys["notifications-enabled"].findtext("default") == "false"
for key in ("buzz-share-presence-default", "buzz-share-typing-default"):
    assert keys[key].attrib["type"] == "b"
    assert keys[key].findtext("default") == "false"
# No relay is contacted until the user configures one.
assert keys["discovery-relays"].findtext("default") == "[]"

resources = ET.parse(data / "groundhog.gresource.xml").getroot()
files = {node.text for node in resources.iter("file")}
assert "style.css" in files
# The app icon: the hicolor layout the icon theme reads from the resource path
# (About, the window icon), at the two sizes GNOME uses for app icons.
for size in ("512x512", "256x256"):
    assert f"icons/{size}/apps/{app_id}.png" in files
    assert (data / "icons" / size / "apps" / f"{app_id}.png").stat().st_size > 0
assert f"icons/{app_id}.svg" not in files
# Installed hicolor sizes (W30 G1): each is a square PNG of exactly its size.
import struct
for size in (48, 64, 128, 256, 512):
    png = (data / "icons" / f"{size}x{size}" / "apps" / f"{app_id}.png").read_bytes()
    assert png[:8] == b"\x89PNG\r\n\x1a\n", size
    assert struct.unpack(">II", png[16:24]) == (size, size), size
symbolic = ET.parse(data / "icons" / "symbolic" / "apps" / f"{app_id}-symbolic.svg").getroot()
assert symbolic.tag == "{http://www.w3.org/2000/svg}svg"
assert (symbolic.get("width"), symbolic.get("height"), symbolic.get("viewBox")) == ("16", "16", "0 0 16 16")
# The launcher and the software centre must not describe an earlier preview.
assert "not yet available" not in entry["Comment"]
assert "InstantMessaging" in entry["Categories"].split(";")
assert meta.find("developer").attrib["id"] == "org.nostr"
assert meta.findtext("developer/name")
assert {u.attrib["type"] for u in meta.iter("url")} >= {"homepage", "bugtracker", "vcs-browser"}
assert len(meta.findtext("summary")) <= 45 and not meta.findtext("summary").endswith(".")
# All UI is Blueprint: every .blp has its committed compiled .ui fallback, no
# .ui lacks a .blp source, and each is bundled.
blueprints = {path.stem for path in (data / "ui").glob("*.blp")}
compiled = {path.stem for path in (data / "ui").glob("*.ui")}
assert blueprints, "no Blueprint sources in data/ui"
assert blueprints == compiled, f"data/ui .blp/.ui mismatch: {sorted(blueprints ^ compiled)}"
assert {f"ui/{name}.ui" for name in blueprints} <= files
assert {name for name in files if name.startswith("ui/")} == {f"ui/{n}.ui" for n in blueprints}
window_blp = (data / "ui" / "gh-window.blp").read_text(encoding="utf-8")
assert re.findall(r'^\s*icon-name:\s*"([^"\n]+)"\s*;', window_blp, re.MULTILINE) == [app_id], (
    "gh-window.blp icon-name must match the app ID"
)
window_ui = ET.parse(data / "ui" / "gh-window.ui")
assert window_ui.findtext("./template[@class='GhWindow']/property[@name='icon-name']") == app_id, (
    "gh-window.ui icon-name must match the app ID"
)
print("Groundhog app ID, desktop, service, metadata, schema, resources and UI agree")
