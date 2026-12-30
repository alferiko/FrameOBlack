#pragma once
// Retain the include order used to build the released ARM64 bridge.
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <ctime>
#include <tuple>

namespace foc {
// The dashboard needs only the RGBA buffer from FrameOClock's Image type.
struct Image {
    int width, height;
    std::vector<std::uint8_t> rgba;
    Image(int w, int h) : width(w), height(h), rgba(w * h * 4) {}
    std::uint8_t* pixel(int x, int y) { return rgba.data() + 4 * (y * width + x); }
};
}

#include <openvr.h>
#include <array>
#include <chrono>
#include <filesystem>
#include <string_view>

namespace rec {
// OpenVR borrows Vulkan resources. The owner must outlive VR_Shutdown.
class DashboardTexture {
    struct Gpu;
    std::unique_ptr<Gpu> gpu;
    std::string appName;
    bool compatibility=false;
    std::vector<std::uint8_t> previous;
public:
    explicit DashboardTexture(const char* name);
    ~DashboardTexture();
    bool usesVulkan() const { return gpu && !compatibility; }
    void reopen(vr::IVROverlay& api,vr::VROverlayHandle_t tab);
    vr::EVROverlayError submit(vr::IVROverlay& api,vr::VROverlayHandle_t tab,const foc::Image& image);
};
}
