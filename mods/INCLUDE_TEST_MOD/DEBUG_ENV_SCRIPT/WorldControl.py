# -*- coding: utf-8 -*-
"""mc_command / mc_world 的游戏内部分。参数已由 mcdk 校验，这里只调用引擎接口。

所有函数都在服务端线程执行；返回给 mcdk 的字符串一律是 unicode。
"""
import re
import sys
import time
import traceback

import mod.client.extraClientApi as clientApi
import mod.server.extraServerApi as serverApi

_GAME_TYPES = {0: u"survival", 1: u"creative", 2: u"adventure", 6: u"spectator"}
_DIFFICULTIES = [u"peaceful", u"easy", u"normal", u"hard"]
_COLOR_CODE = re.compile(u"\xa7.")

_serverGameComp = None
_outputs = None  # 当前正在执行的命令的输出；None 表示不收集
_settled = set()  # 已经能被命令选中的玩家


def _U(value):
    if isinstance(value, unicode):
        return value
    return str(value).decode("utf-8", "replace")


def _ON_COMMAND_OUTPUT(args):
    # 事件在 SetCommand 返回之前同步触发，所以收到的就是当前这条命令的输出。
    if _outputs is None:
        return
    message = _COLOR_CODE.sub(u"", _U(args.get("message", "")))
    _outputs.extend(line for line in message.split(u"\n") if line.strip())


def ON_SERVER_INIT(gameComp):
    global _serverGameComp
    _serverGameComp = gameComp
    from .QuModLibs.Systems.Loader.Server import LoaderSystem
    LoaderSystem.getSystem().nativeStaticListen("OnCommandOutputServerEvent", _ON_COMMAND_OUTPUT)


class _Error(Exception):
    def __init__(self, code, message):
        Exception.__init__(self, code)
        self.code = code
        self.text = message


def _FACTORY():
    return serverApi.GetEngineCompFactory()


def _LEVEL(name):
    return getattr(_FACTORY(), name)(serverApi.GetLevelId())


def _PLAYER_NAME(playerId):
    return _U(_FACTORY().CreateName(playerId).GetName())


def _FIND_PLAYER(name=None):
    players = serverApi.GetPlayerList()
    if not players:
        raise _Error("NO_PLAYER", u"No player is in the world.")
    if name is None:
        return players[0]
    for playerId in players:
        if _PLAYER_NAME(playerId) == name:
            return playerId
    raise _Error(
        "PLAYER_NOT_FOUND",
        u"No player named \"%s\". Online: %s." % (name, u", ".join(_PLAYER_NAME(p) for p in players))
    )


def _COMMAND_NAME(command):
    words = command.lstrip(u"/ ").split()
    return words[0] if words else u""


def _HELP_EXECUTOR():
    """替 /help 找一个执行者，找不到时返回 False。

    安卓引擎的客户端收到十来行以上的命令输出会当成坏数据包而断开，平时只有 /help 这么长。
    让玩家以外的实体执行，文字一样，而且不会发给任何客户端。没有别的实体时，只有一个玩家还可以
    不指定执行者；玩家多了，引擎会把输出转给其中一个。
    """
    players = serverApi.GetPlayerList()
    for entityId in serverApi.GetEngineActor():
        if entityId not in players:
            return entityId
    return None if len(players) < 2 else False


def _EXECUTE(command, entityId):
    global _outputs
    if _COMMAND_NAME(command) in (u"help", u"?"):
        entityId = _HELP_EXECUTOR()
        if entityId is False:
            return False, [u"mcdk: /help needs an entity that is not a player while several players are online. "
                           u"Summon one first, e.g. /summon armor_stand."]
    previous, _outputs = _outputs, []
    try:
        comp = _LEVEL("CreateCommand")
        ok = bool(comp.SetCommand(command.encode("utf-8"), entityId, True))
        return ok, _outputs
    finally:
        _outputs = previous


def _USAGE(name):
    """命令的 /help 语法。没有这个命令时返回 None，眼下问不了时返回 False。"""
    if _HELP_EXECUTOR() is False:
        return False
    helped, usage = _EXECUTE(u"/help " + name, None)
    return usage if helped else None


def _PLAYERS_SETTLED():
    """玩家刚进世界的一小段时间里，选择器选不到他，改了坐标也会被还原。"""
    players = serverApi.GetPlayerList()
    _settled.intersection_update(players)
    for playerId in players:
        if playerId not in _settled:
            if not _EXECUTE(u"/testfor @s", playerId)[0]:
                return False
            _settled.add(playerId)
    return bool(players)


def _RUN_COMMANDS(params):
    executor = params.get("as", u"player")
    if executor == u"server":
        entityId = None
    elif executor == u"player":
        entityId = _FIND_PLAYER()
    else:
        entityId = _FIND_PLAYER(executor)

    results = []
    failed = False
    usages = {}
    for command in params["commands"]:
        if failed and params.get("stop_on_error", False):
            results.append({"command": command, "ok": False, "skipped": True, "output": []})
            continue
        ok, output = _EXECUTE(command, entityId)
        item = {"command": command, "ok": ok, "output": output}
        if not ok:
            failed = True
            if not output:
                # 引擎对失败的命令不给任何文字；附上 /help 的语法帮助区分“命令不存在”和“参数不对”。
                name = _COMMAND_NAME(command)
                if name and name not in usages:
                    usages[name] = _USAGE(name)
                usage = usages.get(name)
                if usage:
                    item["usage"] = usage
                elif usage is not False:
                    item["unknown_command"] = True
        results.append(item)
    info = {"as": executor, "results": results}
    if entityId is not None:
        info["player"] = _PLAYER_NAME(entityId)
    return info


def _MODE_INDEX(name):
    return [u"survival", u"creative", u"adventure"].index(name)


def _GAME_TYPE_NAME(value):
    return _GAME_TYPES.get(value, _U(value))


def _ROUND(values):
    return [round(v, 3) for v in values] if values else None


def _HEALTH_TYPE():
    return serverApi.GetMinecraftEnum().AttrType.HEALTH


def _DIMENSION(playerId):
    return _FACTORY().CreateDimension(playerId).GetEntityDimensionId()


def _PLAYER_STATE(playerId):
    factory = _FACTORY()
    attr = factory.CreateAttr(playerId)
    return {
        "id": _U(playerId),
        "name": _PLAYER_NAME(playerId),
        "position": _ROUND(factory.CreatePos(playerId).GetFootPos()),
        "dimension": _DIMENSION(playerId),
        "rotation": _ROUND(factory.CreateRot(playerId).GetRot()),
        "game_mode": _GAME_TYPE_NAME(_LEVEL("CreateGame").GetPlayerGameType(playerId)),
        "health": attr.GetAttrValue(_HEALTH_TYPE()),
        "max_health": attr.GetAttrMaxValue(_HEALTH_TYPE()),
    }


def _RULES():
    rules = {}
    for section in _LEVEL("CreateGame").GetGameRulesInfoServer().values():
        rules.update(section)
    return rules


def _STATE():
    game = _LEVEL("CreateGame")
    weather = _LEVEL("CreateWeather")
    ticks = _LEVEL("CreateTime").GetTime()
    raining, thundering = bool(weather.IsRaining()), bool(weather.IsThunder())
    difficulty = game.GetGameDiffculty()
    return {
        "players": [_PLAYER_STATE(p) for p in serverApi.GetPlayerList()],
        "time": {"day": ticks // 24000, "time_of_day": ticks % 24000, "total_ticks": ticks},
        "weather": {
            "current": u"thunder" if thundering else u"rain" if raining else u"clear",
            "raining": raining,
            "thundering": thundering,
        },
        "difficulty": _DIFFICULTIES[difficulty] if 0 <= difficulty < 4 else _U(difficulty),
        "game_mode": _GAME_TYPE_NAME(game.GetGameType()),
        "rules": _RULES(),
        # 种子是 64 位整数，转成字符串以免接收方丢精度。
        "seed": _U(game.GetSeed()),
        "spawn": {"dimension": game.GetSpawnDimension(), "position": list(game.GetSpawnPosition())},
        "engine": {
            "engine_version": _U(clientApi.GetEngineVersion()),
            "minecraft_version": _U(serverApi.GetMinecraftVersion()),
            "python_version": _U(sys.version.split()[0]),
            "platform": _U(sys.platform),
        },
    }


class _Change(object):
    """一个要写入的值：apply 写一次，read 读回，matches 判断是否生效。"""

    def __init__(self, field, requested, apply, read, matches=None, latch=False):
        self.field = field
        self.requested = requested
        self.apply = apply
        self.read = read
        self.matches = matches or (lambda actual: actual == requested)
        # 位置和视角读到一次正确即算数：之后玩家下落、转动鼠标都会让它变化。
        self.latch = latch
        self.refused = False
        self.done = False
        self.reason = None

    def write(self):
        if self.apply:
            self.refused = self.apply() is False

    def check(self):
        if not (self.latch and self.done):
            self.done = bool(self.matches(self.read()))
        return self.done

    def failure(self):
        return {
            "field": self.field,
            "requested": self.requested,
            "actual": self.read(),
            "reason": self.reason or
            (u"the engine refused the value" if self.refused else u"the value read back differs"),
        }


def _NEAR(expected, tolerance):
    return lambda actual: actual is not None and all(abs(a - e) <= tolerance for a, e in zip(actual, expected))


def _COMMAND_RULE(name, value):
    text = u"true" if value is True else u"false" if value is False else _U(value)

    def _apply():
        return _EXECUTE(u"/gamerule %s %s" % (name, text), None)[0]

    def _read():
        ok, output = _EXECUTE(u"/gamerule " + name, None)
        if not ok or not output or u"=" not in output[0]:
            return None
        actual = output[0].split(u"=", 1)[1].strip()
        if actual in (u"true", u"false"):
            return actual == u"true"
        try:
            return int(actual)
        except ValueError:
            return actual

    return _Change(u"rules." + name, value, _apply, _read)


def _WORLD_CHANGES(params):
    game = _LEVEL("CreateGame")
    changes = []

    if "difficulty" in params:
        index = _DIFFICULTIES.index(params["difficulty"])
        changes.append(_Change(
            u"difficulty", params["difficulty"],
            lambda: game.SetGameDifficulty(index),
            lambda: _DIFFICULTIES[game.GetGameDiffculty()]))

    if "game_mode" in params:
        mode = _MODE_INDEX(params["game_mode"])
        changes.append(_Change(
            u"game_mode", params["game_mode"],
            lambda: game.SetDefaultGameType(mode),
            lambda: _GAME_TYPE_NAME(game.GetGameType())))

    # 规则放在时间、天气前面：先关掉昼夜或天气循环，后面写的值才不会马上走掉。
    info = game.GetGameRulesInfoServer()
    for name, value in sorted(params.get("rules", {}).items()):
        section = next((key for key, rules in info.items() if name in rules), None)
        if section is None:
            changes.append(_COMMAND_RULE(name, value))
            continue
        changes.append(_Change(
            u"rules." + name, value,
            lambda s=section, n=name, v=value: game.SetGameRulesInfoServer({s: {str(n): v}}),
            lambda n=name: _RULES().get(n)))

    if "time" in params:
        comp = _LEVEL("CreateTime")
        target = params["time"]
        started = time.time()
        changes.append(_Change(
            u"time", target,
            lambda: comp.SetTimeOfDay(target),
            lambda: comp.GetTime() % 24000,
            # 昼夜循环开着时时间继续走。
            lambda actual: (actual - target) % 24000 <= (time.time() - started) * 20 + 5))

    if "weather" in params:
        weather = _LEVEL("CreateWeather")
        kind = params["weather"]

        def _setWeather():
            rained = weather.SetRaining(0.0 if kind == u"clear" else 1.0, 24000)
            thundered = weather.SetThunder(1.0 if kind == u"thunder" else 0.0, 24000)
            return rained and thundered

        def _readWeather():
            if weather.IsThunder():
                return u"thunder"
            return u"rain" if weather.IsRaining() else u"clear"

        changes.append(_Change(u"weather", kind, _setWeather, _readWeather))

    if "spawn" in params:
        position = tuple(params["spawn"]["position"])
        dimension = params["spawn"].get("dimension")
        requested = dict(params["spawn"])
        changes.append(_Change(
            u"spawn", requested,
            lambda: game.SetSpawnDimensionAndPosition(dimension, position),
            lambda: {"dimension": game.GetSpawnDimension(), "position": list(game.GetSpawnPosition())},
            lambda actual: actual["position"] == list(position)
            and (dimension is None or actual["dimension"] == dimension)))

    return changes


def _PLAYER_CHANGES(spec):
    """返回 (立即写入的改动, 下一次轮询且换维度完成后才写的改动)。"""
    playerId = _FIND_PLAYER(spec.get("name"))
    factory = _FACTORY()
    now, later = [], []

    if "game_mode" in spec:
        mode = _MODE_INDEX(spec["game_mode"])
        now.append(_Change(
            u"player.game_mode", spec["game_mode"],
            lambda: factory.CreatePlayer(playerId).SetPlayerGameType(mode),
            lambda: _GAME_TYPE_NAME(_LEVEL("CreateGame").GetPlayerGameType(playerId))))

    if "health" in spec:
        health = spec["health"]
        attr = factory.CreateAttr(playerId)
        maximum = attr.GetAttrMaxValue(_HEALTH_TYPE())
        # 引擎接受超过上限的值但不会真正生效，直接拒绝。
        change = _Change(
            u"player.health", health,
            (lambda: False) if health > maximum else (lambda: attr.SetAttrValue(_HEALTH_TYPE(), float(health))),
            lambda: attr.GetAttrValue(_HEALTH_TYPE()),
            lambda actual: abs(actual - health) < 0.5)
        if health > maximum:
            change.reason = u"above max_health %g" % maximum
        now.append(change)

    position = spec.get("position")
    switching = "dimension" in spec and spec["dimension"] != _DIMENSION(playerId)
    if "dimension" in spec:
        dimension = spec["dimension"]
        # ChangePlayerDimension 的坐标是头部位置。
        head = (position[0], position[1] + 1.62, position[2]) if position else None
        now.append(_Change(
            u"player.dimension", dimension,
            (lambda: factory.CreateDimension(playerId).ChangePlayerDimension(dimension, head)) if switching else None,
            lambda: _DIMENSION(playerId)))

    if position:
        now.append(_Change(
            u"player.position", position,
            None if switching else (lambda: factory.CreatePos(playerId).SetFootPos(tuple(float(v) for v in position))),
            lambda: _ROUND(factory.CreatePos(playerId).GetFootPos()),
            _NEAR(position, 1.0), latch=True))

    if "rotation" in spec:
        rotation = spec["rotation"]
        (later if switching else now).append(_Change(
            u"player.rotation", rotation,
            lambda: factory.CreateRot(playerId).SetRot(tuple(float(v) for v in rotation)),
            lambda: _ROUND(factory.CreateRot(playerId).GetRot()),
            _NEAR(rotation, 2.0), latch=True))

    return now, later


def _SET_WORLD(params, deadline, reply):
    now, later = (_PLAYER_CHANGES(params["player"]) if "player" in params else ([], []))
    if "game_mode" in params:
        # 默认模式在之后的游戏刻才传给跟随它的玩家；这时给玩家设当前模式是空操作，随后会被默认值盖掉。
        later.extend(c for c in now if c.field == u"player.game_mode")
        now = [c for c in now if c.field != u"player.game_mode"]
    changes = _WORLD_CHANGES(params) + now
    for change in changes:
        change.write()
        change.check()

    started = time.time()
    # 换维度要加载区块，多给一些时间；至少等半秒，让被引擎改回去的值露出来。
    switching = any(c.field == u"player.dimension" and not c.done for c in changes)
    limit = min(started + (10.0 if switching else 3.0), deadline)
    pending = list(later)

    def _POLL():
        try:
            results = [c.check() for c in changes]
            if pending and all(c.done for c in changes if c.field == u"player.dimension"):
                while pending:
                    change = pending.pop()
                    change.write()
                    changes.append(change)
                results.append(False)
            elapsed = time.time() - started
            if time.time() < limit and (elapsed < 0.5 or not all(results)):
                _serverGameComp.AddTimer(0.25, _POLL)
                return
            failures = [c.failure() for c in changes if not c.check()]
            failures.extend(
                {"field": c.field, "requested": c.requested, "actual": None,
                 "reason": u"not applied: the dimension change did not finish in time"} for c in pending)
            state = _STATE()
            if failures and "player" in params and any(p["health"] <= 0 for p in state["players"]):
                for failure in failures:
                    if failure["field"].startswith(u"player."):
                        failure["reason"] += u" (a player is dead; respawn first)"
            reply({"state": state, "not_applied": failures})
        except Exception as e:
            reply(None, False, {"code": "GAME_EXCEPTION", "message": _U(e), "traceback": _U(traceback.format_exc())})

    _serverGameComp.AddTimer(0.25, _POLL)


def _ON_SERVER_THREAD(params, callback, work):
    """排到服务端线程执行；超过期限才轮到（游戏暂停时）就放弃，不做任何改动。"""
    if _serverGameComp is None:
        callback(None, False, {"code": "SERVER_UNAVAILABLE",
                               "message": u"This game instance has no server side (it joined another host)."})
        return
    started = time.time()
    deadline = started + float(params.get("timeout", 10.0))

    def _TASK():
        try:
            now = time.time()
            if now > deadline:
                raise _Error("TIMEOUT", u"The server thread did not run in time; nothing was executed.")
            if now < min(started + 3.0, deadline) and not _PLAYERS_SETTLED():
                _serverGameComp.AddTimer(0.05, _TASK)
                return
            work(deadline)
        except _Error as e:
            callback(None, False, {"code": e.code, "message": e.text})
        except Exception as e:
            callback(None, False, {"code": "GAME_EXCEPTION", "message": _U(e), "traceback": _U(traceback.format_exc())})

    _serverGameComp.AddTimer(0, _TASK)


def JSON_MC_COMMAND(params, callback):
    _ON_SERVER_THREAD(params, callback, lambda _: callback(_RUN_COMMANDS(params)))


def JSON_MC_WORLD(params, callback):
    def _WORK(deadline):
        if params.get("op") == u"set":
            _SET_WORLD(params["values"], deadline, callback)
        else:
            callback(_STATE())

    _ON_SERVER_THREAD(params, callback, _WORK)
