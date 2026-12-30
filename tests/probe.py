"""Run the real Vulkan layer on artificial stereo frames only. Never open sysfs."""
from pathlib import Path
import sys
import os
import re
import tempfile
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from bridge import Bridge, COUNT, IPC


def expected(value, ratio):
    p = value / 255
    linear = p/12.92 if p <= .04045 else ((p+.055)/1.055)**2.4
    k = .75 * ratio
    if linear > k and ratio < 1:
        x = linear-k
        linear = k + x / (1 + x*(1-ratio) / ((ratio-k)*(1-k)))
    output = linear / ratio
    return round(255 * (12.92 * output if output <= .0031308 else 1.055*output**(1/2.4)-.055))


def probe(value=64, ratio=0.8):
    with tempfile.TemporaryDirectory() as tmp:
        manifest = (ROOT / "layer/manifest.json").read_text()
        Path(tmp, "ac.json").write_text(manifest.replace("@LIBRARY@", str(ROOT / "out/contrast.so")))
        env = dict(os.environ, XDG_RUNTIME_DIR=tmp, XDG_DATA_HOME=tmp, VK_LAYER_PATH=tmp, FRAME_AC_LAYER="1",
                   VK_INSTANCE_LAYERS="VK_LAYER_FRAME_adaptive_contrast")
        link = Bridge(Path(tmp) / IPC.name)
        link.send(ratio)
        proc = subprocess.Popen([ROOT / "out/ac-probe", str(value)], env=env, stdout=subprocess.PIPE, text=True)
        end = time.monotonic() + 8
        try:
            while proc.poll() is None and time.monotonic() < end:
                link.send(ratio)
                time.sleep(.04)
            output, _ = proc.communicate(timeout=1)
            stamp, pair = link.sample()
            if proc.returncode or not stamp or link.info()["pid"] != proc.pid:
                raise RuntimeError("No matching histogram received")
            rgb = [(int(x),int(y)) for x,y in re.findall(r"left=(\d+) right=(\d+)", output)]
            assert rgb and all(x==y for x,y in rgb)
            linear, codes = pair
            print(output.splitlines()[0], "scale",ratio,"rgb",rgb[-1],
                  "linear",linear.index(COUNT),"encoded",codes.index(COUNT),link.info())
            # sRGB sampler conversion accuracy can vary by one code.
            assert abs(codes.index(COUNT) - value) <= 1
            assert abs(rgb[-1][0] - expected(value, ratio)) <= 1
            return rgb[-1][0]
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            link.close()


if __name__ == "__main__":
    probe(int(sys.argv[1]), float(sys.argv[2]))
