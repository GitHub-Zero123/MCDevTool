#include "android.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <android/asset_manager.h>
#include <android/looper.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../options.hpp"
#include "../platform/native_window.hpp"

namespace fs = std::filesystem;

struct AAsset {
    std::string path;
    int         descriptor = -1;
};

struct AAssetDir {
    std::vector<std::string> names; // 只有文件，没有子文件夹
    std::size_t              next = 0;
};

namespace runtime {
    namespace {
        // 引擎只把这些指针传来传去，内容我们不需要。
        char gAssets;
        char gConfiguration;
        char gSensors;

        // 资源就是导入时解开的 assets 文件夹。
        std::string assetPath(const char* name) {
            return (options().gameDirectory / "assets").string() + "/" + name; // 用字符串拼，“/x” 不会变成绝对路径
        }

        void* assetManager(JNIEnv*, jobject) { return &gAssets; }

        AAsset* openAsset(void*, const char* name, int) {
            AAsset      asset{assetPath(name), -1};
            struct stat info{};
            asset.descriptor = ::open(asset.path.c_str(), O_RDONLY | O_CLOEXEC);
            if (asset.descriptor < 0) {
                return nullptr;
            }
            if (::fstat(asset.descriptor, &info) != 0 || !S_ISREG(info.st_mode)) {
                ::close(asset.descriptor);
                return nullptr;
            }
            return new AAsset(std::move(asset));
        }

        void closeAsset(AAsset* asset) {
            ::close(asset->descriptor);
            delete asset;
        }

        int readAsset(AAsset* asset, void* target, std::size_t size) {
            return static_cast<int>(::read(asset->descriptor, target, size));
        }

        off_t seekAsset(AAsset* asset, off_t offset, int origin) { return ::lseek(asset->descriptor, offset, origin); }

        off_t assetLength(AAsset* asset) {
            struct stat info{};
            return ::fstat(asset->descriptor, &info) == 0 ? info.st_size : 0;
        }

        // 引擎自己关闭得到的描述符。重新打开一次，读写位置和 asset 的互不影响。
        int assetDescriptor(AAsset* asset, off_t* start, off_t* length) {
            *start  = 0;
            *length = assetLength(asset);
            return ::open(asset->path.c_str(), O_RDONLY | O_CLOEXEC);
        }

        AAssetDir* openAssetFolder(void*, const char* name) {
            auto*           folder = new AAssetDir;
            std::error_code error; // 文件夹不存在时列出来是空的
            for (const auto& entry : fs::directory_iterator(assetPath(name), error)) {
                if (entry.is_regular_file(error)) folder->names.push_back(entry.path().filename().string());
            }
            std::ranges::sort(folder->names);
            return folder;
        }

        const char* nextAsset(AAssetDir* folder) {
            return folder->next < folder->names.size() ? folder->names[folder->next++].c_str() : nullptr;
        }

        void closeAssetFolder(AAssetDir* folder) { delete folder; }

        // 引擎从包里认出系统的语言。
        void language(void*, char* code) { std::copy_n("zh", 2, code); }
        void country(void*, char* code) { std::copy_n("CN", 2, code); }

        // 窗口归 platform/window 所有，不计数。大小跟着窗口走，引擎想改时不理会。
        ANativeWindow* windowFromSurface(JNIEnv*, jobject) { return nullptr; }
        void           keepWindow(ANativeWindow*) {}
        std::int32_t   windowWidth(ANativeWindow* window) { return window->width; }
        std::int32_t   windowHeight(ANativeWindow* window) { return window->height; }
        std::int32_t   setGeometry(ANativeWindow*, std::int32_t, std::int32_t, std::int32_t) { return 0; }

        // 没有任何传感器。
        void* sensorManager() { return &gSensors; }
        void* sensorQueue(void*, ALooper*, int, ALooper_callbackFunc, void*) { return &gSensors; }
        void* sensor(void*, int) { return nullptr; }
        int   sensorResult() { return 0; }

        void* configuration() { return &gConfiguration; }
        void  nothing() {}
    } // namespace

    Symbols looperSymbols();

    Symbols androidSymbols() {
        auto symbols = looperSymbols();
        symbols.insert({
            {"AAssetManager_fromJava", address(assetManager)},
            {"AAssetManager_open", address(openAsset)},
            {"AAssetManager_openDir", address(openAssetFolder)},
            {"AAsset_close", address(closeAsset)},
            {"AAsset_read", address(readAsset)},
            {"AAsset_seek", address(seekAsset)},
            {"AAsset_seek64", address(seekAsset)},
            {"AAsset_getLength", address(assetLength)},
            {"AAsset_getLength64", address(assetLength)},
            {"AAsset_openFileDescriptor", address(assetDescriptor)},
            {"AAssetDir_getNextFileName", address(nextAsset)},
            {"AAssetDir_close", address(closeAssetFolder)},
            {"AConfiguration_new", address(configuration)},
            {"AConfiguration_delete", address(nothing)},
            {"AConfiguration_fromAssetManager", address(nothing)},
            {"AConfiguration_getLanguage", address(language)},
            {"AConfiguration_getCountry", address(country)},
            {"ANativeWindow_fromSurface", address(windowFromSurface)},
            {"ANativeWindow_acquire", address(keepWindow)},
            {"ANativeWindow_release", address(keepWindow)},
            {"ANativeWindow_getWidth", address(windowWidth)},
            {"ANativeWindow_getHeight", address(windowHeight)},
            {"ANativeWindow_setBuffersGeometry", address(setGeometry)},
            {"ASensorManager_getInstance", address(sensorManager)},
            {"ASensorManager_getDefaultSensor", address(sensor)},
            {"ASensorManager_createEventQueue", address(sensorQueue)},
            {"ASensorEventQueue_enableSensor", address(sensorResult)},
            {"ASensorEventQueue_disableSensor", address(sensorResult)},
            {"ASensorEventQueue_setEventRate", address(sensorResult)},
            {"ASensorEventQueue_getEvents", address(sensorResult)},
            {"ASensor_getMinDelay", address(sensorResult)},
        });
        return symbols;
    }

    Symbols androidInterposers() {
        // Swappy 按安卓的刷新信号安排每一帧，还要 ANGLE 没有的 eglPresentationTimeANDROID。
        // 让它启动失败，引擎就直接调用 eglSwapBuffers，节奏由窗口决定。
        constexpr auto refuse = [](JNIEnv*, jobject) { return false; };
        return {{"SwappyGL_init", address(+refuse)}};
    }
} // namespace runtime
