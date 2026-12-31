# McdkRuntime

在 Apple 芯片的 Mac 上运行网易「手机版测试工具」的安卓引擎。mcdk 用它启动游戏，编译出来是 mcdk 旁边的 `McdkRuntime.app`。

它不是模拟器：引擎的 arm64 机器码直接在 Mac 的处理器上执行，引擎要的安卓系统接口由这个程序提供。代码和本仓库使用同一份许可证。

## 组成

| 目录 | 内容 |
| --- | --- |
| `src/loader` | ELF 装载器：映射、重定位、构造函数，改写 macOS 上不能照原样执行的指令；崩溃报告 |
| `src/bionic` | 安卓的 libc、libm、libdl、liblog：换算数据布局、标志位和错误码，自己实现锁、epoll、变参函数等两边不同的部分 |
| `src/jni` | 没有字节码的 Java 虚拟机：一个类是一张表，方法是 C++ 函数。引擎问到而表里没有的，返回零值并在日志里记一次 |
| `src/android` | libandroid：资源、Looper、配置、窗口大小 |
| `src/game` | 引擎的启动顺序和生命周期、执行 Python，以及几样要在引擎里找到位置才能用的功能 |
| `src/platform` | 窗口、键鼠和触摸、输入法、声音；OpenGL ES 由 ANGLE 用 Metal 画 |
| `src/control` | mcdk 用的控制通道，见 [PROTOCOL.md](PROTOCOL.md) |
| `third_party` | 安卓的头文件（Apache-2.0） |

主线程相当于安卓的界面线程，处理窗口事件；游戏线程由引擎自己创建。

## 调试一个新版本的引擎

日志里会说明缺什么，不用反汇编也能看出大部分问题：

- `还没有实现的系统函数`：引擎新要的函数，加到 `src/bionic` 或 `src/android`。没有用到时不影响运行。
- `没有这个方法`：引擎新问的 Java 方法，加到 `src/jni`。返回零值不合适时才需要。
- `没有找到……`：`src/game/engine_search.cpp` 没有认出引擎里的某一处，只少那一项功能。

离线检查引擎补丁：

```bash
build/tools/mcdk/macos-runtime-build/runtime_engine_test <游戏目录>/lib/arm64-v8a
```

## 已知限制

- 不登录网易帐号，联机大厅、资源中心这些要登录的功能不可用。
- JavaScript 只解释执行：macOS 不给引擎的 V8 同时可写、可执行的内存。
- 网易自己的 Cocos 界面里不能输入文字，游戏的界面不受影响。
