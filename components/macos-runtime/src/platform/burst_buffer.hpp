#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <span>
#include <utility>
#include <vector>

namespace runtime {
    // 声音的来源每次只给固定长的一段，系统每次要的长短却会变：把多出来的留到下一次。
    class BurstBuffer {
    public:
        // fill 填满一段，每段 samples 个数。
        BurstBuffer(std::size_t samples, std::function<void(std::span<float>)> fill)
        : mBurst(samples),
          mUsed(samples),
          mFill(std::move(fill)) {}

        void read(std::span<float> output) {
            while (!output.empty()) {
                if (mUsed == mBurst.size()) {
                    mFill(mBurst);
                    mUsed = 0;
                }
                const auto count = std::min(output.size(), mBurst.size() - mUsed);
                std::ranges::copy_n(
                    mBurst.begin() + static_cast<std::ptrdiff_t>(mUsed),
                    std::ssize(output.first(count)),
                    output.begin()
                );
                mUsed  += count;
                output  = output.subspan(count);
            }
        }

    private:
        std::vector<float>                    mBurst;
        std::size_t                           mUsed; // mBurst 里已经交出去的
        std::function<void(std::span<float>)> mFill;
    };
} // namespace runtime
