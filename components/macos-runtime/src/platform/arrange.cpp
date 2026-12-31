#include "arrange.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace runtime {
    namespace {
        constexpr int    Cell     = 10;  // 屏幕分成这么大的格子来数
        constexpr int    Step     = 40;  // 每隔这么远试一个位置
        constexpr double OffEdge  = 0.2; // 不靠着屏幕边的，要多露出这么多才值得
        constexpr int    NoWindow = -1;

        // 从 0 到 most，两头都有。
        std::vector<int> positions(int most) {
            std::vector<int> result;
            for (int position = 0; position < most; position += Step) result.push_back(position);
            result.push_back(std::max(most, 0));
            return result;
        }

        // 原来露出 before 格，现在剩 after 格。剩得越少，再少一点就越要紧。
        double loss(int before, int after) { return std::log((before + 1.0) / (after + 1.0)); }
    } // namespace

    Placement::Area
    arrange(Placement::Area screen, int width, int height, std::span<const Placement::Area> others, std::size_t front) {
        const int        columns = screen.width / Cell;
        const int        rows    = screen.height / Cell;
        std::vector<int> cells(static_cast<std::size_t>(columns * rows), NoWindow); // 每一格最前面的是哪个窗口
        const auto       visit = [&](int left, int top, int w, int h, const auto& use) {
            for (int row = std::max(top, 0) / Cell; row < std::min((top + h) / Cell, rows); ++row) {
                for (int column = std::max(left, 0) / Cell; column < std::min((left + w) / Cell, columns); ++column) {
                    use(cells[static_cast<std::size_t>(row * columns + column)]);
                }
            }
        };
        for (auto index = static_cast<int>(others.size()) - 1; index >= 0; --index) {
            const auto& [x, y, w, h] = others[static_cast<std::size_t>(index)];
            visit(x - screen.x, y - screen.y, w, h, [index](int& cell) { cell = index; });
        }
        std::vector<int> visible(others.size()); // 每个窗口露出多少格
        for (const int cell : cells) {
            if (cell != NoWindow) ++visible[static_cast<std::size_t>(cell)];
        }

        Placement::Area best{screen.x, screen.y, width, height};
        double          least = std::numeric_limits<double>::max();
        const int       right = screen.width - width, bottom = screen.height - height;
        for (const int y : positions(bottom)) {
            for (const int x : positions(right)) {
                auto remaining = visible;
                int  own = 0, covered = 0;
                visit(x, y, width, height, [&](int cell) {
                    ++own;
                    if (cell == NoWindow) return;
                    if (const auto window = static_cast<std::size_t>(cell); window < front) {
                        ++covered;
                    } else {
                        --remaining[window];
                    }
                });
                double cost = loss(own, own - covered);
                for (std::size_t index = 0; index < visible.size(); ++index) {
                    cost += loss(visible[index], remaining[index]);
                }
                cost += OffEdge * ((x > 0 && x < right) + (y > 0 && y < bottom));
                if (cost < least) {
                    least  = cost;
                    best.x = screen.x + x;
                    best.y = screen.y + y;
                }
            }
        }
        return best;
    }
} // namespace runtime
