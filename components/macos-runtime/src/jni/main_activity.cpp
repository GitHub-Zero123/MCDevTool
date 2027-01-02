#include "classes.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <stdlib.h>
#include <sys/clonefile.h>

#include "../android/android.hpp"
#include "../game/host.hpp"
#include "../log.hpp"
#include "../options.hpp"
#include "device.hpp"
#include "image.hpp"
#include "native_call.hpp"
#include "object.hpp"

namespace runtime::java {
    namespace {
        namespace fs = std::filesystem;
        using Clock  = std::chrono::system_clock;

        constexpr std::int64_t LowMemory = 256 << 20; // 剩下的比它少时引擎当作内存不足

        // 网易的帐号 SDK 存东西的地方，以及引擎的“安全存储”。这里不登录，进程结束就没了。
        class Properties {
        public:
            void set(const std::string& key, std::string value) {
                const std::lock_guard lock(mMutex);
                mValues[key] = std::move(value);
            }
            std::string get(const std::string& key) {
                const std::lock_guard lock(mMutex);
                const auto            found = mValues.find(key);
                return found != mValues.end() ? found->second : std::string{};
            }

        private:
            std::mutex                                   mMutex;
            std::unordered_map<std::string, std::string> mValues;
        };

        std::string createUuid() {
            constexpr char               digits[] = "0123456789abcdef";
            std::array<std::uint8_t, 16> bytes{};
            ::arc4random_buf(bytes.data(), bytes.size());
            bytes[6] = (bytes[6] & 0x0F) | 0x40; // 第 4 版：随机
            bytes[8] = (bytes[8] & 0x3F) | 0x80;
            std::string uuid;
            for (const auto byte : bytes) {
                uuid += digits[byte >> 4];
                uuid += digits[byte & 15];
            }
            return uuid;
        }

        std::string timeZone() {
            std::error_code error;
            const auto      link = fs::read_symlink("/etc/localtime", error).string(); // …/zoneinfo/Asia/Shanghai
            const auto      mark = std::string_view("zoneinfo/");
            const auto      at   = link.find(mark);
            return at != std::string::npos ? link.substr(at + mark.size()) : "GMT";
        }

        std::int64_t milliseconds(Clock::duration duration) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
        }

        bool isInside(const fs::path& path, const fs::path& folder) {
            const auto relative = fs::weakly_canonical(path).lexically_relative(fs::weakly_canonical(folder));
            return !relative.empty() && *relative.begin() != "..";
        }

        // 覆盖已有的文件，保留文件夹里别的东西。
        void cloneTree(const fs::path& source, const fs::path& destination) {
            if (fs::is_directory(source)) {
                fs::create_directories(destination);
                for (const auto& entry : fs::directory_iterator(source)) {
                    cloneTree(entry.path(), destination / entry.path().filename());
                }
                return;
            }
            fs::create_directories(destination.parent_path());
            fs::remove(destination);
            // 克隆不占新的磁盘空间；跨卷时不行，才真的复制。
            if (::clonefile(source.c_str(), destination.c_str(), 0) != 0) fs::copy_file(source, destination);
        }

        bool copyAsset(const std::string& name, const std::string& target) {
            const auto     assets = options().gameDirectory / "assets";
            const fs::path destination(target);
            try {
                if (!isInside(assets / name, assets) || !isInside(destination, options().dataDirectory)) {
                    logError("Game", "拒绝复制 {} 到 {}", name, target);
                    return false;
                }
                cloneTree(assets / name, destination);
                return true;
            } catch (const fs::filesystem_error& error) {
                logError("Game", "复制 {} 失败：{}", name, error.what());
                return false;
            }
        }

        Ref imageData(const std::string& name) {
            auto pixels = loadImage(name);
            if (pixels.empty()) pixels = loadImage(options().gameDirectory / "assets" / name);
            return pixels.empty() ? nullptr : Type<std::vector<jint>>::to(std::move(pixels)).object;
        }

        std::int64_t diskSpace(const std::string& path) {
            std::error_code error;
            const auto      space = fs::space(path, error);
            return error ? 0 : static_cast<std::int64_t>(space.available);
        }

        void addScreen(Class& activity, Host& host) {
            const auto width  = [&host] { return host.metrics().width; };
            const auto height = [&host] { return host.metrics().height; };
            const auto dpi    = [&host] { return static_cast<int>(96 * host.metrics().scale); };
            activity.add("getScreenWidth", width)
                .add("getScreenHeight", height)
                .add("getDisplayWidth", width)
                .add("getDisplayHeight", height)
                .add("getPlatformDpi", dpi)
                .add("getDensityDpi", dpi)
                .add("getLogoStep", [] { return 3; }) // 开场动画已经放完
                .add("getImageData", "(Ljava/lang/String;)[I", imageData)
                .ignore(
                    {"changeOrientation(I)V",
                     "getOrientation()I",
                     "getDeviceOrientation()I",
                     "checkKeepStartSize()Z",
                     "checkFullScreen()V",
                     "hasNotchInScreen()Z",
                     "getNotchHeight()I",
                     "hideLogo(Z)V",
                     "setIsPowerVR(Z)V",
                     "setKeepScreenOnFlag(Z)V",
                     "saveScreenshot(Ljava/lang/String;II[I)V",
                     "postScreenshotToFacebook(Ljava/lang/String;II[I)V"}
                );
        }

        void addInput(Class& activity, Host& host) {
            activity.add("lockCursor", [&host] { host.lockPointer(true); })
                .add("unlockCursor", [&host] { host.lockPointer(false); })
                .add("isChromebook", [] { return true; }) // 引擎因此接受键盘和鼠标
                .add("hasHardwareKeyboard", [] { return true; })
                .add("getInputDevices", [] { return "keyboard;mouse;"; })
                // 开始的文字、最多几个字、是否限制、只要数字、多行、回车键的作用
                .add(
                    "showKeyboard",
                    [&host](std::string text, int maximum, bool, bool, bool multiline, int) {
                        host.openTextField(std::move(text), maximum, multiline);
                    }
                )
                .add("hideKeyboard", [&host] { host.closeTextField(); })
                .add("setTextBoxBackend", [&host](std::string text) { host.replaceText(std::move(text)); })
                .add("getTextBoxBackend", [&host] { return host.fieldText(); })
                .add("setCaretPosition", [&host](int position) { host.select(position, position); })
                .add("setTextBoxSelection", [&host](int start, int end) { host.select(start, end); }) // 3.11 起
                .add("getCaretPosition", [&host] { return host.caret(); })
                .add("getKeyFromKeyCode", [&host](int key, int, int) { return host.typedCharacter(key); })
                .add("setClipboard", [&host](std::string text) { host.setClipboard(std::move(text)); })
                .add(
                    "copyToClipboard",
                    [&host](std::vector<jbyte> text) { host.setClipboard(std::string(text.begin(), text.end())); }
                )
                .ignore(
                    {"getKeyboardHeight()F",
                     "readFromClipboard()Ljava/lang/String;",
                     "vibrate(I)V",
                     "isTablet()Z",
                     "getSystemService(Ljava/lang/String;)Ljava/lang/Object;",
                     "getWindow()Landroid/view/Window;",
                     "displayDialog(I)V",
                     "initiateUserInput(I)V",
                     "getUserInputStatus()I",
                     "getUserInputString()[Ljava/lang/String;"}
                );
        }

        void addStorage(Class& activity) {
            const auto data = [] { return options().dataDirectory.string(); };
            activity.add("getInternalStoragePath", data)
                .add("getExternalStoragePath", data)
                .add("getFilesStoragePath", data)
                .add("getFileSharingStoragePath", data)
                .add("getGalleryPath", data)
                .add("hasWriteExternalStoragePermission", [] { return true; })
                .add("hasReadMediaImagesPermission", [] { return true; })
                .add("hasPermission", [](std::string name) { return name == "WRITE_EXTERNAL_STORAGE"; })
                .add("copyInnerAssetFile", copyAsset)
                .add("copyInnerAssetDir", copyAsset)
                .add("calculateAvailableDiskFreeSpace", diskSpace)
                .add("getUsableSpace", diskSpace)
                .add("supportsSizeQuery", [](std::string) { return true; })
                .add("getRomSize", [] { return std::to_string(fs::space("/").capacity); })
                .ignore(
                    {"getLegacyExternalStoragePath(Ljava/lang/String;)Ljava/lang/String;",
                     "requestStoragePermission(I)V",
                     "requestMediaImagesPermission(I)V",
                     "requestContactsPermission()V",
                     "requestCameraPermission()V",
                     "requestAudioPermission()V",
                     "requestAllPermission()V",
                     "hasAudioPermission()Z",
                     "openAndroidAppSettings()V",
                     "pickImage(J)V",
                     "setFileDialogCallback(J)V",
                     "copyToPickedFile(Ljava/lang/String;)V",
                     "saveFile(Ljava/lang/String;)V",
                     "openFile()V",
                     "saveImageToGallery(Ljava/lang/String;)V",
                     "saveImageFromURL(Ljava/lang/String;Ljava/lang/String;)Z"}
                );
        }

        void addDevice(Class& activity) {
            const auto started = Clock::now();
            activity.add("getAndroidVersion", [] { return AndroidVersion; })
                .add("getOSName", [] { return "android"; })
                .add("getOSVersion", [] { return "12"; })
                .add("getDeviceModel", [] { return DeviceName; })
                .add("getPlatformStringVar", [](int) { return DeviceName; })
                .add("GetMyPackageName", [] { return PackageName; })
                .add("getSysLanguage", [] { return "zh"; })
                .add("getTimeZone", timeZone)
                .add("createUUID", createUuid)
                .add("isAppStateActive", [] { return true; })
                .add("getNtesAppInitStartTime", [started] { return milliseconds(started.time_since_epoch()); })
                .add("getTimeFromProcessStart", [started] { return milliseconds(Clock::now() - started); })
                .add(
                    "getHardwareInfo",
                    "()Lcom/mojang/minecraftpe/HardwareInformation;",
                    creator("com/mojang/minecraftpe/HardwareInformation")
                )
                .add(
                    "getBatteryMonitor",
                    "()Lcom/mojang/minecraftpe/BatteryMonitor;",
                    creator("com/mojang/minecraftpe/BatteryMonitor")
                )
                .add(
                    "getThermalMonitor",
                    "()Lcom/mojang/minecraftpe/ThermalMonitor;",
                    creator("com/mojang/minecraftpe/ThermalMonitor")
                )
                .add("getTotalMemory", device::totalMemory)
                .add("getMemoryLimit", [] { return device::totalMemory() - LowMemory; })
                .add("getFreeMemory", [] { return device::availableMemory() - LowMemory; })
                .add("getLowMemoryThreshold", [] { return LowMemory; })
                .add("getUsedMemory", device::footprint)
                .add("getPSSMemory", device::footprint)
                .add(
                    "getDebugMemoryInfo",
                    [](std::string name) { return name == "TotalPss" ? device::footprint() / 1024 : 0; }
                )
                .add("getIPAddresses", [] { return device::addresses(false); })
                .add("getBroadcastAddresses", [] { return device::addresses(true); })
                .ignore(
                    {"getAPIVersion(Ljava/lang/String;)I",
                     "getIsRunningInBrowserStack()Z",
                     "getSystemProcessInfo()Ljava/lang/String;",
                     "IsClassOK(Ljava/lang/String;)Z",
                     "isDeviceRooted()Z",
                     "getIsRoot()Z",
                     "getIsEmulator()Z",
                     "getCpuName()Ljava/lang/String;",
                     "getCpuFreq()Ljava/lang/String;",
                     "getFirstDeviceId()Ljava/lang/String;",
                     "getLegacyDeviceID()Ljava/lang/String;",
                     "setCachedDeviceId(Ljava/lang/String;)V",
                     "deviceIdCorrelationStart()V",
                     "getIMEI()Ljava/lang/String;",
                     "getMacAddress()Ljava/lang/String;",
                     "getMachineCode()Ljava/lang/String;",
                     "getNetworkISP()Ljava/lang/String;",
                     "getPackageSignMd5()Ljava/lang/String;",
                     "getBackGroundPng(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                     "updateLocalization(Ljava/lang/String;Ljava/lang/String;)V",
                     "initializeMulticast()V",
                     "setMulticastReferenceCounting(Z)V",
                     "acquireMulticast()V",
                     "releaseMulticast()V",
                     "isMulticastHeld()Z",
                     "GetDnsTxt(Ljava/lang/String;)Ljava/lang/String;"}
                );
        }

        // 不登录，所以只有属性要存住；聊天和名字的审查和 SDK 关掉审查时一样，一律通过。
        void addAccount(Class& activity) {
            const auto properties = std::make_shared<Properties>();
            const auto get        = [properties](std::string key) { return properties->get(key); };
            const auto set        = [properties](std::string key, std::string value) {
                properties->set(key, std::move(value));
            };
            constexpr auto passed = R"({"code":200,"message":"pass","regularId":"-1"})";
            activity.add("getPropStr", get)
                .add("setPropStr", set)
                .add(
                    "getPropInt",
                    [properties](std::string key, int value) {
                        const auto text = properties->get(key);
                        std::from_chars(text.data(), text.data() + text.size(), value);
                        return value;
                    }
                )
                .add(
                    "setPropInt",
                    [properties](std::string key, int value) { properties->set(key, std::to_string(value)); }
                )
                .add("getSecureStorageKey", get)
                .add("setSecureStorageKey", set)
                .add("getSdkUid", [properties] { return properties->get("mSdkUid"); })
                .add("setSdkUid", [properties](std::string uid) { properties->set("mSdkUid", std::move(uid)); })
                .add("reviewNickname", [](std::vector<jbyte>) { return passed; })
                .add("reviewWords", [](std::string, std::string, std::vector<jbyte>) { return passed; })
                .add("getChannel", [] { return "netease"; })
                .add("getAppChannel", [] { return "netease"; })
                .add("getPayChannel", [] { return "netease"; })
                .add("GetAuthTypeName", [] { return "native"; })
                .ignore(
                    {"unisdkInit()Z",
                     "unisdkLogin()V",
                     "unisdkPay(Ljava/lang/String;)V",
                     "getUnisdkVer()Ljava/lang/String;",
                     "shouldShowUnisdkUser()Z",
                     "openUnisdkUser()V",
                     "showUserLicense()V",
                     "shouldShowLogout()Z",
                     "logout()V",
                     "ntGuestBind()V",
                     "gameLoginSuccess()V",
                     "getSauthJson()Ljava/lang/String;",
                     "setLoginUid(Ljava/lang/String;)V",
                     "setUnisdkProp(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V",
                     "setUnisdkUserInfo(Ljava/lang/String;)V",
                     "onCreateRole(Ljava/lang/String;)V",
                     "setLeaveServer()V",
                     "setDctoolSceneInfo(Ljava/lang/String;)V",
                     "setDRPFString(Ljava/lang/String;)V",
                     "hasFeature(Ljava/lang/String;)Z",
                     "extendFunc(Ljava/lang/String;)V",
                     "isDarenUpdated()V",
                     "isLaunchedFromDW()Z",
                     "initEnvSDK(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                     "enableEnvSDKLog(Z)V",
                     "initNotifyBack(Ljava/lang/String;Ljava/lang/String;I)V",
                     "postAsync(Ljava/lang/String;Ljava/lang/String;)V",
                     "launchGameCallback(I)V",
                     "requestIntegrityToken(Ljava/lang/String;)V",
                     "checkLicense()I",
                     "hasBuyButtonWhenInvalidLicense()Z",
                     "buyGame()V",
                     "getAccessToken()Ljava/lang/String;",
                     "getClientId()Ljava/lang/String;",
                     "getProfileId()Ljava/lang/String;",
                     "getProfileName()Ljava/lang/String;"}
                );
        }

        // 分享、二维码、语音、朗读、别的程序。
        void addServices(Class& activity) {
            activity.add("launchUri", [](std::string address) { logInfo("Game", "没有打开网页 {}", address); })
                .ignore(
                    {"canOpenUrl(Ljava/lang/String;)Z",
                     "canOpenPackage(Ljava/lang/String;)Z",
                     "openPackageUrl(Ljava/lang/String;Ljava/lang/String;)Z",
                     "openMiniProgram(Ljava/lang/String;Ljava/lang/String;I)V",
                     "share(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                     "doShare(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;"
                     "Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                     "shareFile(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                     "isSharePlatformInstalled(Ljava/lang/String;)Z",
                     "createQRCode(Ljava/lang/String;IILjava/lang/String;Ljava/lang/String;)V",
                     "scannerQRCode(Ljava/lang/String;)V",
                     "musicPlay(Ljava/lang/String;)V",
                     "musicStop()V",
                     "musicPause()V",
                     "musicResume()V",
                     "initNgVoice()V",
                     "setNgVoicePropStr(Ljava/lang/String;Ljava/lang/String;I)V",
                     "startRecordVoice()V",
                     "stopRecordVoice()V",
                     "cancelRecordVoice()V",
                     "uploadVoiceFile()V",
                     "ngVoiceRequestPermission()V",
                     "ngVoiceHasPermission()Z",
                     "getTranslation()V",
                     "initCCVoice()V",
                     "isTTSInstalled()Z",
                     "isTTSEnabled()Z",
                     "setVolume(F)V",
                     "startTextToSpeech(Ljava/lang/String;)V",
                     "stopTextToSpeech()V",
                     "isTextToSpeechInProgress()Z",
                     "supportsTTSLanguage(Ljava/lang/String;)Z",
                     "setTTSLanguage(Ljava/lang/String;)V"}
                );
        }

        void addRuntime(Class& activity, Host& host) {
            const auto finish = [&host] { host.gameFinished(); };
            // mcdk 从日志里收集脚本的错误，到带有第二段（“DefaultPyErr”）的那一行为止。
            const auto script = [](std::string error, std::string kind) {
                logError("GameScript", "{}: {}", error, kind);
            };
            activity.add("quit", finish)
                .add("exitApp", finish)
                .add("setRuntimeMsg", [&host](std::string json) { host.runtimeMessage(json); })
                .add("postPyErrorDump", script)
                .add("postJsErrorDump", script)
                .add("tick", [&host] { host.tick(); })
                .add(
                    "runNativeCallbackOnUiThread",
                    [](jlong callback) {
                        runOnMainThread([callback] {
                            constexpr auto run =
                                "com_mojang_minecraftpe_MainActivity_nativeRunNativeCallbackOnUiThread";
                            callNative(EngineLibrary, run, nullptr, callback);
                        });
                    }
                )
                .ignore(
                    {"enterBackground()V",
                     "makeJavaDump()V",
                     "makeJniDump()V",
                     "setDumpUserInfo(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                     "bindDumpCondition(Ljava/lang/String;Ljava/lang/String;)V",
                     "unbindDumpCondition(Ljava/lang/String;Ljava/lang/String;)V"}
                );
        }
    } // namespace

    void defineMainActivity(Host& host) {
        defineClass("com/google/androidgamesdk/GameActivity", "android/content/ContextWrapper").add("finish", [&host] {
            host.gameFinished();
        });
        auto& activity = defineClass("com/mojang/minecraftpe/MainActivity", "com/google/androidgamesdk/GameActivity");
        addScreen(activity, host);
        addInput(activity, host);
        addStorage(activity);
        addDevice(activity);
        addAccount(activity);
        addServices(activity);
        addRuntime(activity, host);
    }
} // namespace runtime::java
