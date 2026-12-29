#include "runtime/ps2_screenshot.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace
{
    std::atomic<bool> g_wanted{false};
}

void ps2xRequestScreenshot() { g_wanted.store(true, std::memory_order_release); }
bool ps2xScreenshotWanted() { return g_wanted.load(std::memory_order_acquire); }

void ps2xSaveScreenshot(const uint8_t *rgba, uint32_t stride, uint32_t width, uint32_t height, double aspect)
{
    g_wanted.store(false, std::memory_order_release);
    if (!rgba || width == 0u || height == 0u)
        return;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(pixels.data() + static_cast<size_t>(y) * width * 4u, rgba + static_cast<size_t>(y) * stride * 4u, width * 4u);
    std::thread([pixels = std::move(pixels), width, height, aspect]() mutable
                {
        for (size_t i = 3; i < pixels.size(); i += 4u)
            pixels[i] = 255u;
        // Keep every line; stretch the lines to the display aspect.
        const uint32_t outWidth = std::max(1u, static_cast<uint32_t>(height * aspect + 0.5));
        std::vector<uint8_t> out(static_cast<size_t>(outWidth) * height * 4u);
        for (uint32_t x = 0; x < outWidth; ++x)
        {
            const float at = std::clamp((x + 0.5f) * width / outWidth - 0.5f, 0.0f, static_cast<float>(width - 1u));
            const uint32_t x0 = static_cast<uint32_t>(at);
            const uint32_t x1 = std::min(x0 + 1u, width - 1u);
            const float f = at - static_cast<float>(x0);
            for (uint32_t y = 0; y < height; ++y)
            {
                const uint8_t *row = pixels.data() + static_cast<size_t>(y) * width * 4u;
                uint8_t *to = out.data() + (static_cast<size_t>(y) * outWidth + x) * 4u;
                for (uint32_t c = 0; c < 4u; ++c)
                    to[c] = static_cast<uint8_t>(row[x0 * 4u + c] * (1.0f - f) + row[x1 * 4u + c] * f + 0.5f);
            }
        }
        char stamp[64];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "kri_%Y-%m-%d_%H-%M-%S", std::localtime(&now));
        std::error_code error;
        std::filesystem::create_directories("screenshots", error);
        std::string path = std::string("screenshots/") + stamp + ".png";
        for (int n = 2; std::filesystem::exists(path, error); ++n)
            path = std::string("screenshots/") + stamp + "_" + std::to_string(n) + ".png";
        Image image{};
        image.data = out.data();
        image.width = static_cast<int>(outWidth);
        image.height = static_cast<int>(height);
        image.mipmaps = 1;
        image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        const bool ok = ExportImage(image, path.c_str());
        std::fprintf(stderr, "screenshot %s: %s\n", ok ? "saved" : "failed", path.c_str()); })
        .detach();
}
