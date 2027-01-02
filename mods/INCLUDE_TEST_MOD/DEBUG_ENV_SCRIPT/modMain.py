# -*- coding: utf-8 -*-
from .QuModLibs.QuMod import *
from .Game import (
    RELOAD_MOD,
    INIT_RELOAD_TIME,
    RELOAD_ADDON,
    RELOAD_WORLD,
    RELOAD_SHADERS,
)
from .Config import DEBUG_CONFIG, LOG_PROTOCOL
import threading
import sys

lambda: "By Zero123"

REF = 0


class STD_OUT_WRAPPER(object):
    def __init__(self, baseIO, autoFlush=False):
        self.baseIO = baseIO
        self.autoFlush = autoFlush
        self.writeLock = threading.Lock()
        self._buffer = []

    def __getattr__(self, name):
        return getattr(self.baseIO, name)

    def write(self, data):
        with self.writeLock:
            parts = data.replace("\x00", "\\0").splitlines(True)
            for part in parts:
                if part.endswith("\n"):
                    if self._buffer:
                        line = "".join(self._buffer) + part
                        self._buffer = []
                    else:
                        line = part
                    self.baseIO.write("[Python] " + line)
                    if self.autoFlush:
                        self.baseIO.flush()
                else:
                    self._buffer.append(part)

    def close(self):
        return self.baseIO.close()

    def writelines(self, lines):
        for line in lines:
            self.write(line)

    def fileno(self):
        return self.baseIO.fileno()


stdout = sys.stdout
stderr = sys.stderr
STDIO_CAPTURE_ENABLED = LOG_PROTOCOL == 0


def REST_STDOUT():
    if STDIO_CAPTURE_ENABLED:
        sys.stdout = stdout
        sys.stderr = stderr


if STDIO_CAPTURE_ENABLED:
    if sys.platform == "android":
        # 安卓引擎的 sys.stdout 写进引擎自己的日志；mcdk 读的是进程的标准输出，要直接写到那里，而且它带缓冲。
        sys.stdout = STD_OUT_WRAPPER(sys.__stdout__, True)
        sys.stderr = STD_OUT_WRAPPER(sys.__stderr__, True)
    else:
        sys.stdout = STD_OUT_WRAPPER(sys.stdout)
        sys.stderr = STD_OUT_WRAPPER(sys.stderr)


@PRE_SERVER_LOADER_HOOK
def SERVER_INIT():
    global REF
    REF += 1

    def _DESTROY():
        global REF
        REF -= 1
        if REF != 0:
            return
        REST_STDOUT()

    from .QuModLibs.Systems.Loader.Server import LoaderSystem

    LoaderSystem.REG_DESTROY_CALL_FUNC(_DESTROY)
    from . import IPCSystem
    IPCSystem.ON_SERVER_INIT()


def CLOnKeyPressInGame(args={}):
    if args["isDown"] != "0":
        return
    if args["screenName"] != "hud_screen" and not DEBUG_CONFIG.get(
        "reload_key_global", False
    ):
        return
    key = args["key"]
    if key == str(DEBUG_CONFIG.get("reload_key", "82")):
        RELOAD_MOD()
    elif key == str(DEBUG_CONFIG.get("reload_world_key", "")):
        RELOAD_WORLD()
    elif key == str(DEBUG_CONFIG.get("reload_addon_key", "")):
        RELOAD_ADDON()
    elif key == str(DEBUG_CONFIG.get("reload_shaders_key", "")):
        RELOAD_SHADERS()


@PRE_CLIENT_LOADER_HOOK
def CLIENT_INIT():
    global REF
    REF += 1
    from . import IPCSystem

    def _DESTROY():
        global REF
        REF -= 1
        IPCSystem.ON_CLIENT_EXIT()
        if REF != 0:
            return
        REST_STDOUT()

    from .QuModLibs.Systems.Loader.Client import LoaderSystem

    LoaderSystem.REG_DESTROY_CALL_FUNC(_DESTROY)

    LoaderSystem.getSystem().nativeStaticListen("OnKeyPressInGame", CLOnKeyPressInGame)
    IPCSystem.ON_CLIENT_INIT()


try:
    INIT_RELOAD_TIME()
except:
    pass
