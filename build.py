"""Build the portable dashboard and worker zipapp. The GPU layer builds on target."""
from pathlib import Path
from zipfile import ZipFile, ZipInfo, ZIP_DEFLATED
from build_ui import add_ui

ROOT = Path(__file__).parent
OUT = ROOT / "dist"


def build():
    OUT.mkdir(exist_ok=True)
    path = OUT / "adaptive-contrast.pyz"
    with ZipFile(path, "w") as archive:
        add_ui(archive)
        for f in ("__main__.py", "settings.py", "bridge.py", "worker.py", "curve.py", "backlight.py",
                  "LICENSE_FRAMEFX", "VERSION"):
            source = "licenses/FrameFX.txt" if f == "LICENSE_FRAMEFX" else f
            archive.writestr(ZipInfo(f), (ROOT / source).read_bytes(), compress_type=ZIP_DEFLATED)
    print(path, path.stat().st_size)


if __name__ == "__main__":
    build()
