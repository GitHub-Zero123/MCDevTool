// Java 的类和 libandroid 里不需要游戏就能验证的部分。引擎、窗口和库由这里的几个假的代替。
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <android/looper.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/android/android.hpp"
#include "../src/game/host.hpp"
#include "../src/jni/classes.hpp"
#include "../src/jni/device.hpp"
#include "../src/jni/environment.hpp"
#include "../src/loader/loader.hpp"
#include "../src/log.hpp"
#include "../src/options.hpp"
#include "../src/platform/native_window.hpp"

namespace {
    namespace fs = std::filesystem;
    using namespace runtime;
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    using Clock = std::chrono::steady_clock;
    using java::Ref;

    std::atomic<int> failures{0};
    std::atomic<int> checks{0};

    void check(bool condition, const std::string& what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    // 记下发生过的事，一个线程写，另一个等。
    class Record {
    public:
        void add(const std::string& event) {
            const std::lock_guard lock(mMutex);
            mEvents.push_back(event);
        }
        std::string text() {
            const std::lock_guard lock(mMutex);
            std::string           all;
            for (const auto& event : mEvents) all += event + "|";
            return all;
        }
        bool becomes(const std::string& wanted) {
            const auto deadline = Clock::now() + 5s;
            while (text() != wanted && Clock::now() < deadline) std::this_thread::sleep_for(2ms);
            return text() == wanted;
        }

    private:
        std::mutex               mMutex;
        std::vector<std::string> mEvents;
    };
    Record  hostHeard;
    Record  httpHeard;
    Record  logged;
    Options testOptions;

    struct FakeHost : Host {
        [[nodiscard]] Metrics metrics() const override { return {1440, 960, 2}; }
        void                  lockPointer(bool locked) override { hostHeard.add(locked ? "锁定" : "放开"); }
        void                  openTextField(std::string text, int maximum, bool multiline) override {
            field = std::move(text);
            hostHeard.add("打开 " + field + " 最多 " + std::to_string(maximum) + (multiline ? " 多行" : ""));
        }
        void                      closeTextField() override { hostHeard.add("关闭"); }
        void                      replaceText(std::string text) override { field = std::move(text); }
        void                      select(int start, int end) override { selected = {start, end}; }
        [[nodiscard]] std::string fieldText() const override { return field; }
        [[nodiscard]] int         caret() const override { return selected.second; }
        [[nodiscard]] int         typedCharacter(int key) override { return key == 29 ? 'a' : 0; }
        void                      setClipboard(std::string text) override { hostHeard.add("剪贴板 " + text); }
        void                      runtimeMessage(std::string_view json) override { hostHeard.add(std::string(json)); }
        void                      gameFinished() override { hostHeard.add("结束"); }
        void                      tick() override { hostHeard.add("一帧"); }

        std::string         field;
        std::pair<int, int> selected;
    };
    FakeHost host;

    // 引擎那一侧的库：只有几个本地方法。
    struct FakeLibrary : Module {
        [[nodiscard]] const std::string&         name() const override { return mName; }
        [[nodiscard]] const std::string&         path() const override { return mName; }
        [[nodiscard]] std::uintptr_t             base() const override { return 0; }
        [[nodiscard]] std::span<const std::byte> image() const override { return {}; }
        [[nodiscard]] std::span<const std::byte> programHeaders() const override { return {}; }
        [[nodiscard]] Nearest                    nearest(std::uintptr_t) const override { return {}; }
        [[nodiscard]] void*                      symbol(std::string_view symbol) const override {
            const auto found = symbols.find(std::string(symbol));
            return found != symbols.end() ? found->second : nullptr;
        }

        std::string                  mName;
        std::map<std::string, void*> symbols;
    };
    FakeLibrary library;

    std::string read(JNIEnv* env, jobject string) {
        const auto* bytes = env->GetStringUTFChars(static_cast<jstring>(string), nullptr);
        return bytes != nullptr ? bytes : "(null)";
    }

    // 像引擎那样调用一个对象的方法。
    class Caller {
    public:
        Caller(std::string_view type) : object(mFrame.environment.local(java::findClass(type).create())) {}
        explicit Caller(jobject object) : object(object) {}

        jvalue operator()(const char* name, const char* signature, std::vector<jvalue> arguments = {}) const {
            auto&       env    = mFrame.environment;
            const auto  id     = env.GetMethodID(env.GetObjectClass(object), name, signature);
            const auto  kind   = std::string_view(signature).substr(std::string_view(signature).find(')') + 1);
            jvalue      result = {};
            const auto* values = arguments.data();
            const auto& table  = *env.functions;
            auto* const mine   = const_cast<jvalue*>(values);
            switch (kind[0]) {
            case 'V':
                table.CallVoidMethodA(&env, object, id, mine);
                break;
            case 'Z':
                result.z = table.CallBooleanMethodA(&env, object, id, mine);
                break;
            case 'I':
                result.i = table.CallIntMethodA(&env, object, id, mine);
                break;
            case 'J':
                result.j = table.CallLongMethodA(&env, object, id, mine);
                break;
            default:
                result.l = table.CallObjectMethodA(&env, object, id, mine);
                break;
            }
            return result;
        }
        std::string text(const char* name, const char* signature, std::vector<jvalue> arguments = {}) const {
            return read(&mFrame.environment, (*this)(name, signature, std::move(arguments)).l);
        }

    private:
        java::LocalFrame mFrame;

    public:
        jobject object;
    };

    jvalue value(int number) {
        jvalue result{};
        result.i = number;
        return result;
    }
    jvalue value(jobject object) {
        jvalue result{};
        result.l = object;
        return result;
    }
    jvalue value(const char* text) { return value(java::Environment::current().NewStringUTF(text)); }
    jvalue bytes(std::string_view content) {
        auto&      env   = java::Environment::current();
        const auto array = env.NewByteArray(static_cast<jsize>(content.size()));
        env.SetByteArrayRegion(
            array,
            0,
            static_cast<jsize>(content.size()),
            reinterpret_cast<const jbyte*>(content.data())
        );
        return value(array);
    }

    void testActivity() {
        const Caller activity("com/mojang/minecraftpe/MainActivity");
        auto&        env = java::Environment::current();
        check(activity("getScreenWidth", "()I").i == 1440 && activity("getDisplayHeight", "()I").i == 960, "画面大小");
        check(activity("getPlatformDpi", "()I").i == 192, "Retina 屏幕是 192 dpi");
        check(activity("getAndroidVersion", "()I").i == 32 && activity("isChromebook", "()Z").z, "系统版本和键鼠");
        const auto uuid = activity.text("createUUID", "()Ljava/lang/String;");
        check(
            uuid.size() == 32 && uuid[12] == '4' && uuid != activity.text("createUUID", "()Ljava/lang/String;"),
            "UUID 是 32 个十六进制数字，每次不同"
        );

        activity("lockCursor", "()V");
        activity(
            "showKeyboard",
            "(Ljava/lang/String;IZZZI)V",
            {value("初始😀"), value(20), value(1), value(0), value(1), value(5)}
        );
        check(activity.text("getTextBoxBackend", "()Ljava/lang/String;") == "初始😀", "文本框的内容");
        activity("setTextBoxBackend", "(Ljava/lang/String;)V", {value("改过")});
        activity("setCaretPosition", "(I)V", {value(1)});
        check(
            activity.text("getTextBoxBackend", "()Ljava/lang/String;") == "改过"
                && activity("getCaretPosition", "()I").i == 1 && host.selected.first == 1,
            "引擎改文本框的内容和光标"
        );
        activity("setTextBoxSelection", "(II)V", {value(0), value(2)});
        check(host.selected == std::pair(0, 2), "3.11 的引擎选中一段");
        activity("hideKeyboard", "()V");
        activity("copyToClipboard", "([B)V", {bytes("字节")});
        activity("setRuntimeMsg", "(Ljava/lang/String;)V", {value(R"({"a":1})")});
        activity("finish", "()V");
        activity("tick", "()V");
        check(
            hostHeard.text() == "锁定|打开 初始😀 最多 20 多行|关闭|剪贴板 字节|{\"a\":1}|结束|一帧|",
            "引擎的要求到了窗口一侧：" + hostHeard.text()
        );
        check(
            activity("getKeyFromKeyCode", "(III)I", {value(29), value(0), value(1)}).i == 'a'
                && activity("getKeyFromKeyCode", "(III)I", {value(66), value(0), value(1)}).i == 0,
            "按键对应的字符"
        );

        activity("setPropInt", "(Ljava/lang/String;I)V", {value("数"), value(-5)});
        activity("setPropStr", "(Ljava/lang/String;Ljava/lang/String;)V", {value("名"), value("值")});
        check(
            activity("getPropInt", "(Ljava/lang/String;I)I", {value("数"), value(1)}).i == -5
                && activity("getPropInt", "(Ljava/lang/String;I)I", {value("名"), value(7)}).i == 7
                && activity("getPropInt", "(Ljava/lang/String;I)I", {value("没有"), value(8)}).i == 8
                && activity.text("getPropStr", "(Ljava/lang/String;)Ljava/lang/String;", {value("数")}) == "-5"
                && activity.text("getPropStr", "(Ljava/lang/String;)Ljava/lang/String;", {value("没有")}).empty(),
            "帐号 SDK 的属性"
        );
        activity(
            "postPyErrorDump",
            "(Ljava/lang/String;Ljava/lang/String;)V",
            {value("Traceback\n  第二行"), value("DefaultPyErr")}
        );
        check(
            logged.text().find("GameScript Traceback\n  第二行: DefaultPyErr") != std::string::npos,
            "脚本错误进日志"
        );
        check(
            activity("getImageData", "(Ljava/lang/String;)[I", {value("没有这张图.png")}).l == nullptr,
            "读不了的图片是 null"
        );
        check(!env.ExceptionCheck(), "没有留下异常");
    }

    void testCopying() {
        const Caller activity("com/mojang/minecraftpe/MainActivity");
        const auto   assets = testOptions.gameDirectory / "assets";
        const auto   data   = testOptions.dataDirectory;
        fs::create_directories(assets / "folder/inner");
        std::ofstream(assets / "folder/a.txt") << "a";
        std::ofstream(assets / "folder/inner/b.txt") << "b";
        fs::create_directories(data / "copy/inner");
        std::ofstream(data / "copy/inner/b.txt") << "旧的，比新的长";
        std::ofstream(data / "copy/kept.txt") << "留下";

        const auto copy = [&](const char* method, const std::string& source, const fs::path& target) {
            const std::vector<jvalue> arguments{value(source.c_str()), value(target.string().c_str())};
            return activity(method, "(Ljava/lang/String;Ljava/lang/String;)Z", arguments).z == JNI_TRUE;
        };
        const auto content = [](const fs::path& file) {
            std::ifstream input(file);
            return std::string(std::istreambuf_iterator<char>(input), {});
        };
        check(
            copy("copyInnerAssetDir", "folder", data / "copy") && content(data / "copy/a.txt") == "a"
                && content(data / "copy/inner/b.txt") == "b" && content(data / "copy/kept.txt") == "留下",
            "复制文件夹：覆盖同名的，留下别的"
        );
        check(
            copy("copyInnerAssetFile", "folder/a.txt", data / "new/c.txt") && content(data / "new/c.txt") == "a",
            "复制文件"
        );
        check(!copy("copyInnerAssetFile", "没有", data / "d.txt"), "源文件不存在");
        check(!copy("copyInnerAssetFile", "folder/a.txt", data.parent_path() / "outside.txt"), "不能写到数据目录外面");
        check(!copy("copyInnerAssetFile", "../outside", data / "e.txt"), "不能读到资源外面");
        check(!copy("copyInnerAssetFile", "/etc/hosts", data / "f.txt"), "绝对路径也不行");
    }

    jbyteArray decode(const char* base64) {
        auto&      env  = java::Environment::current();
        const auto type = env.FindClass("android/util/Base64");
        jvalue     arguments[]{value(base64), value(0)};
        return static_cast<jbyteArray>(env.functions->CallStaticObjectMethodA(
            &env,
            type,
            env.GetStaticMethodID(type, "decode", "(Ljava/lang/String;I)[B"),
            arguments
        ));
    }

    void testSecurity() {
        auto&      env    = java::Environment::current();
        const auto padded = decode("5L2g\n5aW9IQ==");
        check(
            env.GetArrayLength(padded) == 7 && std::memcmp(env.GetByteArrayElements(padded, nullptr), "你好!", 7) == 0,
            "Base64，带换行和补位"
        );

        const auto key = decode(
            "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA1jXn/hHQ0qztjQrr/YFux13YVSiTdea+J4dQ3rWMseEQTcoz1Z2l"
            "ywC3FyU+MPEZJwM4feehILE7BUVa3vaSfJogLdxxP44lhon+EQ78lt/84SNvKcuoRtdjjGqUhgk3YLT8mLwJ0iB3Lmm9oRly"
            "4cB7FILx3FonWLAFfXYmfPd4n2RKQ2BapnGmYZgwA8KkV4kWyLH7h6UBm2N+iPvhxBb6FMXNzdcufwjATXE+j3hkxMUkRnOR"
            "yM+uOGSgCaDrXa2kad5gEP/NIzEb6l6jPVL1jcEPeqNXWnnjfHF2RQDB5yjyDZQIAiUjwK2WwqMYYOTZxQG9qevptoGI0EQn"
            "XQIDAQAB"
        );
        const auto signature = decode(
            "FwvwUEIn9LIR+qBDHKWuy0Et7gsTBWw99vDFGz2+oZje6t88IvEoLLOrq0MkIkNlMM/+qQJWOT0U7MFuWlzjA+8A2QuidYCc"
            "jwixf0HF+upX4/xoisc1iIfjy/KgqgEj0o7BeKSVxCOdBtOW40tmJMBkiDyqDqXW5KQsW71nTTk1yAKO46xdBP35PS/xSBb1"
            "VG+nHFAWpsh0kF0FDg/pl4W2r5F7/F0YP+8WkEa8+BWAGaWOXlSISqD4i3BHwKASHeR9hcc9i86ZiU0L8+Dy5uMb2LtAUO27"
            "7l+El7pq3wARuli+pUjeUC+s/tnl/sXzsQYCvHF4bMXpxnRtTBmZ7w=="
        );
        const auto spec      = env.FindClass("java/security/spec/X509EncodedKeySpec");
        jvalue     encoded[] = {value(key)};
        const auto keySpec   = env.functions->NewObjectA(&env, spec, env.GetMethodID(spec, "<init>", "([B)V"), encoded);
        const auto verify    = [&](const char* message, jbyteArray signed_) {
            const Caller verifier("java/security/Signature");
            verifier("initVerify", "(Ljava/security/PublicKey;)V", {value(keySpec)});
            verifier("update", "([B)V", {bytes(std::string_view(message).substr(0, 5))});
            verifier("update", "([B)V", {bytes(std::string_view(message).substr(5))});
            return verifier("verify", "([B)Z", {value(signed_)}).z == JNI_TRUE;
        };
        check(verify("mcdk 的测试数据", signature), "正确的签名");
        check(!verify("mcdk 的测试数据!", signature), "内容变了");
        env.GetByteArrayElements(signature, nullptr)[100] ^= 1;
        check(!verify("mcdk 的测试数据", signature), "签名变了");
        check(
            !verify("mcdk 的测试数据", env.NewByteArray(256)) && !verify("mcdk 的测试数据", env.NewByteArray(3)),
            "乱写的签名"
        );
    }

    // libandroid 按名字取，和引擎一样。
    template <class T>
    T android(const std::string& name) {
        static const auto symbols = androidSymbols();
        const auto        found   = symbols.find(name);
        check(found != symbols.end(), "libandroid 有 " + name);
        return reinterpret_cast<T>(found->second);
    }

    void testAssets() {
        const auto folder = testOptions.gameDirectory / "assets/things";
        fs::create_directories(folder / "sub");
        std::ofstream(folder / "b.bin") << "0123456789";
        std::ofstream(folder / "a.bin") << "";
        const auto open    = android<void* (*)(void*, const char*, int)>("AAssetManager_open");
        const auto close   = android<void (*)(void*)>("AAsset_close");
        const auto readTo  = android<int (*)(void*, void*, std::size_t)>("AAsset_read");
        const auto seek    = android<off_t (*)(void*, off_t, int)>("AAsset_seek64");
        const auto length  = android<off_t (*)(void*)>("AAsset_getLength64");
        const auto file    = android<int (*)(void*, off_t*, off_t*)>("AAsset_openFileDescriptor");
        const auto openDir = android<void* (*)(void*, const char*)>("AAssetManager_openDir");
        const auto next    = android<const char* (*)(void*)>("AAssetDir_getNextFileName");

        void*                asset = open(nullptr, "things/b.bin", 0);
        std::array<char, 16> buffer{};
        check(asset != nullptr && length(asset) == 10, "打开资源");
        check(readTo(asset, buffer.data(), 4) == 4 && std::string(buffer.data()) == "0123", "读");
        off_t      start      = -1;
        off_t      size       = 0;
        const auto descriptor = file(asset, &start, &size);
        check(descriptor >= 0 && start == 0 && size == 10 && ::read(descriptor, buffer.data(), 3) == 3, "文件描述符");
        check(
            seek(asset, 2, SEEK_CUR) == 6 && readTo(asset, buffer.data(), 16) == 4 && buffer[0] == '6',
            "移动，互不影响"
        );
        check(readTo(asset, buffer.data(), 16) == 0, "到末尾了");
        ::close(descriptor);
        close(asset);
        check(
            open(nullptr, "things", 0) == nullptr && open(nullptr, "things/c", 0) == nullptr,
            "文件夹和不存在的打不开"
        );
        check(open(nullptr, (folder / "b.bin").c_str(), 0) == nullptr, "绝对路径不算资源");

        void*       listing = openDir(nullptr, "things");
        std::string names;
        while (const char* name = next(listing)) names += std::string(name) + " ";
        check(names == "a.bin b.bin ", "列出文件，不含文件夹：" + names);
        check(next(openDir(nullptr, "没有")) == nullptr, "不存在的文件夹是空的");

        std::array<char, 2> code{};
        android<void (*)(void*, char*)>("AConfiguration_getLanguage")(nullptr, code.data());
        check(code[0] == 'z' && code[1] == 'h', "语言");
        ANativeWindow window;
        window.width = 300;
        check(android<int (*)(ANativeWindow*)>("ANativeWindow_getWidth")(&window) == 300, "窗口的大小");
        check(androidInterposers().contains("SwappyGL_init"), "不启动 Swappy");
    }

    void testLooper() {
        const auto prepare = android<ALooper* (*)(int)>("ALooper_prepare");
        const auto poll    = android<int (*)(int, int*, int*, void**)>("ALooper_pollOnce");
        const auto add     = android<int (*)(ALooper*, int, int, int, ALooper_callbackFunc, void*)>("ALooper_addFd");
        const auto remove  = android<int (*)(ALooper*, int)>("ALooper_removeFd");
        const auto wake    = android<void (*)(ALooper*)>("ALooper_wake");
        std::thread([&] {
            check(poll(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR, "没有准备过的线程");
            auto* looper = prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
            check(looper == prepare(0) && looper == android<ALooper* (*)()>("ALooper_forThread")(), "每个线程一个");

            auto start = Clock::now();
            check(
                poll(60, nullptr, nullptr, nullptr) == ALOOPER_POLL_TIMEOUT && Clock::now() - start >= 59ms,
                "等满时间"
            );
            check(poll(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_TIMEOUT, "0 表示不等");

            start = Clock::now();
            std::thread waker([&] {
                std::this_thread::sleep_for(30ms);
                wake(looper);
                wake(looper);
            });
            check(
                poll(-1, nullptr, nullptr, nullptr) == ALOOPER_POLL_WAKE && Clock::now() - start < 2s,
                "别的线程叫醒"
            );
            waker.join();
            while (poll(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_WAKE) {}

            std::array<int, 2> first{};
            std::array<int, 2> second{};
            ::pipe(first.data());
            ::pipe(second.data());
            int  tag   = 0;
            int  count = 0;
            auto once  = [](int descriptor, int events, void* data) {
                char byte = 0;
                check(events == ALOOPER_EVENT_INPUT && ::read(descriptor, &byte, 1) == 1, "回调收到可读");
                return ++*static_cast<int*>(data) < 2 ? 1 : 0; // 第二次之后不再要了
            };
            check(add(looper, first[0], 7, ALOOPER_EVENT_INPUT, nullptr, &tag) == 1, "登记，没有回调");
            check(
                add(looper, second[0], ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, once, &count) == 1,
                "登记，有回调"
            );
            check(add(looper, 0, -1, ALOOPER_EVENT_INPUT, nullptr, nullptr) == -1, "没有回调时编号不能是负数");
            while (poll(0, nullptr, nullptr, nullptr) == ALOOPER_POLL_WAKE) {}

            int   descriptor = -1;
            int   events     = -1;
            void* data       = nullptr;
            ::write(first[1], "x", 1);
            check(
                poll(1000, &descriptor, &events, &data) == 7 && descriptor == first[0] && events == ALOOPER_EVENT_INPUT
                    && data == &tag,
                "返回编号和登记时的数据"
            );
            check(poll(1000, nullptr, nullptr, nullptr) == 7, "没有读走就一直可读");
            check(remove(looper, first[0]) == 1 && remove(looper, first[0]) == 0, "去掉");
            for (int round = 0; round < 3; ++round) ::write(second[1], "x", 1);
            check(poll(1000, &descriptor, &events, &data) == ALOOPER_POLL_CALLBACK && data == nullptr, "运行回调");
            check(poll(1000, nullptr, nullptr, nullptr) == ALOOPER_POLL_CALLBACK && count == 2, "再来一次");
            check(poll(10, nullptr, nullptr, nullptr) == ALOOPER_POLL_TIMEOUT && count == 2, "回调返回 0 之后不再调用");
        }).join();
    }

    // 一次 WebSocket 连接的服务端，照 mcdk 的联机中转的样子回答。
    std::uint16_t serve(std::function<void(int)> talk) {
        const int   listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        socklen_t   size        = sizeof(address);
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener, reinterpret_cast<const sockaddr*>(&address), size);
        ::listen(listener, 1);
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
        std::thread([listener, talk = std::move(talk)] {
            const int client = ::accept(listener, nullptr, nullptr);
            ::close(listener);
            talk(client);
            ::close(client);
        }).detach();
        return ntohs(address.sin_port);
    }

    void testWebSocket() {
        library.symbols["Java_com_xbox_httpclient_HttpClientWebSocket_onOpen"] =
            address(+[](JNIEnv* env, jobject self) {
                const auto field = env->GetFieldID(env->GetObjectClass(self), "owner", "J");
                httpHeard.add("打开 " + std::to_string(env->GetLongField(self, field)));
            });
        library.symbols["Java_com_xbox_httpclient_HttpClientWebSocket_onMessage"] =
            address(+[](JNIEnv* env, jobject, jstring text) { httpHeard.add(read(env, text)); });
        library.symbols["Java_com_xbox_httpclient_HttpClientWebSocket_onClose"] =
            address(+[](JNIEnv*, jobject, jint code) { httpHeard.add("关闭 " + std::to_string(code)); });
        library.symbols["Java_com_xbox_httpclient_HttpClientWebSocket_onFailure"] =
            address(+[](JNIEnv*, jobject, jint code) { httpHeard.add("失败 " + std::to_string(code)); });

        Record     server;
        const auto port = serve([&server](int client) {
            std::string request;
            char        byte = 0;
            while (!request.ends_with("\r\n\r\n") && ::recv(client, &byte, 1, 0) == 1) request += byte;
            server.add(request.substr(0, request.find('\r')));
            // 第一帧和握手的回答一起到；接着是分成两片的一条，中间夹着一个 ping。
            constexpr auto answer = "HTTP/1.1 101 Switching Protocols\r\n\r\n\x81\x06你好\x01\x01"
                                    "A\x89\x00\x80\x01"
                                    "B"sv;
            ::send(client, answer.data(), answer.size(), 0);
            for (int frame = 0; frame < 3; ++frame) { // pong、一条文字、关闭
                std::array<unsigned char, 6> head{};
                std::array<char, 125>        payload{};
                ::recv(client, head.data(), head.size(), MSG_WAITALL);
                const std::size_t length = head[1] & 0x7F;
                if (length > 0) ::recv(client, payload.data(), length, MSG_WAITALL);
                for (std::size_t at = 0; at < length; ++at) payload[at] ^= static_cast<char>(head[2 + at % 4]);
                const auto text = (head[0] & 15) == 1 ? std::string(payload.data(), length) : std::to_string(length);
                server.add(std::to_string(head[0] & 15) + " " + text);
            }
            const char bye[]{'\x88', 2, 3, '\xE8'};
            ::send(client, bye, sizeof(bye), 0);
        });

        auto&      env  = java::Environment::current();
        const auto type = env.FindClass("com/xbox/httpclient/HttpClientWebSocket");
        jvalue     owner{};
        owner.j          = 77;
        const auto start = [&] {
            return Caller(env.functions->NewObjectA(&env, type, env.GetMethodID(type, "<init>", "(J)V"), &owner));
        };
        const auto socket = start();
        const auto url    = "ws://127.0.0.1:" + std::to_string(port) + "/1/2/host/票?x=1";
        socket("connect", "(Ljava/lang/String;Ljava/lang/String;)V", {value(url.c_str()), value("")});
        check(httpHeard.becomes("打开 77|你好|AB|"), "握手和收到的消息：" + httpHeard.text());
        check(socket("sendMessage", "(Ljava/lang/String;)Z", {value("回答")}).z == JNI_TRUE, "发送");
        socket("disconnect", "(I)V", {value(1000)});
        check(httpHeard.becomes("打开 77|你好|AB|关闭 1000|"), "关闭：" + httpHeard.text());
        check(server.becomes("GET /1/2/host/票?x=1 HTTP/1.1|10 0|1 回答|8 2|"), "服务端收到的：" + server.text());

        const auto refused = start();
        refused("connect", "(Ljava/lang/String;Ljava/lang/String;)V", {value("wss://example.com/"), value("")});
        check(httpHeard.becomes("打开 77|你好|AB|关闭 1000|失败 -1|"), "连不上时马上失败");
    }

    void testDevice() {
        std::cout << device::processorName() << "，" << device::coreCount() << " 核（性能核 "
                  << device::performanceCoreCount() << "，" << device::clusterCount() << " 组），内存 "
                  << (device::totalMemory() >> 20) << " MB，可用 " << (device::availableMemory() >> 20)
                  << " MB，本进程 " << (device::footprint() >> 20) << " MB\n";
        for (const bool broadcast : {false, true}) {
            for (const auto& address : device::addresses(broadcast))
                std::cout << (broadcast ? "广播 " : "地址 ") << address << '\n';
        }
        check(device::totalMemory() > 1LL << 30 && device::availableMemory() > 0, "内存");
        check(device::availableMemory() < device::totalMemory() && device::footprint() > 1 << 20, "内存的多少说得通");
        check(
            device::coreCount() > 0 && device::performanceCoreCount() > 0
                && device::performanceCoreCount() <= device::coreCount() && device::clusterCount() > 0,
            "处理器"
        );

        // 2×2：不透明的红、半透明的绿，不透明的蓝、全透明。
        const auto png = decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAF0lEQVR4nGP4z8DwHwgbGID0f05OTgYAOy0Fl3zJUpAAAAAA"
            "SUVORK5CYII="
        );

        const auto   picture = testOptions.gameDirectory / "assets/good.png";
        const Caller activity("com/mojang/minecraftpe/MainActivity");
        auto&        env = java::Environment::current();
        std::ofstream(picture, std::ios::binary)
            .write(reinterpret_cast<const char*>(env.GetByteArrayElements(png, nullptr)), env.GetArrayLength(png));
        const auto pixels =
            static_cast<jintArray>(activity("getImageData", "(Ljava/lang/String;)[I", {value("good.png")}).l);
        const auto*             found = env.GetIntArrayElements(pixels, nullptr);
        const std::vector<jint> wanted{2, 2, jint(0xFFFF0000), jint(0x8000FF00), jint(0xFF0000FF), 0};
        check(
            pixels != nullptr && std::vector<jint>(found, found + env.GetArrayLength(pixels)) == wanted,
            "图片的像素是 ARGB"
        );
    }

    // 主线程交给系统的队列之后，别的线程可以让它做事。
    void testMainThread(ALooper* mainLooper) {
        bool onMain = false;
        runOnMainThread([&] { onMain = ::pthread_main_np() != 0; });
        check(onMain, "在主线程上运行，并等它结束");

        static std::atomic<int> calls{0};
        std::array<int, 2>      ends{};
        ::pipe(ends.data());
        const auto add = android<int (*)(ALooper*, int, int, int, ALooper_callbackFunc, void*)>("ALooper_addFd");
        add(
            mainLooper,
            ends[0],
            0,
            ALOOPER_EVENT_INPUT,
            [](int descriptor, int, void*) {
                char byte = 0;
                ::read(descriptor, &byte, 1);
                check(::pthread_main_np() != 0, "主线程的 ALooper 在主线程上回调");
                return ++calls < 3 ? 1 : 0;
            },
            nullptr
        );
        for (int round = 0; round < 5; ++round) {
            ::write(ends[1], "x", 1);
            std::this_thread::sleep_for(10ms);
        }
        check(calls == 3, "回调返回 0 之后不再通知");
    }
} // namespace

namespace runtime {
    void log(LogLevel, std::string_view tag, std::string_view text) {
        logged.add(std::string(tag) + " " + std::string(text));
    }
    void fatal(std::string_view tag, std::string_view text) {
        std::cerr << tag << ' ' << text << '\n';
        std::exit(1);
    }
    const Options& options() { return testOptions; }

    struct Loader::Impl {};
    Loader::Loader(fs::path) {}
    Loader::~Loader() = default;
    Module* Loader::find(std::string_view) const { return &library; }
    Loader& loader() {
        static Loader only("");
        return only;
    }
} // namespace runtime

int main() {
    const auto folder = fs::temp_directory_path() / ("android_test-" + std::to_string(::getpid()));
    fs::create_directories(folder / "game/assets");
    fs::create_directories(folder / "data");
    testOptions.gameDirectory = folder / "game";
    testOptions.dataDirectory = folder / "data";

    java::defineMainActivity(host);
    java::defineSystemClasses();
    java::defineSecurityClasses();
    java::defineHttpClasses();
    prepareMainLooper();
    auto* mainLooper = android<ALooper* (*)()>("ALooper_forThread")();

    testActivity();
    testCopying();
    testSecurity();
    testAssets();
    testLooper();
    testWebSocket();
    testDevice();
    std::thread([mainLooper, folder] {
        testMainThread(mainLooper);
        fs::remove_all(folder);
        std::cout << checks - failures << " / " << checks << " 项通过" << std::endl;
        std::_Exit(failures == 0 ? 0 : 1);
    }).detach();
    ::CFRunLoopRun(); // 主队列因此在主线程上运行。dispatch_main 会结束主线程，换别的线程运行它。
}
