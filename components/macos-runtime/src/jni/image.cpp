#include "image.hpp"

#include <cstddef>
#include <fstream>
#include <iterator>
#include <string>

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include "owned.hpp"

namespace runtime {
    std::vector<std::int32_t> loadImage(const std::filesystem::path& file) {
        std::ifstream          input(file, std::ios::binary);
        const std::string      bytes(std::istreambuf_iterator<char>(input), {});
        const Owned<CFDataRef> data{
            CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(bytes.data()), static_cast<CFIndex>(bytes.size()))
        };
        const Owned<CGImageSourceRef> source{CGImageSourceCreateWithData(data.get(), nullptr)};
        const Owned<CGImageRef> image{source ? CGImageSourceCreateImageAtIndex(source.get(), 0, nullptr) : nullptr};
        if (!image) {
            return {};
        }

        const auto                   width  = CGImageGetWidth(image.get());
        const auto                   height = CGImageGetHeight(image.get());
        std::vector<std::uint8_t>    canvas(width * height * 4);
        const Owned<CGColorSpaceRef> colors{CGColorSpaceCreateWithName(kCGColorSpaceSRGB)};
        const Owned<CGContextRef>    context{CGBitmapContextCreate(
            canvas.data(),
            width,
            height,
            8,
            width * 4,
            colors.get(),
            static_cast<std::uint32_t>(kCGImageAlphaPremultipliedLast)
        )};
        if (!context) {
            return {};
        }
        CGContextDrawImage(
            context.get(),
            CGRectMake(0, 0, static_cast<CGFloat>(width), static_cast<CGFloat>(height)),
            image.get()
        );

        std::vector<std::int32_t> pixels{static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
        pixels.reserve(width * height + 2);
        for (std::size_t at = 0; at < canvas.size(); at += 4) {
            const std::uint32_t alpha = canvas[at + 3];
            std::uint32_t       pixel = alpha;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                // 画布里的颜色乘过透明度，安卓给出的是没有乘过的。
                const std::uint32_t color = canvas[at + channel];
                pixel                     = (pixel << 8) | (alpha == 0 ? 0 : (color * 255 + alpha / 2) / alpha);
            }
            pixels.push_back(static_cast<std::int32_t>(pixel));
        }
        return pixels;
    }
} // namespace runtime
