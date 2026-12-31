# 在 macOS 上使用 mcdk

mcdk 可以在 Apple 芯片的 Mac 上直接运行网易的「手机版测试工具」来测试 MOD，不需要虚拟机和模拟器。`.mcdev.json`、命令行、MCP 工具和 VS Code 插件的用法与 Windows 相同，这里只写不同的地方。

## 准备游戏

需要 macOS 13.3 或更新，每个游戏版本占约 3 GB 磁盘。

1. 打开[网易开发者平台](https://mcdev.webapp.163.com/#/square)，点「手机版测试工具下载」，得到一个 APK。
2. 导入 APK，每个版本做一次，不到半分钟。用 VS Code 插件时，第一次启动会请你选择这个文件；用命令行时执行：

   ```bash
   mcdk games install ~/Downloads/dev_launcher_3.10.100.301421.apk
   ```

`mcdk games` 列出导入过的版本，启动时默认用最新的。要固定一个版本，在 `.mcdev.json` 里写（插件设置页的「启动器设置」里也能选）：

```json
{ "macos_game_version": "3.10.100.301421" }
```

`game_executable_path` 只给 Windows 用，所以两边可以共用一份 `.mcdev.json`。配置里的 `D:/...` 路径，mcdk 会在工程的上级目录里找末尾相同的目录代替；找不到时，模组目录和皮肤跳过并提示，`world_source_path` 则不启动。

导入的游戏、不隔离时的存档和日志在 `~/Library/Application Support/mcdk`（可用环境变量 `MCDK_HOME` 改）。不要的版本直接删掉 `games` 下对应的目录。

## 安装命令行

VS Code 插件自带 mcdk，在它的终端里可以直接使用。要在别处使用，解压 `mcdk-macos-arm64.tar.gz` 并加进 PATH：

```bash
mkdir -p ~/mcdk && tar -xzf mcdk-macos-arm64.tar.gz -C ~/mcdk
xattr -dr com.apple.quarantine ~/mcdk     # 浏览器下载的文件，系统会拦着不让运行
echo 'export PATH="$HOME/mcdk:$PATH"' >> ~/.zshrc
```

让 AI 工具经 MCP 操作游戏时，用同一目录里的 `mcdk_stdio_bridge`，配置见[它的说明](../tools/mcdk_stdio_bridge/README.md)。

## 同时开几个游戏

一个游戏占 1.5～2 GB 内存。

| 想做的事 | 做法 |
| --- | --- |
| 几个工程各测各的 | 在各自的 VS Code 窗口里按 Ctrl+F5 或 F5。包互不影响，打开的都是自己平时的存档 |
| 一个工程，几个客户端联机 | 再按一次 Ctrl+F5，选「联机」 |
| 一个工程，几个窗口互不影响 | 再按一次 Ctrl+F5，选「单独再开一个」。它用另一个存档，名字后面带 `__default-2` |
| 自己在玩，让 AI 在后台另开一局测试 | `mcdk run --session a --background --detach` |
| 让 AI 进来当第二个玩家 | `mcdk run --session b --join default --background --detach` |
| 同时跑两个引擎版本 | `mcdk run --session old --set macos_game_version=3.10.100.301421 --detach` |

新窗口自动避开已经开着的：先占屏幕四角，再往中间放，挤的时候互相盖住一部分，每个都看得到，标题上写着会话名。后台启动的始终在你自己的窗口后面。要自己定时加 `--window-size 1280x720 --window-position 0,40`，单位是像素，不写时画面是 1440x960。后台的画面总按视网膜屏的比例画，在哪台 Mac 上都一样大。

两个工程的 `world_folder_name` 相同时，后开的那个同样换一个带会话名的存档，同一个存档不会被打开两次。

联机的访客用同样的模组，和主机重名时名字后面加上编号或会话名。联机只在这台 Mac 里进行，但要连着 Wi-Fi 或网线，两个客户端靠网卡地址找到对方。自定义皮肤只有自己看得到，对方看到的是 Steve：引擎要等网易审核过皮肤才给别人看。

## 键鼠和触屏

按 **Option** 在键鼠和触屏之间切换。键鼠时和 PC 一样，模组的界面里也有滚轮和悬停；触屏时鼠标当手指用，按住拖动转视角，和手机一样没有滚轮和悬停。

## 模组设置

在 Mac 上用 mcdk 启动游戏，打开暂停菜单里的「模组设置」，就能在网易自带的 JSON UI 中切换各个模组的设置页。命令行和 VS Code 都直接支持，无需安装额外的包或改工程配置。

模组照常在客户端 `UiInitFinished` 后用 `CreateNeteaseWindow(levelId).RegisterSettingInst(modNamespace, modName, iconPath)` 注册。每个模组使用唯一的命名空间和脚本目录名。进入新世界时重新注册即可。开发时可以直接用命名空间，不需要先上架。接口说明见[网易通用设置规范](https://mc.163.com/dev/mcmanual/mc-dev/mcguide/9-规范开发/8-通用设置规范.html)。

打开设置页后，可用 `mcdk call jsonui_debugger --args '{"cmd":"/overview --screen=top"}'` 查看控件树入口。Mac 端可验证控件、回调、保存和回显。手机版大厅的 CCUI 布局和平台作品信息仍需在手机测试客户端核对。

## 和 Windows 的区别

| 事项 | macOS |
| --- | --- |
| 结束游戏 | `mcdk stop`、关掉终端时，游戏先保存存档再退出。在暂停菜单里「保存并退出」也会结束游戏，没有主菜单可回；联机的主机退出后，访客跟着结束 |
| 存档 | PC 上存的存档和地图可以直接拿来用，第一次打开时转成安卓引擎的格式 |
| 网络 | 游戏只能访问这台 Mac，不能登录网易账号 |
| 断点调试 | 用法相同。停在断点时整个游戏暂停；局部变量只能看，不能改 |
| 不起作用的配置 | `log_protocol`、`pack_link_mode`、`netease_config` 里的 `chat_extension`；`auto_join_game: false`，因为主菜单要登录 |
| 性能分析 | 引擎里没有 yappi，`python.cpu` 不可用，用 `native.cpu` 代替，模组的每个 Python 函数也在里面 |
| 画质 | 第一次启动用引擎的「高清」档，之后在游戏的视频设置里调，改动会保留；新建的 Lane 复制当时的设置。没有「灵动视效」 |
| 帧率 | 正在玩的窗口不限，标题上有当前帧率。切到别的窗口后和屏幕刷新率一样，后台启动的 30 帧。怕发热时用菜单「窗口 → 限制帧率」（⌘L）。要看手机上掉帧时的表现，在 `.mcdev.json` 里写 `"macos_frame_rate": 20`，后台启动的也按它 |
| 引擎 | 是安卓版，个别界面和 PC 不同，Python 里没有 `time.clock`。因此报的错，手机上也一样会报 |

长时间无人值守时用 `caffeinate -i` 防止 Mac 睡眠，屏幕可以关。

## 构建

需要 Xcode 命令行工具、cmake 3.24 以上、ninja 和 python3：

```bash
git submodule update --init
python3 mods/generate.py
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

`build/tools/mcdk` 里就是完整的 mcdk。启动游戏的 `McdkRuntime.app` 一起构建，它怎样在 Mac 上运行安卓引擎见 [macos-runtime](../components/macos-runtime/README.md)。跑测试加 `-DMC_DEV_TOOL_BUILD_TEST=ON`，然后 `ctest --test-dir build`。

导入游戏后，可用 `python3 tests/macos_settings_test.py build/tools/mcdk/mcdk` 验证通用设置。末尾可加游戏版本号。测试在独立的后台会话里加载两个临时模组，检查同名控件能否独立工作，以及重进存档后能否读回设置。
