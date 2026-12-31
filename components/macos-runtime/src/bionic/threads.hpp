#pragma once

namespace runtime::bionic {
    int threadId();  // 当前线程在 Linux 意义上的编号，主线程的等于进程号
    int coreCount(); // 告诉引擎有几个核心：像手机一样 4 到 8 个
} // namespace runtime::bionic
