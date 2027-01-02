# MCDK CLI

## 定位

CLI 只服务一件事：让 Agent 和脚本可控地驱动游戏。项目脚手架、环境查看、插件管理都不属于它的范围，此前的 `create`、`envinfo`、`plugin` 命令已经移除，插件声明直接手写进 `.mcdev.json`。

两种入口互不影响：

| 用法 | 面向 | 行为 |
| --- | --- | --- |
| `mcdk` | 编辑器任务、手动使用 | 交互式启动：缺配置时创建，路径失效时询问并写回 |
| `mcdk <命令>` | Agent、脚本、CI | 不询问、不改配置文件，用退出码报告结果 |

不带参数的 `mcdk` 与之前完全一致：链接全局包目录、不写会话文件（从 VS Code 插件启动时会写，见下文）、不绑定游戏进程，游戏退出后返回 0。CLI 始终编译，没有开关。

## 典型流程

启动一次，之后反复修改、重载、检查，整轮工作结束再停：

```bash
mcdk run --session a --detach --reuse         # 启动；已在运行且配置相同就直接复用
mcdk wait --session a                         # 等到进入存档
mcdk logs --session a                         # 看最新日志，末行给出游标 [logs] next=N
# 修改脚本
mcdk call reload_scripts --session a          # 同步重载改过的 py，返回重载与失败的模块
mcdk logs --session a --since N --errors      # 只看上次之后的新错误
mcdk call execute_code --session a --args '{"code":"..."}'
# ……重复
mcdk stop --session a
```

每个小测试都重启游戏既慢，又会丢掉排查问题需要的现场。

多开时用不同的会话名即可，每个会话有自己的包、存档和 MCP 端口：

```bash
mcdk run --session a --detach
mcdk run --session b --detach --config tests/另一份配置.json
```

macOS 上第二个会话加 `--join a` 就进入 a 的存档，两个客户端联机。几个工程或几个窗口同时开的做法见 [macos.md](macos.md)。

从 VS Code 插件启动的游戏也是会话，名字是 `default`，同时开第二个时是 `default-2`。所以人在编辑器里开着的游戏，Agent 可以直接接着操作，不必另开一个：

```bash
mcdk ps                                     # 工程里正在运行的会话，包括从编辑器启动的
mcdk call execute_code --session default --args '{"code":"..."}'
```

- **不会被顺手关掉：** 有人可能正在玩，所以 `mcdk stop --all` 会跳过它，不写名字的 `mcdk stop` 也会拒绝。确定要结束它时写明 `mcdk stop --session default`。
- **端口：** 命令行经 MCP 操作游戏。`.mcdev.json` 没有启用 `mcp_server_config` 时，mcdk 自己打开一个，只监听 `127.0.0.1`、端口空闲的那种，AI 客户端看不到它；启用了但端口被别的程序占着时，改用空闲端口并提示。

## 查看用法

```bash
mcdk --help
mcdk help run
mcdk help execute_code
mcdk help lane remove
```

工具说明由工具定义直接生成，内置工具和项目插件在 `plugin.json` 中声明的工具都会列出。新增或修改工具后，帮助内容自动更新，不需要另外维护。

插件只能实现 `plugin.json` 里声明过的工具，所以 CLI 不启动游戏也能知道全部插件工具。工具列表按 `<project>/.mcdev.json` 读取；会话如果用 `--config` 或 `--set` 换了插件，`call` 和 `help <工具>` 在工程配置里找不到该工具时，会改问运行中的会话实际发布了哪些工具。

## `mcdk run`

```bash
mcdk run [--project DIR] [--config FILE] [--set KEY=VALUE]... [--session NAME] [--lane LEVEL] [--lane-root DIR]
         [--detach] [--reuse] [--background] [--window-size WxH] [--window-position X,Y] [--join NAME]
```

| 参数 | 说明 |
| --- | --- |
| `--project` | 项目目录。配置里的相对路径、插件路径、`.mcdev/` 都以它为基准，默认当前目录 |
| `--config` | 要读取的配置文件，默认 `<project>/.mcdev.json`。相对路径相对调用者所在目录 |
| `--set` | 覆写配置项，可重复，按出现顺序生效 |
| `--session` | 隔离会话名，只能包含字母、数字、`_` 和 `-`。不指定时会话名为 `default`，且不隔离 |
| `--lane` | Lane 级别：`addons`、`worlds`（默认）、`full`，需要 `--session` |
| `--lane-root` | Lane 目录，默认 `<project>/.mcdev/lanes/<会话名>`；工程目录本身就是包时见 [lane.md](lane.md) |
| `--detach` | mcdk 转入后台：游戏进程创建后打印会话信息并返回。输出写入 `.mcdev/sessions/<名称>.log`，超过 8 MB 时改名为 `.log.1` 再开新文件，最多保留两份 |
| `--reuse` | 同名会话已在运行，且配置文件内容与 `--set`、`--lane`、`--lane-root`、`--background` 都相同时，直接打印它的会话信息并返回 0；有任何不同返回 3。会话不在运行时照常启动 |
| `--background` | 后台模式，见下文。和 `--detach` 无关：`--detach` 指 mcdk 进程不占终端，`--background` 指游戏窗口不打扰用户 |
| `--window-size` | 窗口画面的大小，单位是像素，如 `1280x720`。和配置里的 `window_style.fixed_size` 相同 |
| `--window-position` | 窗口左上角的位置，单位是像素，如 `0,40`。和配置里的 `window_style.fixed_position` 相同。macOS 上不写时自动避开别的游戏窗口，见 [macos.md](macos.md#同时开几个游戏) |
| `--join` | 仅 macOS，需要 `--session`。不开自己的存档，加入另一个会话的，两个客户端联机。`default` 指不带 `--session` 启动的那个游戏 |
| `--hot-reload` | 保存文件就自动热更新（不等窗口焦点）。默认关闭，见下文“重载” |

`--config` 只决定读哪个文件，不改变相对路径的基准。这样放在别处的测试配置里，`"./"` 仍然指项目目录。配置文件不存在时直接失败，不会创建。

路径支持中文。配置文件只由 mcdk 读取，不会传给游戏。

### `--set`

键用 `.` 进入嵌套对象，缺失的层级会自动创建。值能解析成 JSON 就按 JSON，否则按字符串：

```bash
mcdk run --set reset_world=true
mcdk run --set world_name=冒烟测试
mcdk run --set mcp_server_config.server_port=19140
mcdk run --set included_mod_dirs='["./","D:/共用模组"]'
```

值是数字形式但需要字符串时，写成 JSON 字符串：`--set 'world_name="123"'`。

### 隔离会话

`--session NAME` 在配置之上做这几件事：

- 在 [Lane](lane.md) 里运行：游戏的数据根目录指向这个会话自己的目录，按 `--lane` 级别决定独享包目录、存档还是整个数据目录。
- 包只链接到 Lane 的包目录，存档里不放任何联接，配置里的 `pack_link_mode` 不生效。
- `addons` 级别的存档与真实目录共享，存档的文件夹名和游戏里的显示名都加上 `__NAME`，在存档列表里能认出是哪个会话的；`mcdk lane remove` 时一并删除这个存档。`worlds`、`full` 级别沿用原名。
- 启用 MCP，并分配一个空闲端口。用 `--set mcp_server_config.server_port=...` 可以指定端口。
- `mc_input` 默认使用后台投递。

隔离会话之间互不影响，同 UUID 的包也能并存，比如同一项目的两个 worktree。无参 `mcdk` 和不带 `--session` 的 `run` 仍使用真实的全局包目录，影响不到隔离会话。机制、目录布局和删除方式见 [lane.md](lane.md)。

选择级别：

| 级别 | 适合 | 代价 |
| --- | --- | --- |
| `worlds`（默认，推荐） | 大多数自动化测试：存档、日志互不冲突，删除 Lane 不留残留 | 设置目录与真实数据共享，游戏里改的设置会写回真实设置 |
| `full` | 测试会改设置，或要求完全干净、可复现 | 从默认设置开始，每个 Lane 都要单独初始化 |
| `addons` | 测试必须用到已有的真实存档 | 存档建在真实目录；存档列表就是真实存档，不要在游戏里删存档 |

### 与无参启动的差异

- **游戏路径：** 配置中的路径无效时使用已发现的最新版本，只影响本次，不写回。
- **MCP：** 已启用但端口监听失败时中止启动，游戏不会运行。无参启动只打印红色警告并继续，因为联机调试的子进程实例可能与主实例共用配置。
- **进程绑定：** mcdk 退出时游戏随之结束。无参启动不绑定，关掉 mcdk 不影响游戏。
- **输出：** stdout 不缓冲，管道另一端能实时读到日志；不打印启动 Logo。
- **热更新：** 自动热更新默认关闭，配置里的 `auto_hot_reload_*` 不生效，改完代码用 `reload_scripts`。加 `--hot-reload` 才自动重载，而且不等游戏窗口回到前台。无参启动仍按配置，在窗口回到前台时触发。
- **`--set` 校验：** 顶层键既不是 mcdk 认识的配置项、也不在配置文件里时报用法错误，并给出最接近的键名。
- **MCP 请求日志：** 会话里只输出 warning 以上，每次工具调用不再打印几行请求记录。

## `pack_link_mode`

配置项，决定 Addon 链接到哪里：

| 取值 | 位置 | 说明 |
| --- | --- | --- |
| `global`（默认） | `games/com.netease/behavior_packs`、`resource_packs` | 与之前的行为一致。每次启动先清空这两个目录，同时只适合运行一个普通实例 |
| `world` | 存档内的 `behavior_packs`、`resource_packs` | 不碰全局目录。链接保留在存档里，记录在 `.mcdk_pack_links.json`，下次启动时重建 |

联机调试的子进程模式不做任何链接，依赖主实例的全局包，所以主实例要保持 `global`。隔离会话不使用这个配置项，见上文。

**警告：不要在游戏界面里删除 `world` 模式的存档。** 这类存档里始终有指向源码的目录联接，实测游戏删除存档时会顺着联接把源码一起删掉。需要重建存档时用 `reset_world`，mcdk 只会摘掉链接。需要隔离时请改用 Lane，它不在存档里放联接。

## 会话命令

会话的生命周期类似容器，由调用方（通常是 AI）管理：`run` 创建或沿用 Lane 并启动，`stop` 只结束进程，Lane 和存档留着供下次同名 `run` 使用；`lane remove` 删除 Lane 及其数据，`ps --prune` 清理已结束会话的记录。mcdk 不会自动删除任何数据。

这些命令的 stdout 都是 JSON。不带 `--session` 时，运行中的会话恰好只有一个才能省略。

| 命令 | 说明 |
| --- | --- |
| `mcdk ps [--all] [--prune]` | 列出本项目运行中的会话。`--all` 连已结束的一起列出，`--prune` 删除已结束会话的记录和日志；Lane 还在的会话保留记录，先 `lane remove` |
| `mcdk games` | 列出本机安装的 modpc 版本（新版本在前），并标出工程配置用的是哪个。macOS 上用 `mcdk games install <APK>` 导入，见 [macos.md](macos.md) |
| `mcdk wait [--state ready\|exited] [--after N] [--timeout 秒]` | 等待进入存档或退出。默认等 `ready`，超时 120 秒。会话还没启动时会继续等。`--after N` 等到 `readyCount` 大于 N，用于重载存档后确认已重新进入 |
| `mcdk logs [--since N] [--limit N] [--grep TEXT] [--regex RE] [-i] [--errors] [--json] [--wait-for RE --timeout 秒]` | 按游标读取日志，见下文“日志” |
| `mcdk call <工具> [--args JSON] [--args-file FILE] [--output FILE] [--image FILE] [--timeout 秒]` | 调用工具。`--output` 把完整结果 JSON 写入文件；`--image` 把结果里的图片解码存成文件（如截图存成 .jpg），stdout 里的图片数据换成文件路径。工具返回错误时，原因同时写到 stderr |
| `mcdk stop [--all] [--timeout 秒]` | 结束游戏并等 mcdk 退出。返回后端口已释放，可以马上重开同名会话。`--all` 结束本项目的全部会话，从编辑器启动的除外 |
| `mcdk lane remove --session NAME [--lane-root DIR]` | 删除会话的 Lane 目录，并摘掉空闲的入口槽位。遇到联接只摘链接，不会删到真实游戏数据。`addons` 会话建在真实存档目录里的 `<存档>__NAME` 也一并删除，只删这一个。会话仍在运行时拒绝 |

Windows 上 `stop` 直接结束游戏进程，不走正常保存流程，原因见下文的“退出码”。macOS 上游戏先保存存档再退出；超时没有退出时再执行一次，就会强制结束。

会话状态：

| 状态 | 含义 |
| --- | --- |
| `process_started` | 正在启动，还没进入存档。`gamePid` 是 0 时游戏进程还没创建 |
| `game_ready` | 已进入存档，工具可用 |
| `game_unavailable` | 不在存档内，或没有包含调试 MOD |
| `exited` | 已退出，`exitCode` 为游戏退出码，`stopped` 表示由 `mcdk stop` 结束 |
| `lost` | mcdk 进程已不在，但记录没有写完 |

会话信息里的 `readyCount` 是进入存档的次数，每次重载存档后重新进入加一。

`call`、`logs` 用完即关闭自己的 MCP 会话，不会在服务端留下等闲置超时才回收的会话。

## 日志

长时间运行时日志很大，不要每次取回全部。mcdk 给每行日志编一个递增序号，`logs` 和 MCP 工具 `read_logs` 都按序号增量读取：

```bash
mcdk logs --session a                          # 最新 50 行，末行 [logs] next=1203
mcdk logs --session a --since 1203             # 只看 1203 之后新增的行
mcdk logs --session a --since 1203 --errors    # 只看 stderr，它有自己的游标
mcdk logs --session a --grep "[MyMod]" -i      # 过滤，--regex 用 ECMAScript 正则
mcdk logs --session a --json                   # {lines:[{seq,text}], next, skipped, more}
```

- 末行的 `next` 是下一次的 `--since`。`more` 表示达到了 `--limit`，用新游标继续读。
- 内存里约保留最近 1000 行，`reload_game` 会清空。`skipped=K` 说明游标之后有 K 行没来得及读就被丢弃了，完整输出在会话日志文件里。
- 序号在清空后继续递增，旧游标仍然有效。游标比当前序号还大时（来自上一次运行），从头读。

`--wait-for <正则>` 阻塞到出现匹配的行，输出匹配行后返回 0，超时返回 6，会话结束返回 5。不给 `--since` 时只看命令开始之后的行；如果触发动作在先，先记下动作之前的游标再传给 `--since`，否则可能漏掉。

## 重载

| 方式 | 适用 |
| --- | --- |
| `mcdk call reload_scripts` | 改了 Python 脚本。同步执行，返回重载了哪些模块、哪些失败及其 traceback，失败时退出码 7 |
| `mcdk call reload_game` | 改了 JSON、贴图等资源（加 `reload_addons`），或一次改了很多 Python 模块 |

`mcdk run` 默认关闭自动热更新：保存文件不会触发重载，代码何时生效由 `reload_scripts` 决定。否则同一工程的多个会话会被一次保存一起带动，接着调用的 `reload_scripts` 还会把模块再执行一遍。确实需要保存即生效时，启动时加 `--hot-reload`。

`reload_scripts` 只重载游戏已经导入过的模块，按修改时间判断，不依赖窗口焦点。模块是逐个替换的：一次改了很多文件（改名的函数、挪动的类、模块之间的导入关系）时，先重载的模块可能读到后者的旧版本而报错，代码本身并没有问题。这时应当重载存档，而不是往代码里加 `getattr`、`try` 之类的兜底让热更新通过，这些代码会掩盖真正的错误，测试结束后也留在代码里。

重载存档后，玩家会离开并重新进入存档。用 `readyCount` 确认已经重新进入：

```bash
mcdk ps                                       # 记下 readyCount，例如 3
mcdk call reload_game --session a
mcdk wait --session a --after 3
```

## 后台模式

`--background` 面向自动化期间仍要用电脑的人：

- 游戏窗口以不激活的方式显示，出现后放到所有窗口之下。截图不受遮挡影响。
- 启动期间和每次进出存档后的 20 秒内，如果游戏自己把窗口切到前台，mcdk 把它放回底层，并把前台还给原来的窗口。用户刚有键鼠输入时视为主动切换，不干预。
- `mc_input` 只允许 `delivery=post`，传 `sendinput` 返回错误。转视角用 `turn` 步骤，macOS 上也可以用 `look`。
- 配置里的 `always_on_top` 不生效。

## 游戏命令与世界状态

```bash
mcdk call mc_command --session a --args '{"op":"/run","args":{"commands":["/time set day","/testfor @e[type=pig]"]}}'
mcdk call mc_world --session a --args '{"op":"/state"}'
mcdk call mc_world --session a --args '{"op":"/set","args":{"time":"noon","weather":"rain","rules":{"keep_inventory":true},"player":{"position":[0,-60,0]}}}'
```

- **`mc_command`** 执行游戏命令，`data.results` 每条命令一项 `{command, ok, output}`，`output` 是游戏自己的反馈文字。有命令失败时工具本身仍算成功，按失败条数 `data.failed` 判断。引擎对大多数失败的命令不给说明，这时附上该命令的语法 `usage`，或 `unknown_command: true`。
- **`mc_world`** 的 `/state` 读取玩家、时间、天气、难度、游戏规则、种子和出生点；`/set` 写入后读回，没有生效的值列在 `data.not_applied`，空数组表示全部生效。

两个工具都只用游戏内的 Python 接口，后台运行的游戏也能用。全部参数见 `{"op":"/help"}`。

## 脚本化

需要多步、重复或要判断中间结果的测试，可以写 Python、PowerShell 等脚本串起 mcdk 命令：

- 每个命令都阻塞到完成或超时，用退出码判断结果，不要解析提示文字。
- 会话信息、`call` 的结果、`logs --json` 都是 JSON。
- 每一步都设超时：`wait --timeout`、`logs --wait-for ... --timeout`、`call --timeout`。
- 脚本放在工程目录里，便于复用和审阅。

```python
import json, subprocess

def mcdk(*args):
    r = subprocess.run(["mcdk", *args], capture_output=True, text=True, encoding="utf-8", timeout=300)
    return r.returncode, r.stdout

mcdk("run", "--session", "t", "--detach", "--reuse")
assert mcdk("wait", "--session", "t", "--timeout", "180")[0] == 0
cursor = json.loads(mcdk("logs", "--session", "t", "--limit", "1", "--json")[1])["next"]
mcdk("call", "execute_code", "--session", "t", "--args", json.dumps({"code": "import myTests; myTests.run()"}))
code, out = mcdk("logs", "--session", "t", "--since", str(cursor), "--wait-for", r"\[TEST\] (PASS|FAIL)", "--timeout", "30")
assert code == 0 and "[TEST] PASS" in out
```

## 退出码

| 退出码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 2 | 用法错误：命令、参数、`--set` 的键、工具名或工具的顶层参数名写错 |
| 3 | 配置错误，或找不到可用的会话 |
| 4 | 启动失败：MCP 端口被占用、进程创建失败、被插件否决 |
| 5 | 游戏不是由 `mcdk stop` 结束的，原始退出码打印到 stderr |
| 6 | 等待超时 |
| 7 | 工具调用返回错误，包括工具自己校验参数失败（如 `mc_input` 的步骤字段写错），原因同时写到 stderr |

用法错误时，stderr 先写出错之处，再写应该查看的帮助：

```text
[ERROR] 工具 execute_code 没有这些参数：cod（是不是 code）。可用参数：code、is_client、direct_return
用法见 mcdk help execute_code
```

`call` 在连接游戏之前按工具定义检查工具名、参数名和必需参数，写错的参数不会被静默忽略，也不需要游戏在运行。

退出码 5 不一定代表崩溃。实测关闭游戏窗口时，游戏本身就会以 `0xC0000005` 或 `0xC0000409` 退出，所以外部无法区分“窗口被关闭”和“真的崩溃”。自动化流程应当用 `mcdk stop` 结束游戏，这样 `run` 返回 0；只要看到 5，就说明游戏在预期之外退出了。

## 后台输入

**macOS：** 输入由 mcdk 的运行时直接送进游戏，任何时候都不抢前台、不动真实鼠标，也没有下面的限制，`look`、`drag` 在后台同样可用。以下只适用于 Windows。

`mc_input` 有两种投递方式，用 `delivery` 选择：

| 取值 | 行为 | 默认用于 |
| --- | --- | --- |
| `sendinput` | 系统输入。抢前台、移动真实鼠标，同一时间只能操作一个窗口 | 无参启动、不带 `--session` 的 `run` |
| `post` | 把消息投递到游戏窗口。不抢前台、不动鼠标，多个实例可以同时操作 | 隔离会话 |

```bash
mcdk call mc_input --session a --args '{"op":"/key","args":{"keys":"w","hold_ms":1500}}'
mcdk call mc_input --session a --args '{"op":"/click","args":{"at":[0.24,0.56],"delivery":"post"}}'
```

`post` 模式的限制：

- **视角：** 游戏用原始鼠标输入转视角，消息投递不进去，`look` 会直接报错。改用 `turn` 步骤，按角度转动，经游戏接口设置，不需要窗口焦点：

  ```bash
  mcdk call mc_input --session a --args '{"op":"/turn","args":{"yaw":90,"pitch":-20}}'
  ```

  `yaw` 正数向右，`pitch` 正数向下，`absolute: true` 时直接设为该朝向。刚进入存档的几秒内玩家还在出生点定位，游戏会重算视角，转动可能被覆盖。
- **窗口状态：** 窗口不能最小化，否则按键无效，截图也是旧画面。
- **触屏布局：** 窗口失焦时投递鼠标事件，游戏可能切到触屏布局，界面点击不受影响，但看到的 UI 和键鼠模式不同。
- **拖拽：** `drag` 在失焦时不可靠，实测物品没有按预期移动。搬运物品请用两次 `click`：先点物品，再点目标格。
- **修饰键：** `focus`、`ime`、`restore_cursor` 在这个模式下不生效。

## 与 MCP 的关系

CLI 不替代 MCP，两者共用同一份工具定义和同一个服务。MCP 面向已连接的 Agent；CLI 还负责 MCP 做不到的部分：启动、等待、结束，以及在多个实例之间选择目标。

## 已知限制

- `mc_input` 的后台投递限制见上文“后台输入”。
- 后台模式下，游戏窗口刚创建时可能短暂抢到前台（实测约 100 毫秒）后被交还；这段时间里的按键会进入游戏。之后进出存档未再观察到。
- `addons`、`worlds` 级别的 Lane 仍与真实目录共享游戏设置（`addons` 还共享日志）；需要完全独立请用 `full`。
- 不带 `--session` 的 `run` 不要同时运行多个：全局包清理发生在 MCP 端口检查之前。
- Lane 不会自动删除，用 `mcdk lane remove` 清理；已结束会话的记录用 `mcdk ps --prune` 清理。
- 各会话的游戏窗口标题相同，按窗口区分会话请看 `mcdk ps` 里的 `gamePid`。
- Windows 上 Lane 依赖 `mcdev-lane-shim.dll`，只有 CMake 会构建它；缺少时隔离会话拒绝启动。
