# <img src="icons/FrameOBlack-01-contrast-80.png" width="36" height="36" alt=""> FrameOBlack — Adaptive Contrast for Steam Frame

[Русский](README.md) · **English** · [Project website](https://alferiko.github.io/FrameOBlack/) · [Latest release](https://github.com/alferiko/FrameOBlack/releases/latest) · [Build guide](docs/BUILD.md)

**FrameOBlack** is a SteamVR overlay for Valve Steam Frame. If blacks look gray in dark VR scenes, its adaptive backlight control dims both LCD panels while a Vulkan shader brightens shadows and midtones to preserve detail. You can adjust the strength without leaving your game.

**Version 1.0.0** · [Download ZIP for SteamOS ARM64](https://github.com/alferiko/FrameOBlack/releases/latest/download/FrameOBlack-SteamFrame-arm64.zip) · [SHA-256](https://github.com/alferiko/FrameOBlack/releases/latest/download/FrameOBlack-SteamFrame-arm64.zip.sha256)

<p align="center">
  <img src="preview.en.png" width="720" alt="FrameOBlack SteamVR overlay showing adaptive contrast strength, LCD backlight level and scene brightness">
</p>

## Installation

1. Download `FrameOBlack-SteamFrame-arm64.zip` and extract the entire archive to a separate folder **on your Steam Frame**.
2. Open a terminal in the folder containing `install.sh`. Run the installer as your regular SteamOS user without `sudo`.

   ```sh
   bash install.sh
   ```

3. Restart SteamVR. Open the **FrameOBlack** dashboard tab, select **EN** in the header and turn the effect on. The tab and backlight service start with SteamVR from then on.

On a fresh install the effect is off, strength is set to 50% and the interface is in Russian. Start at 50% and compare the same dark scene with the effect on and off. Allow a few seconds for the backlight to settle after enabling it.

## Controls

- **RU / EN** in the header switches the interface language. FrameOBlack saves the language separately and leaves the effect settings unchanged.
- Adjust **Effect strength** from 0 to 100% in steps of 5 percentage points using the slider or the **−** and **+** buttons. Reset returns strength to 50% without changing the on/off switch.
- Turn the effect off or set strength to 0% to restore the original backlight level. If you adjust brightness in SteamVR, FrameOBlack uses your new setting as the baseline.

### Reading the dashboard

| Indicator | Meaning |
|---|---|
| Backlight | Percentage of the original backlight code. For example, `268 / 338` gives 79%, a 21% reduction. |
| Scene brightness | Average of the brightest linear RGB channel at each sample point across both eyes. |
| Backlight code | Current code / original code. |
| Refresh rate | Display refresh rate in Hz. |

The backlight percentage comes from the driver code. Measuring luminance in nits requires a photometer.

## How it works

A Vulkan layer samples the stereo frame before applying any correction. The **Hybrid** algorithm gives 40% weight to average scene brightness and the area covered by bright regions. The remaining 60% comes from the brightness distribution of highlights. Dimming starts after a 250 ms delay and ramps up gradually. The backlight recovers faster when the scene gets brighter.

The service adjusts the backlight up to 16 times per second. The shader uses the actual code read back from the driver to boost RGB in linear space and gently compress highlights.

### Limitations

- Both eyes share a single backlight setting. There are no local dimming zones. White text and highlights may look dimmer against a dark background.
- Version 1.0.0 requires a 4320 × 2160 SDR stereo frame and a writable backlight interface with a maximum code of 459. On a fully black frame at 100% strength, the target is about 24% of the original code, with a lower limit of 81. If the original code is already below 81, FrameOBlack leaves it unchanged.
- FrameOBlack leaves sleeping displays off. It holds the original brightness for two seconds after wake, activation, a manual brightness adjustment or a detected refresh rate change.
- If frame data stops for over 350 ms, the service restores the baseline unless another source has changed the backlight. The shader stops compensating after 400 ms without a command.

## Updating

Turn the effect off in the dashboard and stop both services.

```sh
systemctl --user stop frame-adaptive-contrast.service frame-adaptive-contrast-worker.service
```

Extract the new archive to a fresh folder, run `bash install.sh` there and restart SteamVR. Always update the app and Vulkan layer together. Your language and strength settings carry over. Turn the effect back on.

## Checking status

Run this command on the headset to see the current settings and service status.

```sh
python3 -I -B "$HOME/.local/share/adaptive-contrast/adaptive-contrast.pyz" status
```

The output includes the app `version`, the dashboard `language` and the Hybrid settings in `config`. Check `live.mode` for the current service state.

| State | Meaning |
|---|---|
| `active` | Adaptation is running. |
| `off` | The effect is off or strength is zero. |
| `pending` | The service is waiting for the displays to wake up or for new frames to arrive. |
| `warming` | The two-second delay before adaptation is in progress. |
| `offline` / `error` | The status is stale or an error occurred. Check the service logs. |

```sh
journalctl --user -u frame-adaptive-contrast-worker.service -u frame-adaptive-contrast.service -n 40 --no-pager
```

## Uninstalling

```sh
bash "$HOME/.local/share/adaptive-contrast/uninstall.sh"
```

Restart SteamVR to unload the Vulkan layer. The script removes the layer registration and both user services. It leaves the app files in `~/.local/share/adaptive-contrast/` and your preferences in `~/.config/adaptive-contrast/` for reinstallation.

[Building from source](docs/BUILD.md) · [Third-party notices and licenses](NOTICE.md)
