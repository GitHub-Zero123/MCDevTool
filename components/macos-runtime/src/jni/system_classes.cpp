#include "classes.hpp"

#include <memory>
#include <string>
#include <utility>

#include "../options.hpp"
#include "device.hpp"
#include "object.hpp"

namespace runtime::java {
    namespace {
        struct File : Object {
            explicit File(std::string path) : Object(findClass("java/io/File")), path(std::move(path)) {}
            const std::string path;
        };

        void defineJavaClasses() {
            defineClass("java/lang/Object").add("toString", [](Object& self) {
                const auto* error = dynamic_cast<const Throwable*>(&self);
                return error != nullptr ? self.type().name + ": " + error->message : self.type().name;
            });
            // 引擎先从 MainActivity 拿类加载器，之后的类都经过它找。
            const auto load = [](std::string name) { return findClass(name).shared_from_this(); };
            defineClass("java/lang/Class")
                .add("getClassLoader", "()Ljava/lang/ClassLoader;", creator("java/lang/ClassLoader"));
            defineClass("java/lang/ClassLoader")
                .add("findClass", "(Ljava/lang/String;)Ljava/lang/Class;", load)
                .add("loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", load);
            defineClass("java/io/File").add("getPath", [](File& self) { return self.path; });
        }

        void defineAndroidClasses() {
            defineClass("android/os/Build$VERSION").constant("SDK_INT", "I", Type<jint>::to(AndroidVersion));
            defineClass("android/content/Context")
                .add("getPackageName", [] { return PackageName; })
                .constant("INPUT_METHOD_SERVICE", "Ljava/lang/String;", Type<std::string>::to("input_method"));
            defineClass("android/content/ContextWrapper", "android/content/Context")
                .add("getCacheDir", "()Ljava/io/File;", [] {
                    return Ref(std::make_shared<File>(options().cacheDirectory.string()));
                });
            defineClass("android/app/Application", "android/content/ContextWrapper");
            defineClass("android/app/ActivityThread")
                .add("currentActivityThread", "()Landroid/app/ActivityThread;", creator("android/app/ActivityThread"))
                .add("getApplication", "()Landroid/app/Application;", creator("android/app/Application"));

            // GameActivity 把它们整个读一遍，引擎却一项也不用。0 表示“没有定义”。
            auto& configuration = defineClass("android/content/res/Configuration");
            for (const auto* field :
                 {"colorMode",
                  "densityDpi",
                  "fontWeightAdjustment",
                  "hardKeyboardHidden",
                  "keyboard",
                  "keyboardHidden",
                  "mcc",
                  "mnc",
                  "navigation",
                  "navigationHidden",
                  "orientation",
                  "screenHeightDp",
                  "screenLayout",
                  "screenWidthDp",
                  "smallestScreenWidthDp",
                  "touchscreen",
                  "uiMode"}) {
                configuration.constant(field, "I", {});
            }
            configuration.constant("fontScale", "F", Type<jfloat>::to(1));
            defineClass("androidx/core/view/WindowInsetsCompat$Type")
                .ignore(
                    {"captionBar()I",
                     "displayCutout()I",
                     "ime()I",
                     "mandatorySystemGestures()I",
                     "navigationBars()I",
                     "statusBars()I",
                     "systemBars()I",
                     "systemGestures()I",
                     "tappableElement()I"}
                );
        }

        void defineDeviceClasses() {
            const auto processor = device::processorName();
            defineClass("com/mojang/minecraftpe/HardwareInformation")
                .add("getAndroidVersion", [] { return "Android 12"; })
                .add("getDeviceModelName", [] { return DeviceName; })
                .add("getRawModelName", [] { return DeviceName; })
                .add("getCPUType", [] { return "arm64-v8a"; })
                .add("getCPUName", [processor] { return processor; })
                .add("getSoCName", [processor] { return processor; })
                .add("getCPUBits", [] { return 64; })
                .add("getNumCores", [] { return device::coreCount(); })
                .add("getPerformanceCoreCount", [] { return device::performanceCoreCount(); })
                .add("getNumClusters", [] { return device::clusterCount(); })
                .ignore(
                    {"getCPUFeatures()Ljava/lang/String;",
                     "getBoard()Ljava/lang/String;",
                     "getSerialNumber()Ljava/lang/String;",
                     "getSecureId()Ljava/lang/String;",
                     "getInstallerPackageName()Ljava/lang/String;",
                     "getSignaturesHashCode()I",
                     "getIsRooted()Z"}
                );
            // 一直插着电，而且充满了。
            defineClass("com/mojang/minecraftpe/BatteryMonitor")
                .add("getBatteryLevel", [] { return 100; })
                .add("getBatteryScale", [] { return 100; })
                .add("getBatteryStatus", [] { return 5; })
                .add("getBatteryTemperature", [] { return 250; }); // 十分之一摄氏度
            defineClass("com/mojang/minecraftpe/ThermalMonitor").ignore({"getLowPowerModeEnabled()Z"});
            defineClass("com/mojang/minecraftpe/DateTimeHelper").add("Is24HourTimeFormat", [] { return true; });
        }

        void defineSoundClasses() {
            defineClass("org/fmod/FMOD")
                .add("checkInit", [] { return true; })
                .add(
                    "getAssetManager",
                    "()Landroid/content/res/AssetManager;",
                    creator("android/content/res/AssetManager")
                )
                .add("getOutputSampleRate", [] { return 48000; })
                .add("fileDescriptorFromUri", [](std::string) { return -1; })
                .ignore(
                    {"init(Landroid/content/Context;)V",
                     "close()V",
                     "supportsLowLatency()Z",
                     "getDeviceName(I)Ljava/lang/String;",
                     "getDeviceType(I)I"}
                );
        }

        // 引擎启动时就来取这几个类的实例。它们是网易自己的界面用的：另一套输入框、网页、字体、相册、直播。
        void defineUnusedClasses() {
            for (const std::string name : {"CocosUIKeyboard", "CocosWebView", "CocosUIMTextFont", "Photo", "CCLive"}) {
                const auto path = "com/mojang/minecraftpe/" + name;
                defineClass(path).ignore({"getInstance()L" + path + ";"});
            }
            defineClass("com/netease/androidcrashhandler/NTCrashHunterKit")
                .ignore({"handleException(Ljava/lang/Throwable;)V"});
        }
    } // namespace

    void defineSystemClasses() {
        defineJavaClasses();
        defineAndroidClasses();
        defineDeviceClasses();
        defineSoundClasses();
        defineUnusedClasses();
    }
} // namespace runtime::java
