#pragma once

// 面向游戏自动化的命令行入口，命令与退出码见 docs/cli.md。

namespace mcdk {
    struct UserConfig;
}

namespace mcdk::cli {

#ifdef _WIN32
    int parse(int argc, wchar_t* argv[]);
#else
    int parse(int argc, char* argv[]);
#endif

    // 从编辑器启动的游戏也登记成会话，这样 mcdk ps / call / logs / stop 和 AI 能接着操作它。
    // 名字是 default，同一工程里已有同名的在运行时依次用 default-2、default-3……
    void registerEditorSession(UserConfig& config);

} // namespace mcdk::cli
