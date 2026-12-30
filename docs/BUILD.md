# Building FrameOBlack

[Русский](../README.md) · [English](../README.en.md)

The installer targets Linux ARM64 on Steam Frame. The Python UI generator runs on the build computer. Only the two native shared libraries have to target the headset.

## Native libraries

Use Bash, Git, a C++20 compiler, glslangValidator, spirv-val and the OpenVR and Vulkan headers. The following example cross-compiles on Ubuntu 24.04 or WSL from the repository root. For a native ARM64 build, set `CXX=g++`.

```sh
git clone https://github.com/ValveSoftware/openvr.git .deps/openvr
git -C .deps/openvr checkout --detach 0924064316de3effbcd1acf1e309182a2deb1c05
git clone --branch v1.4.321 --depth 1 https://github.com/KhronosGroup/Vulkan-Headers.git .deps/Vulkan-Headers
export OPENVR_SDK="$PWD/.deps/openvr"
export VULKAN_HEADERS="$PWD/.deps/Vulkan-Headers/include"
export CXX=aarch64-linux-gnu-g++
sh build_texture.sh
bash compile.sh
```

OpenVR supplies `headers/openvr.h` and the ARM64 link library. At runtime the bridge loads the headset's OpenVR library from `/opt/steamvr/bin/linuxarm64`. The bridge is packaged inside the Python application. The Vulkan layer stays separate.

| Output | Purpose |
| --- | --- |
| `out/contrast_texture.so` | Persistent dashboard texture |
| `out/contrast.so` | Stereo metering and pixel compensation |

## Dashboard and installer

Use Python 3.10 or later with Pillow. The matching static Inter fonts and the application icon are in the repository. The following commands run from the project root on Linux or Windows after the two ARM64 libraries have been built.

```sh
python3 -m pip install -r requirements-build.txt
python3 -B build_ui.py
python3 -B -m unittest discover -s tests
python3 -B package.py
python3 -I -B dist/adaptive-contrast.pyz --version
```

The two previews are rendered from the same RGBA assets that the dashboard uses. The tests use simulated brightness files and synthetic frames. Keeping the OpenVR checkout available also enables the function table index check.

`package.py` rebuilds the Python application and writes `dist/FrameOBlack-SteamFrame-arm64.zip` and its SHA-256 sidecar. To verify the download, put both files in the same folder and run the following command there.

```sh
sha256sum -c FrameOBlack-SteamFrame-arm64.zip.sha256
```

The installer verifies the payload against the internal `SHA256SUMS` before installing files. It does not restart SteamVR. See the [installation and upgrade guide](../README.en.md).

## Optional GPU checks

On a Steam Frame development system with native Vulkan headers, the Vulkan loader development library and a working Vulkan device, build the test executable and run the isolated checks. These tests use temporary IPC paths and simulated backlight files.

```sh
CXX=g++ WITH_PROBE=1 bash compile.sh
python3 -B tests/probe.py 64 0.8
python3 -B tests/loop.py
```

After installation, run `python3 -I -B tests/check_tab.py` while SteamVR is running to check the registered tab without bringing it to the foreground.
