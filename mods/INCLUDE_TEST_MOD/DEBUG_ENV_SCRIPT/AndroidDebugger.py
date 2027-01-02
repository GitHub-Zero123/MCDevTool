# -*- coding: utf-8 -*-
"""在安卓引擎里打开 Python 断点调试，只在 macOS 上使用。

mcdk 在装好源码加载器之后、打开存档之前执行这个文件，并给出 PTVSD = ptvsd 包所在的目录。
只有设置了 MCDEV_PTVSD_PORT 才启动：
    MCDEV_PTVSD_PORT  调试端口
    MCDEV_PTVSD_IP    监听地址，缺省 127.0.0.1
    MCDEV_PTVSD_WAIT  最多等编辑器附加多少秒，再打开存档；缺省不等

做法和 Windows 版引擎一致：init.init 里由客户端线程打开端口并开始跟踪，
LoadServerAddonScripts 里由服务端线程在加载模组脚本之前开始跟踪。安卓引擎
保留了这两处代码，但没有带 ptvsd，也读不到命令行参数，所以由这里来做。
"""
import os
import sys
import threading
import time
import traceback


def _say(text):
    # 这时引擎的 print 到不了 mcdk，直接写标准输出。
    sys.__stdout__.write("[Python] [MCDK] " + text + "\n")
    sys.__stdout__.flush()


def _import_ptvsd(folder):
    # 引擎的导入器只认自己的包。缓存里记为 None，这些目录就由解释器按普通 .py 读取。
    for path, _, _ in os.walk(folder):
        sys.path_importer_cache[path] = None
    # 引擎读不回自己写的 .pyc，第二次启动就会失败。ptvsd 之后还会按需导入，所以一直不写；
    # 引擎和模组都不走这条导入路径，不受影响。
    sys.dont_write_bytecode = True
    if not hasattr(sys, "argv"):
        sys.argv = ["Minecraft"]
    sys.path.insert(0, folder)
    try:
        import ptvsd
    finally:
        sys.path.remove(folder)
    return ptvsd


def _load_engine_modules_untraced():
    # 引擎的数据模块有十几万行。开着跟踪时，解释器每到新的一行都从头查行号表，执行一个就要 6 到 12 秒，
    # 其间一直占着导入锁，整个游戏跟着停住。引擎的模块没有源码可调试，所以执行它们时关掉跟踪。
    import redirect
    from pydevd_tracing import SetTrace

    original = redirect.McpImporter.load_module

    def load_module(self, fullname):
        trace = sys.gettrace()
        if trace is None:
            return original(self, fullname)
        SetTrace(None)
        try:
            return original(self, fullname)
        finally:
            SetTrace(trace)

    redirect.McpImporter.load_module = load_module


class CaughtByEngine(object):
    """代替 pydevd 从字节码里找出来的 try 语句。

    线程最外层的函数遇到异常时，pydevd 要看它有没有接住。引擎的字节码和标准 Python 不同，解析会出错；
    跟踪函数一抛异常，解释器就关掉这个线程的跟踪，断点从此不停。最外层都是引擎的事件分发，总会接住。
    """

    def is_line_in_try_block(self, line):
        return True

    def is_line_in_except_block(self, line):
        return False


def _start(address, wait):
    import common.minecraftMod as engine

    ptvsd = _import_ptvsd(PTVSD.encode("utf-8"))
    import pydevd
    from _pydevd_bundle.pydevd_api import PyDevdAPI
    from _pydevd_bundle.pydevd_dont_trace_files import DONT_TRACE, PYDEV_FILE
    # 源码加载器和这个文件都在磁盘上，但不是模组的代码：单步不进去，调用栈里也不显示。
    for function in [_start] + [hook.find_module for hook in sys.meta_path]:
        DONT_TRACE[os.path.basename(function.__code__.co_filename)] = PYDEV_FILE

    _load_engine_modules_untraced()
    ptvsd.enable_attach(address)
    _say("Python debugger is listening on %s:%d" % address)

    original = engine.MinecraftMod.LoadServerAddonScripts

    def LoadServerAddonScripts(self, params):
        # 每次打开存档都是新的服务端线程。上一个已经结束，但 threading 不知道，编辑器会一直列着它。
        for ident, thread in threading._active.items():
            if thread.name == "Server" and isinstance(thread, threading._DummyThread):
                del threading._active[ident]
        ptvsd.debug_this_thread()
        threading.current_thread().name = "Server"
        return original(self, params)

    engine.MinecraftMod.LoadServerAddonScripts = LoadServerAddonScripts

    debugger = pydevd.get_global_debugger()
    debugger.collect_try_except_info = lambda code: [CaughtByEngine()]
    api = PyDevdAPI()

    def release():
        # 从任何线程调用都行：撤掉断点，放开停住的线程，之后不再停下。
        # 这里不能有 import，别的线程可能正占着导入锁。
        if debugger._enable_thread_notifications:  # 有编辑器附加着
            with debugger._main_lock:
                api.request_disconnect(debugger, resume_threads=True)

    deadline = time.time() + wait
    sys._mcdk_debugger_ready = lambda: ptvsd.is_attached() or time.time() >= deadline
    sys._mcdk_debugger_release = release


# 打开存档的启动命令拿 ready 做 wait_for，断点就能停在模组的初始化代码里。
# 游戏停在断点时不处理退出请求，mcdk 结束游戏前先让调试模组的通信线程调用 release。
sys._mcdk_debugger_ready = lambda: True
sys._mcdk_debugger_release = lambda: None
if os.environ.get("MCDEV_PTVSD_PORT"):
    try:
        _start(
            (os.environ.get("MCDEV_PTVSD_IP") or "127.0.0.1", int(os.environ["MCDEV_PTVSD_PORT"])),
            float(os.environ.get("MCDEV_PTVSD_WAIT") or 0),
        )
    except Exception:
        # 启动命令失败会让存档打不开，所以只报告。mcdk 只显示第一行，原因写在那里；堆栈留在引擎日志里。
        reason = traceback.format_exception_only(*sys.exc_info()[:2])[-1]
        _say("Python debugger did not start: " + reason + traceback.format_exc())
