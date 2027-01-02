#include "mcdevtool/reload.h"

#include "mcdevtool/macos.h"

#include <chrono>
#include <iostream>
#include <string>
#include <unordered_map>

#include <CoreServices/CoreServices.h>

namespace MCDevTool::HotReload {
    namespace fs = std::filesystem;

    namespace {
        // 编辑器一次保存会触发多条通知，同一文件在这段时间内只处理一次。
        constexpr auto Debounce = std::chrono::milliseconds(100);

        struct Watch {
            std::function<void(const fs::path&)>         onChanged;
            FileWatchPredicate                           shouldWatch;
            std::unordered_map<std::string, std::string> roots; // 解析过链接的目录 → 调用方给的写法
            std::unordered_map<std::string, std::chrono::steady_clock::time_point> handled;

            // 通知里的路径是解析过链接的，换回调用方的写法，它要拿去和自己的目录比对。
            fs::path asGiven(const std::string& path) const {
                for (auto end = path.rfind('/'); end != std::string::npos && end > 0; end = path.rfind('/', end - 1)) {
                    if (const auto root = roots.find(path.substr(0, end)); root != roots.end()) {
                        return fs::path(root->second) / path.substr(end + 1);
                    }
                }
                return path;
            }
        };

        void onEvents(
            ConstFSEventStreamRef,
            void*                          context,
            size_t                         count,
            void*                          paths,
            const FSEventStreamEventFlags* flags,
            const FSEventStreamEventId*
        ) {
            auto&      watch = *static_cast<Watch*>(context);
            const auto now   = std::chrono::steady_clock::now();
            for (size_t index = 0; index < count; ++index) {
                // 很多编辑器先写临时文件再改名，所以新建和改名也算修改；删除的文件在下面被滤掉。
                constexpr FSEventStreamEventFlags changes = kFSEventStreamEventFlagItemModified
                                                          | kFSEventStreamEventFlagItemCreated
                                                          | kFSEventStreamEventFlagItemRenamed;
                if ((flags[index] & kFSEventStreamEventFlagItemIsFile) == 0 || (flags[index] & changes) == 0) {
                    continue;
                }
                const auto      path = watch.asGiven(static_cast<char**>(paths)[index]);
                std::error_code error;
                if (!watch.shouldWatch(path) || !fs::is_regular_file(path, error)) {
                    continue;
                }
                auto& last = watch.handled[path.native()];
                if (last.time_since_epoch().count() != 0 && now - last < Debounce) {
                    continue;
                }
                last = now;
                try {
                    watch.onChanged(path);
                } catch (const std::exception& exception) {
                    std::cerr << "Error in onFileChanged callback: " << exception.what() << std::endl;
                }
            }
        }

        template <class Path>
        std::optional<std::thread> startWatch(
            const std::vector<Path>&             directories,
            std::function<void(const fs::path&)> onChanged,
            FileWatchPredicate                   shouldWatch,
            std::atomic<bool>*                   stopFlag
        ) {
            const auto roots = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
            auto       watch = std::make_unique<Watch>(Watch{std::move(onChanged), std::move(shouldWatch), {}, {}});
            std::error_code error;
            for (const auto& directory : directories) {
                const auto real = fs::canonical(fs::path(directory), error);
                if (error || !fs::is_directory(real, error)) {
                    continue;
                }
                watch->roots.emplace(real.native(), fs::path(directory).native());
                const auto text = CFStringCreateWithFileSystemRepresentation(nullptr, real.c_str());
                CFArrayAppendValue(roots, text);
                CFRelease(text);
            }
            if (CFArrayGetCount(roots) == 0) {
                CFRelease(roots);
                return std::nullopt;
            }
            return std::thread([roots, stopFlag, watch = std::move(watch)] {
                FSEventStreamContext context{0, watch.get(), nullptr, nullptr, nullptr};
                const auto           stream = FSEventStreamCreate(
                    nullptr,
                    &onEvents,
                    &context,
                    roots,
                    kFSEventStreamEventIdSinceNow,
                    0.05,
                    kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer
                );
                CFRelease(roots);
                if (stream == nullptr) {
                    std::cerr << "[HotReload] 无法监视文件变化\n";
                    return;
                }
                const auto queue = dispatch_queue_create("mcdk.hot-reload", DISPATCH_QUEUE_SERIAL);
                FSEventStreamSetDispatchQueue(stream, queue);
                FSEventStreamStart(stream);
                static std::atomic<bool> never = false;
                (stopFlag != nullptr ? stopFlag : &never)->wait(false);
                FSEventStreamStop(stream);
                FSEventStreamInvalidate(stream);
                FSEventStreamRelease(stream);
                // 等已经排队的回调跑完，watch 才能销毁。
                dispatch_sync_f(queue, nullptr, [](void*) {});
                dispatch_release(queue);
            });
        }

        bool isPython(const fs::path& path) { return path.extension() == ".py"; }
    } // namespace

    std::optional<std::thread> watchAndReloadFiles(
        const std::vector<fs::path>&                modDirs,
        const std::function<void(const fs::path&)>& onFileChanged,
        FileWatchPredicate                          shouldWatchFile,
        std::atomic<bool>*                          stopFlag
    ) {
        return startWatch(modDirs, onFileChanged, std::move(shouldWatchFile), stopFlag);
    }

    std::optional<std::thread> watchAndReloadFiles(
        const std::vector<std::string_view>&        modDirs,
        const std::function<void(const fs::path&)>& onFileChanged,
        FileWatchPredicate                          shouldWatchFile,
        std::atomic<bool>*                          stopFlag
    ) {
        return startWatch(modDirs, onFileChanged, std::move(shouldWatchFile), stopFlag);
    }

    std::optional<std::thread> watchAndReloadPyFiles(
        const std::vector<fs::path>&                modDirs,
        const std::function<void(const fs::path&)>& onFileChanged,
        std::atomic<bool>*                          stopFlag
    ) {
        return startWatch(modDirs, onFileChanged, &isPython, stopFlag);
    }

    std::optional<std::thread> watchAndReloadPyFiles(
        const std::vector<std::string_view>&        modDirs,
        const std::function<void(const fs::path&)>& onFileChanged,
        std::atomic<bool>*                          stopFlag
    ) {
        return startWatch(modDirs, onFileChanged, &isPython, stopFlag);
    }

    std::optional<std::thread> watchProcessForegroundWindow(
        uint32_t                                      pid,
        const std::function<void(bool isForeground)>& onFocusChanged,
        std::atomic<bool>*                            stopFlag
    ) {
        return std::thread([pid, onFocusChanged, stopFlag] {
            bool last = false;
            while (stopFlag == nullptr || !stopFlag->load()) {
                const bool current = MacOS::foregroundProcess() == static_cast<std::int32_t>(pid);
                if (current != last) {
                    last = current;
                    try {
                        onFocusChanged(current);
                    } catch (const std::exception& exception) {
                        std::cerr << "Error in onFocusChanged callback: " << exception.what() << std::endl;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        });
    }
} // namespace MCDevTool::HotReload
