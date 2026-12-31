"""Build the Steam Frame installer from an explicit list of runtime files."""
from hashlib import sha256
from pathlib import Path
import re
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from build import build

ROOT = Path(__file__).resolve().parent
NAME = "FrameOBlack-SteamFrame-arm64.zip"
FILES = (
    "VERSION", "README.md", "README.en.md", "NOTICE.md", "docs/BUILD.md",
    "licenses/FrameFX.txt", "licenses/OpenVR.txt", "assets/Inter.txt",
    "icons/FrameOBlack-01-contrast-80.png", "preview.png", "preview.en.png",
    "install.sh", "uninstall.sh", "frame-adaptive-contrast.service",
    "frame-adaptive-contrast-worker.service", "layer/manifest.json",
    "out/contrast.so", "dist/adaptive-contrast.pyz",
)


def put(bundle, name, data):
    entry = ZipInfo(name)
    entry.create_system = 3
    entry.external_attr = (0o100755 if name.endswith((".sh", ".so")) else 0o100644) << 16
    bundle.writestr(entry, data, compress_type=ZIP_DEFLATED, compresslevel=9)


def package():
    version = (ROOT / "VERSION").read_text(encoding="ascii").strip()
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise ValueError("Invalid VERSION")
    layer = (ROOT / "out/contrast.so").read_bytes()
    if layer[:6] != b"\x7fELF\x02\x01" or layer[16:20] != b"\x03\x00\xb7\x00":
        raise ValueError("Expected the Linux ARM64 Vulkan layer")
    build()
    output = ROOT / "dist" / NAME
    rows = []
    with ZipFile(output, "w") as bundle:
        for name in sorted(FILES):
            data = (ROOT / name).read_bytes()
            rows.append(f"{sha256(data).hexdigest()}  {name}\n")
            put(bundle, name, data)
        put(bundle, "SHA256SUMS", "".join(rows).encode("ascii"))
    with ZipFile(output) as bundle:
        bad = bundle.testzip()
        if bad:
            raise ValueError(f"Bad ZIP member {bad}")
    digest = sha256(output.read_bytes()).hexdigest()
    output.with_suffix(".zip.sha256").write_bytes(f"{digest}  {NAME}\n".encode("ascii"))
    print(f"FrameOBlack {version}  {output}  {digest}")


if __name__ == "__main__":
    package()
