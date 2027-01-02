#pragma once

#include <cstddef>

#include <sys/types.h>

// eventfd：读写都用同一个描述符，内容是一个 64 位的计数。苹果没有，read、write、close 遇到它时交给这里。
namespace runtime::bionic {
    [[nodiscard]] bool isCounter(int descriptor);
    ssize_t            readCounter(int descriptor, void* buffer, std::size_t size);
    ssize_t            writeCounter(int descriptor, const void* buffer, std::size_t size);
    void               closeCounter(int descriptor); // 不是 eventfd 时什么都不做
} // namespace runtime::bionic
