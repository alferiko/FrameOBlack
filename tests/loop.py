"""End-to-end check with headless Vulkan, fake backlight, and isolated IPC."""
from pathlib import Path
import os
import re
import sys
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from worker import Controller
from backlight import Backlight
from bridge import Bridge, IPC


def main():
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        manifest = (ROOT / "layer/manifest.json").read_text()
        (folder / "ac.json").write_text(manifest.replace("@LIBRARY@", str(ROOT / "out/contrast.so")))
        env = dict(os.environ, XDG_RUNTIME_DIR=tmp, XDG_DATA_HOME=tmp, VK_LAYER_PATH=tmp,
                   FRAME_AC_LAYER="1", AC_LONG_TEST="1",
                   VK_INSTANCE_LAYERS="VK_LAYER_FRAME_adaptive_contrast")
        link = Bridge(folder / IPC.name)
        light = folder / "brightness"
        light.write_text("338")
        (folder / "max_brightness").write_text("459")
        journal = folder / "journal"
        ctl = Controller(Backlight(light, journal), link)
        ctl.stop()
        proc = subprocess.Popen([ROOT / "out/ac-probe", "0"], stdout=subprocess.PIPE, text=True, env=env)
        states = {}
        start = time.monotonic()
        try:
            while proc.poll() is None and time.monotonic()-start < 14:
                dt = time.monotonic()-start
                cfg = dict(enabled=dt < 8, strength=100)
                mode = ctl.tick(cfg, time.monotonic_ns(), 120)
                states.setdefault(mode, []).append(int(light.read_text()))
                time.sleep(1/16)
            out, _ = proc.communicate(timeout=1)
            rgb = [(int(x),int(y)) for x,y in re.findall(r"left=(\d+) right=(\d+)", out)]
            print("backlight", states, "stereo levels", sorted(set(rgb)))
            print(link.info())
            assert proc.returncode == 0 and set(states["warming"]) == {338}
            assert min(states["active"]) == states["active"][-1] == 81
            assert states["off"][-1] == 338 and not journal.exists()
            assert rgb and set(rgb) == {(0,0)}
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            ctl.stop()
            link.close()


if __name__ == "__main__":
    main()
