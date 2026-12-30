"""Single writer. No network, root, VCOM, EEPROM, gamma or SteamVR settings writes."""
import os
from pathlib import Path
import re
import signal
import socket
import time
from backlight import Backlight
from bridge import Bridge
from curve import AdaptiveCurve
from settings import publish, read_config

STATE = Path("/sys/kernel/debug/dri/ae01000.display-controller/state")
MAX_AGE = 0.35
INTERVAL = 1/16
WAKE_NS = 2_000_000_000


def refresh_rate():
    try:
        match = re.search(rb'mode: "2\*2160x2160_(\d+)"', STATE.read_bytes())
        if match:
            return int(match.group(1))
    except OSError:
        pass
    return 0


def watchdog():
    address = os.environ.get("NOTIFY_SOCKET")
    if address:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.settimeout(.1)
            sock.sendto(b"WATCHDOG=1", "\0"+address[1:] if address.startswith("@") else address)


class Controller:
    def __init__(self, light, link):
        self.light = light
        self.link = link
        self.curve = AdaptiveCurve()
        self.last = self.start = self.ready = self.previous = 0
        self.hz = 0
        self.actual = 1.0
        self.running = False

    def stop(self):
        try:
            self.light.restore()
        finally:
            self.link.send()
            self.last = self.start = self.ready = self.previous = 0
            self.running = False
            self.actual = self.curve.reset()

    def tick(self, cfg, now_ns, hz=0):
        if not (cfg["enabled"] and cfg["strength"]):
            if self.running:
                self.stop()
            return "off"

        if (not self.running or self.hz != hz or
                now_ns - self.previous > MAX_AGE * 1e9):
            self.start = now_ns
            self.ready = 0
            self.running = True
            self.hz = hz
        self.previous = now_ns

        # Start at unity, metering only. Never dim until fresh, valid stereo
        # samples arrive. Expired samples cannot keep a previous scale alive.
        stamp, hist = self.link.sample()
        info = self.link.info()
        if info["layer"] in (1, 2):
            self.stop()
            return "error"
        # Configuration reads may straddle a present since the tick began.
        age = max(now_ns, time.monotonic_ns()) - stamp
        fresh = (hist is not None and stamp > self.start and self.start < now_ns and info["layer"] == 4
                 and 0 <= age <= MAX_AGE * 1e9)
        base = self.light.base
        self.light.observe()
        if not self.light.awake or base != self.light.base:
            self.start = now_ns
            fresh = False

        # Require two seconds of continuous fresh samples at the native
        # non-zero level. Restart the hold on sleep, lost frames or a slider move.
        if not fresh:
            self.ready = 0
        elif not self.ready:
            self.ready = now_ns + WAKE_NS
        if not fresh or now_ns < self.ready:
            self.actual = self.light.restore()
            if not self.light.awake or base != self.light.base:
                self.ready = 0
            self.last = 0
            self.curve.reset()
            self.link.send(1.0 if self.light.awake else None)
            return "warming" if self.ready else "pending"

        if stamp > self.last:
            dt = (stamp - self.last) / 1e9 if self.last else INTERVAL
            self.last = stamp
            request = self.curve.update(hist, cfg["strength"], dt)
            self.actual = self.light.update(request)
        if not self.light.awake or self.light.base != base:
            self.stop()
            return "pending"
        self.link.send(self.actual)
        return "active"


def run():
    stopping = False

    def halt(*_):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGINT, halt)
    signal.signal(signal.SIGTERM, halt)
    link = Bridge()
    light = Backlight()
    state = Controller(light, link)
    next_hz = next_status = 0
    prev = None
    hz = 0
    try:
        state.stop()
        while not stopping:
            ns = time.monotonic_ns()
            t = ns/1e9
            cfg = read_config()
            if t >= next_hz:
                hz = refresh_rate()
                next_hz = t + 3
            try:
                mode = state.tick(cfg, ns, hz)
            except OSError as exc:
                print("Backlight disabled:", exc, flush=True)
                state.stop()
                mode = "error"
            if t >= next_status or prev != mode:
                publish(mode=mode, scale=state.actual, scene=state.curve.scene,
                        hz=hz, base=light.base, **link.info())
                next_status = t + (.25 if mode == "active" else .7)
                prev = mode
                watchdog()
            delay = INTERVAL if cfg["enabled"] and cfg["strength"] and light.awake else .22
            time.sleep(max(.005, delay - (time.monotonic()-t)))
    finally:
        try:
            state.stop()
        finally:
            link.close()
