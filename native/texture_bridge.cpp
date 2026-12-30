// The Python dashboard owns the OpenVR session and both handles. No second
// VR_Init/VR_Shutdown here. Only this process's main tab uses a GPU image.
#include "texture.hpp"
#include <cstring>

namespace {
struct Tab {
    rec::DashboardTexture texture{"FrameOBlack"};
    foc::Image frame{1024, 768};
    bool submitted = false;
};

int present(Tab& tab, vr::VROverlayHandle_t handle, bool reopen) {
    auto* overlay = vr::VROverlay();
    if (!overlay || !handle) return -1;
    if (reopen) tab.texture.reopen(*overlay, handle);
    auto err = tab.texture.submit(*overlay, handle, tab.frame);
    if (err) return -static_cast<int>(err);
    tab.submitted = true;
    return tab.texture.usesVulkan() ? 1 : 0;
}
}

#define EXPORT extern "C" __attribute__((visibility("default")))

EXPORT Tab* vcom_texture_new() noexcept {
    try { return new Tab; }
    catch (...) { return nullptr; }
}

// 1 = persistent Vulkan image, 0 = raw compatibility mode, negative = error.
// A null buffer means the tab has reopened. Re-send only if SteamVR lost it.
EXPORT int vcom_texture_submit(Tab* tab, std::uint64_t handle, const void* pixels,
                               std::size_t length) noexcept {
    if (!tab) return -1;
    if (pixels) {
        if (length != tab->frame.rgba.size()) return -1;
        std::memcpy(tab->frame.rgba.data(), pixels, length);
    } else if (length || !tab->submitted) {
        return -1;
    }
    try { return present(*tab, handle, !pixels); }
    catch (...) { return -1; }
}

EXPORT void vcom_texture_delete(Tab* tab) noexcept {
    delete tab;
}
