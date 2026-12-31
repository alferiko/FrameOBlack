#!/bin/bash
# Run as the SteamOS user. Does not stop or restart SteamVR.
set -euo pipefail
umask 077
cd "$(dirname "$0")"
app="$HOME/.local/share/adaptive-contrast"
units="$HOME/.config/systemd/user"
layers="$HOME/.local/share/vulkan/implicit_layer.d"
test "$(uname -m)" = aarch64 && test "$(id -u)" != 0 || exit 1
test -w /sys/class/backlight/ae94000.dsi.0/brightness
test "$(cat /sys/class/backlight/ae94000.dsi.0/max_brightness)" = 459
if [[ -f SHA256SUMS ]]; then sha256sum --strict --quiet -c SHA256SUMS; fi
test -s out/contrast.so
test -s dist/adaptive-contrast.pyz
python3 -I -B dist/adaptive-contrast.pyz --version
python3 -I -B dist/adaptive-contrast.pyz status
mkdir -p "$app" "$layers" "$units/steamvr.service.d"
# Never truncate a shared object/zipapp which could still be mapped.
install -m 755 out/contrast.so "$app/contrast.so.next"
install -m 600 dist/adaptive-contrast.pyz "$app/adaptive-contrast.pyz.next"
mv -f "$app/contrast.so.next" "$app/contrast.so"
mv -f "$app/adaptive-contrast.pyz.next" "$app/adaptive-contrast.pyz"
install -m 600 licenses/FrameFX.txt "$app/LICENSE_FRAMEFX"
install -m 700 uninstall.sh "$app"
install -m 600 frame-adaptive-contrast.service frame-adaptive-contrast-worker.service "$units/"
printf '[Service]\nEnvironment=FRAME_AC_LAYER=1\n' > "$units/steamvr.service.d/80-frame-adaptive-contrast.conf"
python3 -I -B - "$app" "$layers" <<'PY'
from pathlib import Path
import sys, json
app, layers = map(Path, sys.argv[1:])
manifest = json.loads(Path("layer/manifest.json").read_text())
manifest["layer"]["library_path"] = str(app / "contrast.so")
out = layers / "VkLayer_frame_adaptive_contrast.json"
tmp = out.with_suffix(".tmp")
tmp.write_text(json.dumps(manifest, indent=2))
tmp.replace(out)
PY
systemctl --user daemon-reload
systemctl --user enable frame-adaptive-contrast-worker.service frame-adaptive-contrast.service
echo 'FrameOBlack installed. It will load the next time SteamVR starts.'
