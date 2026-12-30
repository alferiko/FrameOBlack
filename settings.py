"""Separate dashboard and controller preferences. Metering lives in the runtime directory."""
import json
import os
from pathlib import Path
import tempfile
import time

RUNTIME = Path(os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{getattr(os, 'getuid', lambda: 0)()}")
CONFIG = Path.home() / ".config/adaptive-contrast/settings.json"
LANGUAGE = CONFIG.with_name("language")
LANGUAGES = ("ru", "en")
STATUS = RUNTIME / "frame-ac-status.json"
IPC = RUNTIME / "frame-ac-v3"


def _write(path, value):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, delete=False) as f:
        json.dump(value, f, allow_nan=False)
    try:
        os.replace(f.name, path)
    finally:
        Path(f.name).unlink(missing_ok=True)


def read_language():
    try:
        value = json.loads(LANGUAGE.read_bytes())
        if value in LANGUAGES:
            return value
    except (OSError, ValueError):
        pass
    return "ru"


def write_language(value):
    if value not in LANGUAGES:
        raise ValueError("Invalid UI language")
    _write(LANGUAGE, value)


def _valid(on, value):
    return type(on) is bool and type(value) is int and 0 <= value <= 100


def read_config():
    try:
        d = json.loads(CONFIG.read_bytes())
        if _valid(d["enabled"], d["strength"]):
            # Older versions stored a profile. Only the two controls survive.
            return {"enabled": d["enabled"], "strength": d["strength"]}
    except (OSError, KeyError, TypeError, ValueError):
        pass
    return {"enabled": False, "strength": 50}


def write_config(enabled, strength):
    if not _valid(enabled, strength):
        raise ValueError("Invalid FrameOBlack setting")
    _write(CONFIG, dict(enabled=enabled, strength=strength))


def read_status():
    try:
        data = json.loads(STATUS.read_bytes())
        if 0 <= time.monotonic() - data["time"] < 2:
            return data
    except (OSError, KeyError, TypeError, ValueError):
        pass
    return {"mode": "offline"}


def publish(**values):
    _write(STATUS, dict(time=time.monotonic(), **values))
