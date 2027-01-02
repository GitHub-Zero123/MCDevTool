// native_capture_test 的被测进程。和游戏一样内置按需连接的 Tracy，不停产生次数和耗时已知的区段。
// 用法：traced_process <名字>。父进程退出后自己结束。
#include <chrono>
#include <csignal>
#include <string>
#include <thread>

#include <unistd.h>

#include <tracy/Tracy.hpp>
#include <tracy/TracyC.h>

namespace {
    void spin(std::chrono::microseconds duration) {
        const auto end = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < end) {}
    }

    // 名字在运行时才知道的区段，引擎里的 Python 函数也是这样记录的。
    class NamedZone {
    public:
        NamedZone(std::uint32_t line, const std::string& file, const std::string& function, const std::string& name)
        : mZone(___tracy_emit_zone_begin_alloc(
              ___tracy_alloc_srcloc_name(
                  line,
                  file.data(),
                  file.size(),
                  function.data(),
                  function.size(),
                  name.data(),
                  name.size(),
                  0
              ),
              1
          )) {}
        ~NamedZone() { ___tracy_emit_zone_end(mZone); }
        NamedZone(const NamedZone&)            = delete;
        NamedZone& operator=(const NamedZone&) = delete;

    private:
        TracyCZoneCtx mZone;
    };

    // 收到 SIGUSR1 时开始、SIGUSR2 时结束的区段，可以从一次采集开到下一次。游戏里一直运行的 Python 线程就是这样。
    volatile std::sig_atomic_t gHolding = 0;

    void holdZones() {
        const auto waitUntil = [](bool holding) {
            while ((gHolding != 0) != holding) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        while (true) {
            waitUntil(true);
            {
                const NamedZone zone(40, "/工程/thread.py", "run", "held");
                waitUntil(false);
            }
            ZoneScopedN("after"); // 引擎里 C++ 的区段，不带编号
            spin(std::chrono::microseconds(100));
        }
    }

    void leaf(const std::string& tag) {
        const NamedZone zone(20, "/工程/" + tag + ".py", "leaf", tag + ".leaf");
        spin(std::chrono::microseconds(500));
    }

    void branch(const std::string& tag) {
        const NamedZone zone(10, "/工程/" + tag + ".py", "branch", tag + ".branch");
        spin(std::chrono::microseconds(300));
        leaf(tag);
        leaf(tag);
    }
} // namespace

int main(int count, char** arguments) {
    if (count != 2) return 2;
    const std::string tag    = arguments[1];
    const auto        parent = ::getppid();
    std::signal(SIGUSR1, [](int) { gHolding = 1; });
    std::signal(SIGUSR2, [](int) { gHolding = 0; });
    std::thread(holdZones).detach();
    while (::getppid() == parent) {
        branch(tag);
        // 引擎有几个区段的名字是坏字节，函数名完好。
        {
            const NamedZone zone(30, "Engine", "damagedName", "\xfe\xceo\x01");
            spin(std::chrono::microseconds(50));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return 0;
}
