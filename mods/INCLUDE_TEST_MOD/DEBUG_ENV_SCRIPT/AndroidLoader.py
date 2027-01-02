# -*- coding: utf-8 -*-
"""在安卓引擎里加载源码形式的模组，只在 macOS 上使用。

安卓引擎只认打包过的脚本。mcdk 在打开存档之前执行这个文件，并给出
ROOTS = {引擎看到的行为包目录: 工程里的源目录}、START = 打开存档的表达式、
HOST = 要加入的主机（HostJoin 的参数），自己开存档时是 None。
表现尽量和 Windows 一致：

- __file__ 是点分模块名，xupdate 和 reload_scripts 靠它找源文件；
- 代码位置是工程里的真实路径，报错和断点直接指向正在编辑的文件；
- 模块名区分大小写。Mac 的磁盘默认不区分，Collections.py 会被当成标准库的 collections；
- 模组的函数照样出现在 Tracy 性能分析里；
- 补上安卓引擎缺少的 restart_local_game（重载存档）；
- 玩家离开存档后结束游戏；
- 模组的通用设置使用引擎自带的 JSON UI，按开发命名空间分页；
- 模组的界面里鼠标还是鼠标，滚轮和悬停都有；
- 不召出官方的“我的伙伴”。
"""
import errno
import imp
import json
import os
import socket
import sys
import time


DEBUG_MOD = "DEBUG_ENV_SCRIPT"  # 不登记给 Tracy：它有个线程一直等在 socket 上，会排在结果的最前面


def _text(value):
    return value.encode("utf-8") if isinstance(value, unicode) else value


def _say(text):
    # 这时调试模组还没接管输出，引擎的 print 不会到 mcdk，直接写标准输出。
    sys.__stdout__.write("[Python] [MCDK] " + text + "\n")
    sys.__stdout__.flush()


_roots = dict((_text(seen).rstrip("/"), _text(source).rstrip("/")) for seen, source in ROOTS.items())
_folders = {}


def _names(folder):
    # 目录内容变了，修改时间就会变；没变时用上次的结果。
    # 不存在，或者不是目录时是空的：Lane 在工程里，引擎的脚本包 vanilla.mcp 看上去也像工程的一部分。
    try:
        changed = os.stat(folder).st_mtime
        known = _folders.get(folder)
        if known is None or known[0] != changed:
            known = _folders[folder] = (changed, frozenset(os.listdir(folder)))
    except OSError:
        return ()
    return known[1]


def _locate(folder, leaf):
    # 返回 (源文件, 是不是包)
    names = _names(folder)
    if leaf in names:
        inner = folder + "/" + leaf
        if "__init__.py" in _names(inner):
            return inner + "/__init__.py", True
    if leaf + ".py" in names:
        return folder + "/" + leaf + ".py", False
    return None


def _sources(folder):
    # 目录里能导入的所有源文件，包括下级的包
    for name in _names(folder):
        inner = folder + "/" + name
        if name.endswith(".py"):
            yield inner
        elif name != DEBUG_MOD and "__init__.py" in _names(inner):
            for source in _sources(inner):
                yield source


class ProfiledFiles(object):
    """把源文件登记给引擎内置的 Tracy，没登记的文件里的函数不会被记录。

    引擎自己的导入器会顺手登记模组文件，我们没有经过它。set_white_modules(名字集合) 到 sys.modules 里
    找这些名字，模块没有 __file__ 时登记名字本身，所以临时放一个空模块、拿文件路径当名字。
    3.11 起每次登记都会换掉整个名单，所以要连同引擎自己的一次给全；之后只有新建的文件要补登记。
    """

    def __init__(self):
        import _utility
        self.register = getattr(_utility, "set_white_modules", None)
        self.engine = set(getattr(sys.modules.get("init"), "whitelist", ()))
        self.files = set()
        self.add(source for root in _roots.values() for source in _sources(root))

    def add(self, sources):
        files = self.files.union(sources)
        if self.register is None or not self.engine or len(files) == len(self.files):
            return
        self.files = files
        sys.modules.update(dict.fromkeys(files, imp.new_module("mcdk")))
        try:
            self.register(self.engine | files)
        finally:
            for filename in files:
                del sys.modules[filename]


_profiled = ProfiledFiles()


class ProjectSource(object):
    """sys.meta_path 上的查找器：只管 ROOTS 里的模块，其余交还引擎。"""

    def find_module(self, fullname, path=None):
        leaf = fullname.rsplit(".", 1)[-1]
        if path is None:
            folders = _roots.values()
        else:
            folders = [p for p in path if isinstance(p, str) and any((p + "/").startswith(s + "/") for s in _roots.values())]
        for folder in folders:
            found = _locate(folder, leaf)
            if found:
                return ProjectModule(*found)
        return None


class ProjectModule(object):
    def __init__(self, filename, package):
        self.filename = filename
        self.package = package

    def load_module(self, fullname):
        with open(self.filename, "rU") as source:
            code = compile(source.read() + "\n", self.filename, "exec", 0, 1)
        if fullname.split(".", 1)[0] != DEBUG_MOD:
            _profiled.add((self.filename,))
        # reload() 时模块已经存在，新代码要在原来的模块里执行。
        known = sys.modules.get(fullname)
        module = known if known is not None else imp.new_module(fullname)
        module.__loader__ = self
        module.__file__ = fullname + ".__init__" if self.package else fullname
        if self.package:
            module.__path__ = [os.path.dirname(self.filename)]
            module.__package__ = fullname
        else:
            module.__package__ = fullname.rpartition(".")[0]
        sys.modules[fullname] = module
        try:
            exec code in module.__dict__
        except BaseException:
            if known is None:
                sys.modules.pop(fullname, None)
            raise
        return sys.modules[fullname]

    def get_source(self, fullname):
        with open(self.filename, "rU") as source:
            return source.read()


def _dismiss_companion():
    # 手机版会在玩家身边召出一只狐狸，画面左边还有它的两个按钮，PC 的开发版没有。
    # 官方的 PetComponentServer.Disable 在单人存档里不起作用，这里直接改它的两个标记：只改前一个，按钮还在；只改后一个，都还在。
    import mod.server.extraServerApi as server
    companion = server.GetSystem("Minecraft", "pet")
    if companion is not None:
        companion.mEnable = False
        companion.mForceClosePetModBySdk = True


def _keep_mouse():
    # 在手机上，引擎的脚本打开模组的界面时把鼠标变成手指，按钮的悬停回调也不登记，滚轮和悬停就都没有了。
    # 让这三处当自己在 PC 上。GetPlatform 不变，模组问起来仍然是安卓。
    for name, owner in (
        ("client.ui.uiManager", "UIManager"),
        ("client.ui.controls.buttonUIControl", "ButtonUIControl"),
        ("client.component.actorMotionCompClient", "ActorMotionComponentClient"),  # GetMousePosition
    ):
        for known in (name, "mod." + name):  # 引擎用两个名字各导入了一份
            if known in sys.modules:
                getattr(sys.modules[known], owner).mIsPC = property(lambda self: True, lambda self, value: None)


def _use_json_settings():
    # 手机上的设置页由网易大厅提供。Mac 离线开存档，没有大厅的作品列表和事件分发器。
    # 只让通用设置系统在创建时选用开发版的 SettingScreen，其他系统照常使用 Cocos。
    try:
        import mod.client.extraClientApi as client
        from mod.client.plugin.generalSetting.generalSettingsClientSystem import GeneralSettingsClientSystem
        from mod.client.plugin.generalSetting.SettingInst import SettingInst
        from mod.client.plugin.generalSetting.ui.PauseScreenProxy import PauseScreenProxy
    except ImportError as error:
        _say("general settings unavailable: %s" % error)
        return

    GeneralSettingsClientSystem._hasCocos = property(lambda self: False, lambda self, value: None)
    refreshing = set()

    def redraw(screen):
        screen._mcdk_settings_pending = False
        if client.GetTopUINode() is screen:
            screen.UpdateScreen(True)

    def refresh(self, key, value):
        # Set* 已经把值写进了设置实例，后面的通知仍发给大厅。只刷新当前显示的那一页。
        screen = client.GetTopUINode()
        if screen is None or screen.GetScreenName() != "netease_general_setting.setting_screen":
            return
        if not getattr(screen, "mods", None) or screen._getSettingInst() is not self:
            return
        control = self.GetSettingsControl(key)
        if control and control["type"] == "dropdown":
            # 界面更新下拉框时也可能触发模组回调，回调里再设一次值不能无限递归。
            token = (id(self), key)
            if token in refreshing:
                return
            refreshing.add(token)
            try:
                screen.OnDropDownOptionUpdate(key, value)
            finally:
                refreshing.remove(token)
        elif not getattr(screen, "_mcdk_settings_pending", False):
            # UpdateScreen(False) 不会重新绑定开关、滑块和输入框。一次重置可能改几十项，下一帧只刷一次。
            game = client.GetEngineCompFactory().CreateGame(client.GetLevelId())
            game.AddTimer(0, redraw, screen)
            screen._mcdk_settings_pending = True

    SettingInst._notifyUIRefresh = refresh

    # 暂停菜单里有两个同名入口。保留引擎为 SettingScreen 绑定的 general_setting_button，
    # 收起手机版用来打开大厅的空按钮和它的间隔。
    created = PauseScreenProxy.OnCreate
    panel = ("/variables_button_mappings_and_controls/safezone_screen_matrix/inner_matrix/safezone_screen_panel"
             "/root_screen_panel/pause_screen_main_panels/menu/the_rest_panel/pause_menu/menu_button_control"
             "/menu_background/button_panel/")

    def OnCreate(self):
        result = created(self)
        screen = self.GetScreenNode()
        if screen is not None and screen.GetBaseUIControl(panel + "general_setting_button") is not None:
            for name in ("component_button", "component"):
                control = screen.GetBaseUIControl(panel + name)
                if control is not None:
                    control.SetVisible(False)
        return result

    PauseScreenProxy.OnCreate = OnCreate


def _install():
    import common.minecraftMod as engine

    original = engine.MinecraftMod.LoadWindowsAddonPy
    load_client = engine.MinecraftMod.LoadClientAddonScripts

    def LoadWindowsAddonPy(self, paths, side):
        # 服务端按 Windows 的固定层数截取模块名，这里的目录层数不同，按包目录来算。
        others = []
        loaded = False
        if side == "InitServer":
            _dismiss_companion()
        for path in paths:
            root = next((seen for seen in _roots if path.startswith(seen + "/")), None)
            if root is None:
                _say("not one of our packs: %r" % path)
                others.append(path)
                continue
            self.ImportModAndInit(path[len(root) + 1:-len(".py")].replace("/", "."), side, False)
            loaded = True
        return bool(original(self, others, side)) or loaded if others else loaded

    def LoadClientAddonScripts(self, paths):
        _keep_mouse()
        # 联机的访客拿到的名单里每个行为包有两份，照着加载，模组的 InitClient 会执行两次。
        return load_client(self, sorted(set(paths), key=paths.index))

    engine.MinecraftMod.LoadWindowsAddonPy = LoadWindowsAddonPy
    engine.MinecraftMod.LoadClientAddonScripts = LoadClientAddonScripts
    _use_json_settings()
    sys.meta_path.insert(0, ProjectSource())
    _say("loading mod sources from %d behavior pack(s)" % len(_roots))


def _in_world():
    import clientlevel
    return clientlevel.get_level_id() not in (None, -1, "-1")


class WorldReload(object):
    """退出存档，等引擎回到菜单，再打开同一个存档。

    离开存档后没有别的东西会定时调用 Python，所以由 mcdk 安排：它收到通知后，
    让启动器在游戏线程上每 100 毫秒调用一次 advance，直到返回 True。
    """

    reopens = True

    def __init__(self, start):
        self.start = compile(start, "<mcdk start>", "eval")
        self.reopens = "play_world" in start  # auto_join_game 关着时只启动到菜单
        self.running = False
        self.next_try = None

    def __call__(self):
        import clientlevel
        if not self.reopens:
            _say("cannot reload the world: mcdk did not open it (auto_join_game is off)")
            return False
        bridge = sys.modules.get("DEBUG_ENV_SCRIPT.IPCSystem")
        if self.running or bridge is None or not _in_world():
            return False
        if not bridge.SEND_EVENT("reopen_world"):
            _say("cannot reload the world: mcdk is not connected")
            return False
        self.running = True
        self.next_try = None
        clientlevel.quit_local_game()
        return True

    def advance(self):
        # 刚离开时引擎还在收尾，打开存档会返回 False，过两秒再试。
        now = time.time()
        if _in_world():
            return False
        if self.next_try is None:
            self.next_try = now + 1.0
        if now < self.next_try:
            return False
        if not eval(self.start, {}):
            self.next_try = now + 2.0
            return False
        self.running = False
        return True


class HostJoin(WorldReload):
    """两个客户端联机时的访客：不开自己的存档，加入本机另一个 mcdk 开着的存档。

    advance 的用法同上，第一次加入也靠它。被断开时 mcdk 会调用 kicked，两种情况都接着再试：
    - 主机不让进：访客掉线后主机要过十几秒才知道，这期间同一个人再加入会被当成重复登录；
    - 主机重新打开了存档。只是被踢出去的话，存档还是那一个，不再进去。
    """

    def __init__(self, relay, player, skin, packs):
        self.relay = relay  # 主机那边 mcdk 的中转端口
        self.player = player
        self.skin = skin
        self.packs = packs
        self.running = True
        self.next_try = 0
        self.leaving = False  # 正在退出旧的存档
        self.asked = None  # 引擎接受加入请求的时间，还没有结果
        self.target = None  # 要加入的是主机第几次打开的存档
        self.entered = None  # 进去过的是第几次

    def __call__(self):
        if not WorldReload.__call__(self):
            return False
        self._leave(None)
        return True

    def kicked(self):
        import minecraft
        self.running = True
        minecraft.instance.quit_local_game()
        self._leave(self.entered)
        return True

    def _leave(self, entered):
        self.leaving = _in_world()
        self.entered = entered
        self.asked = None
        self.next_try = time.time() + 2.0

    def advance(self):
        now = time.time()
        if _in_world():
            if self.leaving:
                return False
            self.asked = None
            self.entered = self.target
            self.running = False
            return True
        self.leaving = False
        if self.asked is not None:
            if now - self.asked > 60:
                self.kicked()
        elif now >= self.next_try:
            if self._join():
                self.asked = now
            else:
                self.next_try = now + 1.0
        return False

    def _join(self):
        import clientlevel
        import world

        host = self._host()
        if host is None or host["opened"] == self.entered:
            return False
        self.target = host["opened"]
        # 主机会说出它用了哪些包，访客在已登记的包里按编号找。自己开存档时引擎会登记，加入时不会。
        clientlevel.refresh_addons_with_paths(self.packs)
        # 地址和端口不会被用到：双方经中转交换信息后直接相连。
        return world.join_world(
            "127.0.0.1", 19132, _text(host["world"]), self.player, self.skin,
            {"multiplayer_game_type": 4}, _text(host["id"])
        )

    def _host(self):
        # 主机重新打开存档后网络编号会变，每次都现问。还没准备好时返回 None；它的 mcdk 退出了，这里也结束。
        try:
            channel = socket.create_connection(("127.0.0.1", self.relay), 3)
            try:
                channel.sendall("GET /host HTTP/1.1\r\n\r\n")
                answer = "".join(iter(lambda: channel.recv(4096), ""))
            finally:
                channel.close()
        except socket.error as error:
            if error.errno == errno.ECONNREFUSED:
                _say("the host is gone")
                _end_game()
            return None
        host = json.loads(answer.partition("\r\n\r\n")[2])
        return host if "id" in host else None


def _end_game():
    import minecraft
    minecraft.instance.quit_application()


def _install_ending():
    # 手机上离开存档会回到外壳界面。这里没有，画面会一直停在最后一帧，所以结束游戏。
    from engine_notify_handler import EngineNotifyHandler
    original = getattr(EngineNotifyHandler, "on_show_react_native", None)
    if original is None:
        return

    def on_show_react_native(self):
        original(self)
        if not _in_world() and not sys._mcdk_world_reload.running:
            _end_game()

    EngineNotifyHandler.on_show_react_native = on_show_react_native


def _install_world_reload():
    import _clientlevel
    host = eval(HOST)
    sys._mcdk_world_reload = HostJoin(**host) if host else WorldReload(START)
    if not hasattr(_clientlevel, "restart_local_game"):
        _clientlevel.restart_local_game = sys._mcdk_world_reload


if not getattr(sys, "_mcdk_project_source", False):
    _install()
    _install_world_reload()
    _install_ending()
    sys._mcdk_project_source = True
