// 在真正的引擎里找没有导出的函数，每个版本都该跑一遍：engine_test <游戏目录>/lib/arm64-v8a
// 只装载和查找，不运行引擎的代码，所以系统函数都用一个占位的地址。没有给目录时什么也不做。
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "../src/game/engine_search.hpp"
#include "../src/loader/loader.hpp"

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cout << "engine_test: 没有给出游戏的库所在的目录，跳过\n";
        return 0;
    }
    using Clock        = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;

    runtime::Loader loader(argv[1]);
    static int      nothing = 0;
    for (const char* name :
         {"libc.so", "libm.so", "libdl.so", "libstdc++.so", "liblog.so", "libz.so", "libandroid.so"}) {
        loader.provide(name, {});
    }
    for (const char* name : {"libEGL.so", "libGLESv2.so", "libGLESv3.so"}) loader.provide(name, {});
    // 缺少的函数由装载器处理，变量要有。
    runtime::Symbols variables;
    for (const char* name : {"environ", "stdin", "stdout", "stderr", "__sF", "_ctype_"}) variables[name] = &nothing;
    loader.provide("variables", variables);
    // 和安卓上 MainActivity 装载它们的顺序一样。
    for (const char* name :
         {"libc++_shared.so", "libHttpClient.Android.so", "libPlayFabMultiplayer.so", "libfmod.so"}) {
        loader.load(name);
    }
    const auto& engine = loader.load("libminecraftpe.so");

    const auto              headers = engine.programHeaders();
    const auto*             first   = reinterpret_cast<const runtime::ElfImage::Segment*>(headers.data());
    const runtime::ElfImage image(
        reinterpret_cast<std::byte*>(engine.base()),
        {first, first + headers.size() / sizeof(runtime::ElfImage::Segment)}
    );
    const auto started = Clock::now();
    const auto parts   = runtime::findEngineParts(image);
    std::cout << "查找用时 " << Milliseconds(Clock::now() - started).count() << " 毫秒\n";

    const auto show = [&](const char* what, const auto* place) {
        std::cout << "  " << what << " +0x" << std::hex << reinterpret_cast<std::uintptr_t>(place) - engine.base()
                  << std::dec << '\n';
    };
    const auto shown = [](const auto& part, const char* what) {
        std::cout << what << (part ? "：" : "：没有找到“" + std::string(part.error()) + "”") << '\n';
        return part.has_value();
    };
    const bool reload = shown(parts.reload, "重新读取界面定义");
    if (reload) {
        show("引擎启动好了没有", reinterpret_cast<const std::byte*>(parts.reload->ready));
        show("单例", reinterpret_cast<const std::byte*>(parts.reload->owner));
        show("从单例取 MinecraftGame", reinterpret_cast<const std::byte*>(parts.reload->game));
        std::cout << "  forEachClientInstance 是第 " << parts.reload->forEachClient << " 个\n";
        show("重新读取", reinterpret_cast<const std::byte*>(parts.reload->reload));
        show("读完之后", reinterpret_cast<const std::byte*>(*parts.reload->reloaded));
        show("丢掉界面的虚表", static_cast<const std::byte*>(parts.reload->dropScreens));
    }
    const bool chat = shown(parts.chatActivity, "登记聊天时间");
    if (chat) show("函数", *parts.chatActivity);
    return reload && chat ? 0 : 1;
}
