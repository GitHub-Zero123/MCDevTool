#pragma once

#ifdef _WIN32
#include <windows.h>
#include <cstdint>
#include <expected>
#include <vector>

#include <mcdevtool/style.h>

namespace MCDevTool::Style::Detail {
    std::expected<std::vector<uint8_t>, CaptureError> captureWindowJpeg(HWND hwnd, CaptureOptions options = {});
    std::expected<std::vector<uint8_t>, CaptureError>
    captureWindowJpegFallback(HWND hwnd, CaptureOptions options = {});
}
#elif defined(__APPLE__)
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

#include <mcdevtool/style.h>

namespace MCDevTool::Style::Detail {
    // 向启动器要一帧游戏画面。窗口被挡住也能截，不需要屏幕录制授权。
    std::expected<std::vector<uint8_t>, CaptureError> captureGameJpeg(int pid, CaptureOptions options = {});

    // 游戏里的指针，画面像素坐标。它不在启动器给的画面里，要另外画上去，截图才看得出点在哪。
    struct FramePointer {
        double x     = 0.0;
        double y     = 0.0;
        double scale = 1.0; // 每点多少像素，决定箭头大小
    };

    // 裁剪、缩小并编码一帧。rgba 每行 width * 4 字节，最下面一行在前（glReadPixels 的顺序）。
    std::expected<std::vector<uint8_t>, CaptureError> encodeFrameJpeg(
        std::span<const uint8_t>    rgba,
        std::size_t                 width,
        std::size_t                 height,
        CaptureOptions              options,
        std::optional<FramePointer> pointer = {}
    );
} // namespace MCDevTool::Style::Detail
#endif
