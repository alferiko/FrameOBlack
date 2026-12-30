#!/bin/bash
# Leave the user's preferences and installed archive intact for rollback.
set -eu
units="$HOME/.config/systemd/user"
systemctl --user disable --now frame-adaptive-contrast.service frame-adaptive-contrast-worker.service
rm -f -- "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_frame_adaptive_contrast.json" \
    "$units/steamvr.service.d/80-frame-adaptive-contrast.conf" \
    "$units/frame-adaptive-contrast.service" "$units/frame-adaptive-contrast-worker.service"
systemctl --user daemon-reload
echo 'FrameOBlack disabled. Its Vulkan layer will unload when SteamVR exits.'
