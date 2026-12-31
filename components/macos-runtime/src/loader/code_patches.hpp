#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "elf_image.hpp"

namespace runtime {
    // 安卓的代码里有三样东西在 macOS 上不能照原样执行，装载时改掉。只读写内存，不调用系统接口。

    // 前两样逐字改，一条换一条，各块互不相干，可以几个线程分着做：
    //  - 线程指针在 TPIDR_EL0 里，macOS 不替程序保存它。TPIDRRO_EL0 指向系统的线程数据，安卓代码只读
    //    其中 0x28 处的栈保护值，那里的内容对一个线程来说是不变的。
    //  - 引擎里的 Breakpad 直接用 svc 进行系统调用，编号在 macOS 上是另一回事。让它们都返回“没有这个调用”，
    //    Breakpad 于是放弃安装，崩溃由我们自己的报告处理。
    // 返回 Rd 域是 x18 的指令，交给 moveX18。
    std::vector<const std::uint32_t*> patchInstructions(std::span<std::uint32_t> code);

    // 给适配代码用的一块空地，离代码要近到一条 B 指令（128 MB）跳得到。
    struct CodeSpace {
        std::span<std::uint32_t> words;
        std::size_t              used = 0;
    };

    // 第三样：macOS 随时可能清掉 x18，而老工具链把它当普通的临时寄存器，引擎的 Python 字节码循环和 PhysX 都这样。
    // 用到它的函数改用一个自己没有用到的向量寄存器，那里的值系统会保存；读写内存、寄存器互传仍是一条指令，
    // 别的绕道适配代码。用的是不必替调用者保存的向量寄存器，所以函数的开头和结尾不用动。
    // 没有空闲的向量寄存器，或者 x18 的值要跨过函数调用时，放在线程自己的 8 个字节里（TPIDRRO_EL0 + threadSlot）。
    struct X18Report {
        std::size_t                       functions    = 0;
        std::size_t                       instructions = 0; // 用到 x18 的
        std::size_t                       adapters     = 0; // 其中要绕道的
        std::vector<const std::uint32_t*> unsupported;      // 不会改的指令，所在的函数整个保持原样
    };
    X18Report moveX18(
        const ElfImage&                       image,
        std::span<const std::uint32_t* const> writers,
        CodeSpace&                            space,
        std::uint32_t                         threadSlot
    );
} // namespace runtime
