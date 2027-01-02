"""用导入过的手机版测试工具验证通用设置。只操作自己创建的后台 full 会话。

python3 tests/macos_settings_test.py build/tools/mcdk/mcdk [3.11.100.303923]
"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid


# 不依赖实际的 MOD。两个脚本根、两个命名空间，用相同的控件名。
MAIN = """from mod.common.mod import Mod

@Mod.Binding(name={name!r}, version='1.0.0')
class Entry(object):
    @Mod.InitClient()
    def init(self):
        import mod.client.extraClientApi as api
        api.RegisterSystem({name!r}, 'Client', '{name}Scripts.client.Client')
"""

CLIENT = """import mod.client.extraClientApi as api

class Client(api.GetClientSystemCls()):
    def __init__(self, namespace, system_name):
        super(Client, self).__init__(namespace, system_name)
        self.name = namespace
        self.events = []
        self.ListenForEvent(api.GetEngineNamespace(), api.GetEngineSystemName(), 'UiInitFinished', self, self.ready)

    def ready(self, event):
        self.window = api.GetEngineCompFactory().CreateNeteaseWindow(api.GetLevelId())
        self.settings = self.window.RegisterSettingInst(self.name, self.name, 'textures/ui/icon_setting')
        s = self.settings
        s.Clear()
        s.AddDropDown('mode', 'Mode', ['First', 'Second'], self.changed, 0, 'First')
        s.AddToggle('enabled', 'Enabled', self.changed, 1, False)
        s.AddSlider('amount', 'Amount', 10, self.changed, 2, 3)
        s.AddInput('note', 'Note', self.changed, 3, 'hello')
        s.AddButton('button', 'Action', 'Click', self.changed, 4)
        s.AddText('label', 'Label', 5)

    def changed(self, key, value):
        self.events.append((key, value))
"""

PREAMBLE = """import mod.client.extraClientApi as api
a, b = [api.GetSystem(n, 'Client') for n in ('TestA', 'TestB')]
"""

SCREEN = 'netease_general_setting.setting_screen'


def pack(root, name):
    folder = root / name
    scripts = folder / (name + 'Scripts')
    scripts.mkdir(parents=True)
    header = dict(name=name, description=name, version=[1, 0, 0], min_engine_version=[1, 18, 0], uuid=str(uuid.uuid4()))
    module = dict(type='data', version=[1, 0, 0], uuid=str(uuid.uuid4()))
    (folder / 'manifest.json').write_text(json.dumps(dict(format_version=2, header=header, modules=[module])))
    (scripts / '__init__.py').touch()
    (scripts / 'modMain.py').write_text(MAIN.format(name=name))
    (scripts / 'client.py').write_text(CLIENT)


def exercise(mcdk, project, version):
    name = 'settings-' + uuid.uuid4().hex[:10]

    def run(*args):
        proc = subprocess.run([mcdk, *args], cwd=project, capture_output=True, timeout=130, text=True)
        if proc.returncode:
            raise RuntimeError(proc.stderr or proc.stdout)
        return json.loads(proc.stdout)

    def call(tool, **args):
        result = run('call', '--session', name, tool, '--args', json.dumps(args))
        text = result['content'][0]['text']
        if result.get('isError'):
            raise RuntimeError(text)
        return text

    def client(code):
        reply = call('execute_code', is_client=True, code=PREAMBLE + code)
        return json.loads(reply.split('Return value JSON:', 1)[1])

    def inspect(cmd):
        return json.loads(call('jsonui_debugger', cmd=cmd))['data']

    def wait_for(screen):
        end = time.monotonic() + 6
        while time.monotonic() < end:
            if client('top = api.GetTopUINode()\n_result = top.GetScreenName() if top else None') == screen:
                return
            time.sleep(0.1)
        raise RuntimeError('Did not reach ' + screen)

    def pause_and_open():
        def send(step):
            call('mc_input', op='/run', args=dict(delivery='post', steps=[step, dict(do='wait', ms=450)]))

        send(dict(do='key', keys='esc'))
        wait_for('pause.pause_screen')
        root = inspect('/overview --screen=pause.pause_screen')['screen_overviews'][0]['suggested_root']
        visible = []
        for control in ('general_setting_button', 'component_button'):
            query = '/find pause.pause_screen %s %s --type=Button --depth=20 --max-nodes=1500' % (root, control)
            visible.extend(row for row in inspect(query)['matches'] if row['name'] == control and row['visible'])
        assert [r['name'] for r in visible] == ['general_setting_button'], visible
        rect = visible[0]['computed']
        canvas = client('_result = list(api.GetEngineCompFactory().CreateGame(api.GetLevelId()).GetScreenSize())')
        point = [(x + w / 2) / total for x, w, total in zip(rect['global_position'], rect['size'], canvas)]
        send(dict(do='click', at=point))
        wait_for(SCREEN)

    def registrations():
        return client("""_result = [
    [x.settings is x.window.GetSettingInst(x.name),
     x.settings is x.window.RegisterSettingInst(x.name, x.name, 'textures/ui/icon_setting'),
     len(x.settings.GetFormatData()['settings'])] for x in (a, b)]
""")

    pack(project, 'TestA')
    pack(project, 'TestB')
    config = dict(included_mod_dirs=['./'], world_folder_name='settings', world_name='Settings',
                  include_debug_mod=True, auto_join_game=True, mcp_server_config={'enabled': True, 'server_ip': '127.0.0.1'})
    if version:
        config['macos_game_version'] = version
    (project / '.mcdev.json').write_text(json.dumps(config))
    run('run', '--detach', '--background', '--session', name, '--lane', 'full')
    try:
        ready = run('wait', '--session', name)
        wait_for('hud.hud_screen')
        assert registrations() == [[True, True, 6]] * 2
        values = client("""s = a.settings
s.SetToggleValue('enabled', True).SetSliderValue('amount', 7).SetInputValue('note', 'saved')
s.SetText('label', 'Updated').SetButtonText('button', 'Done')
_result = [s.GetToggleValue('enabled'), s.GetSliderValue('amount'), s.GetInputValue('note'),
           s.GetText('label'), s.GetButtonText('button'), b.settings.GetToggleValue('enabled')]
""")
        assert values == [True, 7, 'saved', 'Updated', 'Done', False], values
        assert client('_result = a.window.OpenSettingUI()')
        wait_for(SCREEN)
        assert client('_result = a.window.CloseSettingUI()')
        wait_for('hud.hud_screen')
        pause_and_open()
        overview = inspect('/overview --screen=top')['screen_overviews'][0]
        assert overview['screen'] == SCREEN and overview['suggested_root'] == '/image', overview
        # 当前页和另一页同时写值。只允许当前页收到可见控件的回调。
        values = client("""current = api.GetTopUINode()._getSettingInst()
active, other = (a, b) if a.settings is current else (b, a)
current.SetText('label', 'NewLabel').SetInputValue('note', 'NewNote').SetButtonText('button', 'NewButton')
other.settings.SetDropDownValue('mode', 'Second')
before = current.GetDropDownValue('mode')
current.SetDropDownValue('mode', 'Second')
other.settings.SetDropDownValue('mode', 'First')
_result = [before, current.GetDropDownValue('mode'), other.settings.GetDropDownValue('mode'),
           [v for k, v in other.events if k == 'mode']]
""")
        assert values == ['First', 'Second', 'First', []], values
        # 数据写入成功和屏幕上的控件刷新是两件事，检查实际显示的文字。
        end = time.monotonic() + 5
        while True:
            labels = client("""import gui
from mod.client.ui.controls.UIControlType import UIControlType
node = api.GetTopUINode()
name = node.GetScreenName()
# 3.10 返回相对于 /image 的路径，3.11 已经带上 /image。
paths = [p if p.startswith('/image/') else '/image' + p for p in node.GetAllChildrenPath('/image')]
_result = [gui.get_text(name, path) for path in paths
           if gui.get_control_def_type(name, path) == UIControlType.Label and gui.get_visible(name, path)]
""")
            if {'Second', 'NewLabel', 'NewNote', 'NewButton'}.issubset(labels):
                break
            if time.monotonic() >= end:
                raise RuntimeError('The selected page did not refresh: %r' % labels)
            time.sleep(0.1)
        client("a.settings.SetInputValue('note', 'saved')\n_result = True")
        assert client('_result = a.window.CloseSettingUI()')
        wait_for('pause.pause_screen')
        call('reload_game')
        run('wait', '--session', name, '--after', str(ready['readyCount']))
        wait_for('hud.hud_screen')
        assert registrations() == [[True, True, 6]] * 2
        assert client("_result = a.settings.GetInputValue('note')") == 'saved'
        pause_and_open()
        print('General settings passed:', version or 'default engine')
    finally:
        run('stop', '--session', name)
        run('lane', 'remove', '--session', name)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='mcdk-settings-') as folder:
        exercise(Path(sys.argv[1]).resolve(), Path(folder), sys.argv[2] if len(sys.argv) > 2 else None)
