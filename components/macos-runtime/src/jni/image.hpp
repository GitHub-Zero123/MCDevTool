#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace runtime {
    // 读一张图片：宽、高，然后从上到下每个像素一个 ARGB。读不了时为空。
    std::vector<std::int32_t> loadImage(const std::filesystem::path& file);
} // namespace runtime
