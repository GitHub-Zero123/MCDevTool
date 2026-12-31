#pragma once

#include "../symbols.hpp"

namespace runtime {
    // 只给 3.10 用。它内置的 Tracy 记录一段程序时，只发出说明它的那块数据在哪里，采样端收到后再来问叫什么名字。引擎
    // 打开存档时临时建一组实体系统，跑一次就销毁，等问到时那里已经是别的内容，照着读会崩溃。
    // 所以换掉它收问题的函数：名字由我们先试着读，抄一份留着，让引擎照抄下来的回答，读不出来的就回答 ???。
    Symbols profilerInterposers(); // 交给 Loader::interpose

    // tracy::Socket::RecvBuffered：返回收到几个字节，对方断开了是 0，还没有数据是 -1。
    using ReceiveFunction = int(void* socket, void* buffer, int length, int timeout);
    int receiveQuestion(ReceiveFunction* receive, void* socket, void* buffer, int length, int timeout);
} // namespace runtime
