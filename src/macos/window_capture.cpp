#include "../window_capture.h"

#include "mcdevtool/launcher_control.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>
#include <type_traits>

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

namespace MCDevTool::Style::Detail {
    namespace {
        using Clock = std::chrono::steady_clock;
        using MacOS::ControlError;
        using MacOS::LauncherControl;

        // 启动器自己给一次截图 5 秒，这里多留一点，好拿到它的结论而不是我们的超时。
        constexpr auto CaptureTimeout = std::chrono::seconds(6);
        constexpr auto AnswerTimeout  = std::chrono::seconds(3);
        constexpr auto PollInterval   = std::chrono::milliseconds(8);
        constexpr auto JpegQuality    = 0.75; // 与 Windows 版相同

        struct Release {
            void operator()(CFTypeRef object) const noexcept { CFRelease(object); }
        };
        template <class Ref>
        using Owned = std::unique_ptr<std::remove_pointer_t<Ref>, Release>;

        bool validRegion(const CaptureRegion& region) {
            return region.left >= 0.0 && region.top >= 0.0 && region.right <= 1.0 && region.bottom <= 1.0
                && region.left < region.right && region.top < region.bottom;
        }

        CaptureError toCaptureError(const ControlError& error) {
            switch (error.kind) {
            case ControlError::Kind::NotConnected:
                return CaptureError::WindowNotFound;
            case ControlError::Kind::Timeout:
                return CaptureError::Timeout;
            case ControlError::Kind::Rejected:
                break;
            }
            if (error.code == "capture_timeout") return CaptureError::Timeout;
            if (error.code == "session_stopping") return CaptureError::WindowNotFound;
            return CaptureError::Failed;
        }

        nlohmann::json windowState(LauncherControl& control) {
            return control.call("input", {{"op", "state"}}, AnswerTimeout).value_or(nlohmann::json::object());
        }

        // 界面打开、用鼠标操作时才有指针；视角锁定和触屏模式下没有。
        std::optional<FramePointer> visiblePointer(const nlohmann::json& state) {
            const auto pointer = state.find("pointer");
            if (pointer == state.end() || state.value("mode", "") != "mouse" || state.value("pointer_locked", true)) {
                return std::nullopt;
            }
            return FramePointer{pointer->value("x", 0.0), pointer->value("y", 0.0), state.value("scale", 1.0)};
        }

        // 白底黑边的箭头，尖端在 tip（左上角为原点）。
        void drawPointer(CGContextRef canvas, CGPoint tip, double unit) {
            constexpr CGPoint
                outline[]{{0, 0}, {0, 16}, {3.7, 12.6}, {6.2, 18.4}, {8.6, 17.3}, {6.1, 11.6}, {11.2, 11.6}};
            CGContextBeginPath(canvas);
            for (std::size_t index = 0; index < std::size(outline); ++index) {
                const double x = tip.x + outline[index].x * unit;
                const double y = tip.y + outline[index].y * unit;
                index == 0 ? CGContextMoveToPoint(canvas, x, y) : CGContextAddLineToPoint(canvas, x, y);
            }
            CGContextClosePath(canvas);
            CGContextSetRGBFillColor(canvas, 1, 1, 1, 1);
            CGContextSetRGBStrokeColor(canvas, 0, 0, 0, 1);
            CGContextSetLineWidth(canvas, 1.2 * unit);
            CGContextDrawPath(canvas, kCGPathFillStroke);
        }

        // 用完就让启动器删掉画面文件，出错返回时也一样。
        struct Capture {
            LauncherControl& control;
            std::string      id = MacOS::randomRequestId();

            ~Capture() { (void)request("release"); }

            LauncherControl::Result request(const char* operation) {
                return control.call("screenshot", {{"op", operation}, {"request_id", id}}, AnswerTimeout);
            }
        };
    } // namespace

    std::expected<std::vector<uint8_t>, CaptureError> encodeFrameJpeg(
        std::span<const uint8_t>    rgba,
        std::size_t                 width,
        std::size_t                 height,
        CaptureOptions              options,
        std::optional<FramePointer> pointer
    ) {
        if (!validRegion(options.region)) {
            return std::unexpected{CaptureError::InvalidRegion};
        }
        if (width == 0 || height == 0 || rgba.size() != width * height * 4) {
            return std::unexpected{CaptureError::Failed};
        }
        const auto pixel = [](double position, std::size_t size) {
            return static_cast<std::size_t>(std::llround(position * static_cast<double>(size)));
        };
        // 区域很小时换算后可能塌成零像素，至少保留一个像素。
        const auto left         = std::min(pixel(options.region.left, width), width - 1);
        const auto top          = std::min(pixel(options.region.top, height), height - 1);
        const auto cropWidth    = std::max(pixel(options.region.right, width), left + 1) - left;
        const auto cropHeight   = std::max(pixel(options.region.bottom, height), top + 1) - top;
        const auto targetHeight = std::min<std::size_t>(cropHeight, std::max(1u, options.maxHeight));
        const auto targetWidth  = std::max<std::size_t>(1, (cropWidth * targetHeight + cropHeight / 2) / cropHeight);

        // 画面最下面一行在前，所以裁剪框从下往上数。
        const auto* first = rgba.data() + ((height - top - cropHeight) * width + left) * 4;
        const auto  bytes = ((cropHeight - 1) * width + cropWidth) * 4;

        const Owned<CGColorSpaceRef>   colors{CGColorSpaceCreateWithName(kCGColorSpaceSRGB)};
        const Owned<CGDataProviderRef> pixels{CGDataProviderCreateWithData(nullptr, first, bytes, nullptr)};
        // 游戏画面的透明度没有意义，忽略。
        constexpr auto          format = static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big;
        const Owned<CGImageRef> frame{CGImageCreate(
            cropWidth,
            cropHeight,
            8,
            32,
            width * 4,
            colors.get(),
            format,
            pixels.get(),
            nullptr,
            false,
            kCGRenderingIntentDefault
        )};
        const Owned<CGContextRef> canvas{
            CGBitmapContextCreate(nullptr, targetWidth, targetHeight, 8, 0, colors.get(), format)
        };
        if (!frame || !canvas) {
            return std::unexpected{CaptureError::Failed};
        }
        CGContextSetInterpolationQuality(canvas.get(), kCGInterpolationHigh);
        CGContextSetBlendMode(canvas.get(), kCGBlendModeCopy);
        // 翻转之后左上角是原点，倒着存放的画面也正过来了。
        CGContextTranslateCTM(canvas.get(), 0, static_cast<CGFloat>(targetHeight));
        CGContextScaleCTM(canvas.get(), 1, -1);
        CGContextDrawImage(
            canvas.get(),
            CGRectMake(0, 0, static_cast<CGFloat>(targetWidth), static_cast<CGFloat>(targetHeight)),
            frame.get()
        );
        if (pointer) {
            CGContextSetBlendMode(canvas.get(), kCGBlendModeNormal);
            const double ratio = static_cast<double>(targetHeight) / static_cast<double>(cropHeight);
            drawPointer(
                canvas.get(),
                CGPointMake(
                    (pointer->x - static_cast<double>(left)) * ratio,
                    (pointer->y - static_cast<double>(top)) * ratio
                ),
                std::max(pointer->scale * ratio, 0.8) // 缩小之后仍要看得见
            );
        }

        const Owned<CGImageRef>            picture{CGBitmapContextCreateImage(canvas.get())};
        const Owned<CFMutableDataRef>      data{CFDataCreateMutable(nullptr, 0)};
        const Owned<CGImageDestinationRef> jpeg{
            CGImageDestinationCreateWithData(data.get(), CFSTR("public.jpeg"), 1, nullptr)
        };
        if (!picture || !jpeg) {
            return std::unexpected{CaptureError::Failed};
        }
        const double                 value = JpegQuality;
        const Owned<CFNumberRef>     quality{CFNumberCreate(nullptr, kCFNumberDoubleType, &value)};
        const void*                  keys[]{kCGImageDestinationLossyCompressionQuality};
        const void*                  values[]{quality.get()};
        const Owned<CFDictionaryRef> settings{CFDictionaryCreate(
            nullptr,
            keys,
            values,
            1,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks
        )};
        CGImageDestinationAddImage(jpeg.get(), picture.get(), settings.get());
        if (!CGImageDestinationFinalize(jpeg.get())) {
            return std::unexpected{CaptureError::Failed};
        }
        const auto* encoded = CFDataGetBytePtr(data.get());
        return std::vector<uint8_t>(encoded, encoded + CFDataGetLength(data.get()));
    }

    std::expected<std::vector<uint8_t>, CaptureError> captureGameJpeg(int pid, CaptureOptions options) {
        if (!validRegion(options.region)) {
            return std::unexpected{CaptureError::InvalidRegion}; // 不必为一个坏参数截一次图
        }
        auto control = LauncherControl::connect(pid);
        if (!control) {
            return std::unexpected{toCaptureError(control.error())};
        }

        const auto deadline = Clock::now() + CaptureTimeout;
        Capture    capture{*control};
        auto       answer = capture.request("capture");
        while (true) {
            // 启动器一次只截一张；别人的那张通常几十毫秒就完。
            const bool busy    = !answer && answer.error().code == "busy";
            const bool pending = answer && ((*answer)["state"] == "queued" || (*answer)["state"] == "capturing");
            if (!busy && !pending) {
                break;
            }
            if (Clock::now() >= deadline) {
                return std::unexpected{CaptureError::Timeout};
            }
            std::this_thread::sleep_for(PollInterval);
            answer = capture.request(busy ? "capture" : "poll");
        }
        if (!answer) {
            const auto error = toCaptureError(answer.error());
            // 最小化的窗口不再出新画面，等到超时才知道。
            return std::unexpected{
                error == CaptureError::Timeout && windowState(*control).value("minimized", false)
                    ? CaptureError::WindowMinimized
                    : error
            };
        }

        const auto           width  = answer->value("width", std::size_t{0});
        const auto           height = answer->value("height", std::size_t{0});
        std::vector<uint8_t> rgba(width * height * 4);
        std::ifstream        file(control->directory() / ("screenshot-" + capture.id + ".rgba"), std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(rgba.data()), static_cast<std::streamsize>(rgba.size()))) {
            return std::unexpected{CaptureError::Failed};
        }
        return encodeFrameJpeg(rgba, width, height, options, visiblePointer(windowState(*control)));
    }
} // namespace MCDevTool::Style::Detail
