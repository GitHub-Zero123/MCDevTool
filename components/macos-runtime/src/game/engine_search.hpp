#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string_view>

#include "../loader/elf_image.hpp"

// 引擎里没有导出的几个函数，按结构找：类型的名字来自源代码，换了编译器也还在；由它们出发，沿着虚表、
// 取地址的指令、函数之间的调用走到要找的地方。不看用了哪个寄存器，不看长度，不记位置。
// 只读内存，不调用系统接口，要在重定位之后用。
namespace runtime {
    // 重新读取界面定义要用的，用法见 engine.cpp。
    struct ReloadParts {
        bool (*ready)();                                             // 引擎启动好了没有
        void* (*owner)();                                            // 网易的单例，保管着 MinecraftGame
        void* (*game)(void* owner);                                  // 从里面取出来
        std::size_t forEachClient;                                   // 它的虚表里“对每个客户端执行”是第几个
        void (*reload)(void* self, const int* impact, void* client); // PC 版按 Ctrl+R 时执行的
        void (**reloaded)(void* self, void* reports);                // 虚表里的一格：新定义读完之后执行的
        const void* dropScreens;                                     // 虚表：丢掉一个客户端打开过的界面
    };

    // 没找到的，说明断在哪一环。
    struct EngineParts {
        std::expected<ReloadParts, std::string_view>    reload;
        std::expected<std::uint32_t*, std::string_view> chatActivity; // 发出聊天消息时登记时间的函数
    };

    EngineParts findEngineParts(const ElfImage& engine);
} // namespace runtime
