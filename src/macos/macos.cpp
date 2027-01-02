#include "mcdevtool/macos.h"

#include "mcdevtool/utils.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>

#include <ApplicationServices/ApplicationServices.h>
#include <mach-o/dyld.h>

namespace MCDevTool::MacOS {
    namespace fs = std::filesystem;

    fs::path homeDirectory() {
        if (const char* home = std::getenv("MCDK_HOME"); home != nullptr && *home != '\0') {
            return home;
        }
        const char* user = std::getenv("HOME");
        return fs::path(user != nullptr ? user : "") / "Library/Application Support/mcdk";
    }

    fs::path executablePath() {
        std::uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);
        std::string path(size, '\0');
        if (_NSGetExecutablePath(path.data(), &size) != 0) {
            throw std::runtime_error("_NSGetExecutablePath failed");
        }
        return fs::canonical(path.c_str());
    }

    fs::path runtimeApp() { return executablePath().parent_path() / "McdkRuntime.app"; }

    fs::path gamesDirectory() { return homeDirectory() / "games"; }

    fs::path gameLibrary(const fs::path& directory) { return directory / "lib/arm64-v8a/libminecraftpe.so"; }

    fs::path gameDirectory(const fs::path& library) { return library.parent_path().parent_path().parent_path(); }

    std::vector<fs::path> gameLibraries() {
        std::vector<fs::path> libraries;
        std::error_code       error;
        for (const auto& entry : fs::directory_iterator(gamesDirectory(), error)) {
            auto library = gameLibrary(entry.path());
            if (Utils::Version(entry.path().filename().string()) && fs::is_regular_file(library, error)) {
                libraries.push_back(std::move(library));
            }
        }
        std::ranges::sort(
            libraries,
            [](const auto& left, const auto& right) { return right < left; },
            [](const fs::path& library) { return Utils::Version(gameDirectory(library).filename().string()); }
        );
        return libraries;
    }

    std::int32_t foregroundProcess() {
        // 每个热更新任务都有一个线程在问，而窗口列表每次都要向系统的窗口服务取，所以 0.1 秒内共用一次的结果。
        static std::mutex                            mutex;
        static std::chrono::steady_clock::time_point asked;
        static std::int32_t                          owner = 0;
        const std::lock_guard                        lock(mutex);
        const auto                                   now = std::chrono::steady_clock::now();
        if (now - asked < std::chrono::milliseconds(100)) {
            return owner;
        }
        asked = now;
        owner = 0;

        // 窗口列表按从前到后排列，第一个层级为 0 的就是最前面的普通窗口。只读归属进程，不需要授权。
        const auto windows = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID
        );
        if (windows == nullptr) {
            return 0;
        }
        for (CFIndex index = 0; index < CFArrayGetCount(windows) && owner == 0; ++index) {
            const auto   window = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(windows, index));
            std::int32_t layer  = -1;
            std::int32_t pid    = 0;
            const auto   number = [window](CFStringRef key, std::int32_t& value) {
                const auto entry = static_cast<CFNumberRef>(CFDictionaryGetValue(window, key));
                return entry != nullptr && CFNumberGetValue(entry, kCFNumberSInt32Type, &value);
            };
            if (number(kCGWindowLayer, layer) && layer == 0 && number(kCGWindowOwnerPID, pid)) {
                owner = pid;
            }
        }
        CFRelease(windows);
        return owner;
    }
} // namespace MCDevTool::MacOS
