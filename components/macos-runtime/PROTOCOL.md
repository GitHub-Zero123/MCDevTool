# 控制通道

`data/python-control.json` 写着 socket 的路径和进程号。每行一个 JSON 对象，双向都是：

```text
-> {"id":1,"method":"input","params":{"op":"state"}}
<- {"id":1,"result":{...}}
```

等到回答之前不要关掉自己的写端。业务上的失败放在 `result` 里：`{"state":"failed","code":"…","message":"…"}`；不认识的方法和写错的行回答 `{"id":1,"error":{"code":…,"message":"…"}}`。socket 所在的目录只有本人能进，因为能连上的人可以在游戏里执行代码。

## status：游戏进行到哪里了

```text
-> {}
<- {"protocol":1,"pid":4321,"runtime_id":"…","python_ready":true,"scripts_ready":true,"running":false,"queued":0,
    "stopping":false,"screenshot_protocol":1,"input_protocol":1,"window_protocol":1}
```

`python_ready` 之后可以执行 Python，`scripts_ready` 之后引擎的脚本也装好了。`runtime_id` 每次启动都不同。`stopping` 之后不再接受新的请求。

## submit：执行 Python

```text
-> submit {"request_id":"a1","command":{"module_name":"gui","func_name":"get_top_screen","args":[],"use_instance":false}}
<- {"request_id":"a1","state":"queued","side":"client"}
-> result {"request_id":"a1"}
<- {"request_id":"a1","state":"completed","side":"client","value":"hud_screen"}
```

| 参数 | 默认 | 含义 |
| --- | --- | --- |
| `readiness` | `"python"` | 等到什么时候才执行，或者 `"scripts"` |
| `queue_timeout_ms` | 30000 | 多久还没有开始就算失败，1 到 300000 |
| `condition` | 无 | 也是一个 command，每 0.1 秒问一次，返回 `true` 之后才执行 |

同一时刻只有一个在执行，先来的先执行；在等条件的不挡着后面的。同样的编号和内容是同一个请求，编号相同而内容不同是错误。最多留 128 个，放不下时先忘掉已经结束的。

- `result` 查看，`state` 是 `queued`、`running`、`completed`（带 `value`）、`failed`（带 `error`）、`cancelled` 之一。
- `cancel` 撤回还没开始的，已经开始的不受影响。
- `release` 取走结束了的，之后编号可以再用。

启动时用 `--command` 给出的命令也这样执行，前一条完成才轮到后一条，有一条不成功（包括返回 `false` 或 `-1`）就到此为止。里面可以多写两个键：`readiness`（默认 `"scripts"`）和 `wait_for`（一个 Python 表达式，成立之后才执行）。

## reload_ui：重新读取界面定义

```text
-> {}
<- {"state":"completed"}
```

和 PC 版按 Ctrl+R 一样，让引擎重新读取资源包里的界面定义，大约 0.2 秒。读完才回答，这时开着的界面已经换成新的，以前打开过的下次打开也是新的。几个请求一个接一个地做。

| `code` | 原因 |
| --- | --- |
| `engine_not_ready` | 引擎还在启动 |
| `unsupported_engine` | 没有在这个版本的引擎里找到要用的函数，见日志 |
| `reload_timeout` | 10 秒还没有读完 |
| `busy` | 等着的已经有 4 个 |
| `session_stopping` | 游戏正在退出 |

## screenshot：截图

```text
-> {"op":"capture","request_id":"<32 位十六进制数>"}
<- {"protocol":1,"request_id":"…","state":"queued"}
-> {"op":"poll","request_id":"…"}
<- {"protocol":1,"request_id":"…","state":"completed","width":1440,"height":960,"source_time_ns":…}
```

画面在 socket 旁边的 `screenshot-<编号>.rgba` 里：RGBA，最下面一行在前，没有文件头。窗口最小化、被挡住或者屏幕睡着时一样能截。用完后 `{"op":"release"}` 删掉文件，30 秒后也会自己删掉。一次只截一张，别人正在截时是 `busy`；5 秒没有新画面是 `capture_timeout`。

## input：键盘、鼠标、触摸

事件走处理真实输入的同一批函数，但系统完全不知情：不动用户的光标，不需要辅助功能权限，窗口在后台、被挡住或者同时开着几个游戏都一样。

坐标是游戏画面的像素，左上角为原点，和 `screenshot` 的图一致。

### 查询状态

```text
-> {"op":"state"}
<- {"protocol":1,"width":1440,"height":960,"scale":2.0,"foreground":false,"minimized":false,
    "pointer_locked":true,"text_field":false,"mode":"mouse","pointer":{"x":720.0,"y":480.0},
    "held":{"keys":[],"buttons":[],"touches":[]},"queued":0,"passes":3853,"frames":3818,"age_ms":6}
```

| 字段 | 含义 |
| --- | --- |
| `pointer_locked` | 游戏锁定了指针：在世界里，只认相对移动。为真时用 `look`，为假时用坐标 |
| `text_field` | 有文本框正在接收文字 |
| `mode` | 最近的输入是 `mouse` 还是 `touch`。按过 Option 或 F11，鼠标被当作手指时也是 `touch` |
| `held` | 通道按住还没松开的东西 |
| `passes` `frames` | 主线程送事件的次数、画完的帧数，取两次相减就是速率 |
| `age_ms` | 距离主线程上一次送事件的毫秒数。很大说明游戏正忙，例如在加载世界 |

### 发送事件

```text
-> {"op":"send","events":[
     {"t":"move","x":729,"y":677},
     {"t":"button","button":1,"down":true},
     {"t":"wait","ms":50},
     {"t":"button","button":1,"down":false}]}
<- {"protocol":1,"state":"completed","delivered":4,"elapsed_ms":84,"held":{"keys":[],"buttons":[],"touches":[]}}
```

| 事件 | 字段 | 说明 |
| --- | --- | --- |
| `move` | `x` `y` | 移动指针 |
| `button` | `button` `down` `x`? `y`? | 1 左键，2 右键，3 中键。给了坐标会先移过去，下一帧再按。世界里挖掘、攻击不要给坐标 |
| `look` | `dx` `dy` | 转动视角，相当于鼠标移动这么多像素。角度和灵敏度成正比，默认灵敏度下 100 像素约 23° |
| `wheel` | `dy` `dx`? `x`? `y`? | 滚轮格数，向上为正。引擎每个事件只认一格，所以多格会拆开发送，不足一格按一格算 |
| `key` | `code` `down` `mods`? | Windows 键码，右侧的修饰键加 256。`mods`：1 Shift，2 Ctrl，4 Command，8 Option；不写就按通道当前按住的修饰键算。文本框开着时按美式键盘打出字符，退格、方向键和复制粘贴也归它 |
| `text` | `s` | 输入 UTF-8 文字，包括中文。`\n` 是回车，`\b` 是退格 |
| `touch` | `id` `phase` `x` `y` | `phase` 为 `start`、`move`、`end`，`id` 从 0 到 9 |
| `wait` | `ms` | 在批次中间停一会儿，按住 W 一秒就靠它 |

投递方式：

- 按顺序，每帧最多一个。最后一个投递后再等一帧才回答，这时游戏已经收到。触摸按下之后至少过三帧才抬起，太短的游戏会漏掉。
- 游戏对前一个事件的反应要晚几帧：按键打开界面，界面放开指针，文本框得到焦点。所以坐标类事件会等指针放开，`look` 会等指针锁定，`text` 会等文本框，最多等 `settle_ms`（默认 1000）。`[按 T，输入文字，按回车]` 可以放在同一批里。
- 聊天框这类界面打开后并没有焦点，要等第一个字符。`text` 会替你处理。这时移动指针或者滚动，游戏就不等了，要先点聊天框。别的文本框也先点一下。
- 触摸之后，游戏停在触摸界面上，见到鼠标才换回来。批次里按键之后有 `text` 时，会先换回键鼠再按，因为触摸时按 T 打开的聊天框不接键盘。
- 批次在运行，或者通道按着鼠标键或手指时，用户自己的鼠标移动和滚轮不会进入游戏。窗口没有焦点时始终如此。

可选参数：

| 参数 | 默认 | 含义 |
| --- | --- | --- |
| `settle_ms` | 1000 | 等游戏准备好的上限，0 到 10000 |
| `timeout_ms` | 5000 | 主线程多久不动就放弃，100 到 60000 |
| `hold` | `"lease"` | 批次结束后仍按着的东西归谁。`lease`：在 `hold_ms` 内没有任何 `input` 请求就松开。`connection`：这条连接断开时松开 |
| `hold_ms` | 60000 | 100 到 600000 |

长期连着的客户端适合用 `"hold":"connection"`，自己崩溃了也不会留下按住的键。每次新建连接的脚本用默认的 `lease`。

失败时的回答：

```text
<- {"protocol":1,"state":"failed","code":"pointer_locked","message":"…","delivered":1,"index":1,
    "released":{"keys":[87],"buttons":[],"touches":[]}}
```

`delivered` 是已经投递的个数，`index` 是出错的那个。失败的批次按下的东西会全部松开，后面的事件不会再送出。

| `code` | 原因 |
| --- | --- |
| `invalid_request` | 请求写错了，`message` 指出字段，`index` 指出是第几个事件。什么都没有投递 |
| `pointer_locked` | 指针被游戏锁定，却给了坐标 |
| `pointer_not_locked` | 有界面开着，不能用 `look` |
| `no_text_field` | 没有文本框在接收文字 |
| `out_of_frame` | 坐标在画面外 |
| `touch_state` | 这个手指没有按下就移动或抬起，或者重复按下 |
| `window_thread_timeout` | 主线程太久没有响应 |
| `busy` | 排队的批次超过 16 个，或者一直没轮到 |
| `cancelled` | 被 `release_all` 取消，或者连接断开 |
| `window_not_ready` | 窗口还没建好 |
| `session_stopping` | 游戏正在退出 |

上限：每批 256 个事件，每段文字 4096 字节，单次等待 10 秒，一批里的等待合计 60 秒，滚轮 100 格。

### 全部松开

```text
-> {"op":"release_all"}
<- {"protocol":1,"state":"completed","released":{"keys":[83],"buttons":[1],"touches":[]},"cancelled":1}
```

取消所有批次并松开通道按着的一切。

## window：窗口

```text
-> {"op":"state"}
<- {"protocol":1,"x":375,"y":118,"width":720,"height":480,"title_bar":32,"scale":2.0,
    "foreground":false,"minimized":false,"topmost":false,"fullscreen":false,"background":true,
    "display":{"x":0,"y":33,"width":1470,"height":849}}
-> {"op":"set","width":960,"height":540,"x":0,"y":33,"topmost":true,"title":"会话 a"}
<- （同上，生效之后的值）
```

单位都是点，原点在主显示器左上角。`x` `y` 是窗口外框的左上角，`width` `height` 是内容区，不含标题栏。`display` 是窗口所在显示器的可用区域，没有显示器时为 `null`。

`set` 可以带 `width` `height` `x` `y` `topmost` `minimized` `title`（标题，后面照样跟着帧率）`activate` 里的任意几个，还有外观：`decorated`（标题栏）、`title_bar_color`（`[红,绿,蓝]`，0 到 255）、`opacity`（0 到 1）、`dock_icon`（程序坞图标）。系统可能调整数值，例如不让标题栏钻到菜单栏下面，所以以返回的为准。只有 `"activate":true` 会让窗口得到焦点，其余都不会，后台模式下也是如此。全屏时改大小和位置是 `fullscreen` 错误。
