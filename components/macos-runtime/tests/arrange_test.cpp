// 新的游戏窗口摆在哪里：不出屏幕、有空地时不重叠、挤的时候每个都还看得到。
#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

#include "../src/platform/arrange.hpp"

using runtime::arrange;
using Area = runtime::Placement::Area;

namespace {
    int failures = 0;

    void check(bool condition, const std::string& what) {
        std::cout << (condition ? "ok      " : "FAILED: ") << what << '\n';
        if (!condition) ++failures;
    }

    bool inside(const Area& window, const Area& screen) {
        return window.x >= screen.x && window.y >= screen.y && window.x + window.width <= screen.x + screen.width
            && window.y + window.height <= screen.y + screen.height;
    }

    bool overlap(const Area& one, const Area& other) {
        return one.x < other.x + other.width && other.x < one.x + one.width && one.y < other.y + other.height
            && other.y < one.y + one.height;
    }

    // 最不容易看到的那个窗口还露出百分之几。windows 由前到后。
    int leastVisible(const std::vector<Area>& windows, const Area& screen) {
        std::vector<int> count(windows.size());
        for (int y = screen.y; y < screen.y + screen.height; y += 5) {
            for (int x = screen.x; x < screen.x + screen.width; x += 5) {
                const auto top =
                    std::ranges::find_if(windows, [&](const Area& window) { return overlap(window, {x, y, 1, 1}); });
                if (top != windows.end()) ++count[static_cast<std::size_t>(top - windows.begin())];
            }
        }
        int least = 100;
        for (std::size_t index = 0; index < windows.size(); ++index) {
            least = std::min(least, count[index] * 2500 / (windows[index].width * windows[index].height));
        }
        return least;
    }

    // 一个接一个地开，后开的在前面。
    std::vector<Area> open(int number, const Area& screen, int width, int height) {
        std::vector<Area> windows;
        while (number-- > 0) windows.insert(windows.begin(), arrange(screen, width, height, windows, 0));
        return windows;
    }
} // namespace

int main() {
    const Area screen{0, 33, 1470, 849}; // MacBook Air，上面是菜单栏
    const auto four = open(4, screen, 720, 512);
    check(four[3].x == 0 && four[3].y == 33, "第一个在左上角");
    check(!overlap(four[2], four[3]), "放得下时不重叠");
    check(leastVisible(four, screen) >= 60, "四个各占一角");
    const auto eight = open(8, screen, 720, 512);
    check(leastVisible(eight, screen) >= 20, "八个窗口每个都看得到");
    check(std::ranges::all_of(eight, [&](const Area& window) { return inside(window, screen); }), "都在屏幕里");

    const Area large{-2560, 0, 2560, 1415}; // 主显示器左边的一块
    const auto six = open(6, large, 720, 512);
    check(leastVisible(six, large) >= 99, "屏幕大时六个互不重叠");
    check(std::ranges::all_of(six, [&](const Area& window) { return inside(window, large); }), "都在那块屏幕上");

    // 用户自己的游戏在前面，盖着左半边。
    const std::vector<Area> own{{0, 33, 900, 849}};
    check(arrange(screen, 720, 512, own, 1).x == 750, "不躲到挡在前面的窗口后面去");
    const auto same = arrange(screen, 1470, 849, four, 0);
    check(same.x == 0 && same.y == 33, "和屏幕一样大的窗口");
    const auto larger = arrange(screen, 2000, 1200, four, 0);
    check(larger.x == 0 && larger.y == 33, "比屏幕还大时露出左上角");
    return failures == 0 ? 0 : 1;
}
