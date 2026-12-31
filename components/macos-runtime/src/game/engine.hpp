#pragma once

namespace runtime {
    // 引擎里没有公开接口、要自己找到位置才能用的几样东西。找位置在装载引擎的同时进行，
    // 找不到时只是少那一项功能，日志里说明，游戏照常运行。
    namespace Engine {
        void analyze(); // 装载之后、运行构造函数之前：在后台线程上开始找
        void install(); // 构造函数运行之后：等找完，改写需要改写的地方

        // 重新读取界面定义，和 PC 版按 Ctrl+R 一样。引擎在后台读，约 0.3 秒，读完之前 reloadingUi 为真。
        // 都只在引擎的主线程上，也就是 Host::tick 里。
        enum class Reload { Started, NotFound, NotReady };
        Reload reloadUi();
        bool   reloadingUi();
    } // namespace Engine
} // namespace runtime
