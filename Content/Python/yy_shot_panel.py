"""Editor tab for named nDisplay placements in the YuYan rehearsal map."""

import os
from pathlib import Path
import time

import unreal

import yy_shot_bookmarks as shots
from yy_performer_panel import _actions, _color, _in_play, _text, _ACCENT, _MUTED, _WARNING


WIDGET = "/Game/Developers/SZA/VPStage/Tools/EUW_YY_ShotBookmarks"
TITLE = "弧屏书签"
MENU = "LevelEditor.MainMenu.Tools"
ENTRY = "VPRehearsalShotBookmarks"

_panel = None
_watch_handle = globals().get("_watch_handle")
_next = 0.0


@unreal.uclass()
class YYShotButtonReceiver(unreal.Object):
    @unreal.ufunction()
    def handle_click(self):
        if _panel:
            binding = _panel.actions.get(self.get_path_name())
            if binding:
                _panel.run(binding[1])


def _field(parent, hint, width=None):
    box = unreal.new_object(unreal.SizeBox, outer=parent)
    if width:
        box.set_width_override(width)
    box.set_min_desired_height(29)
    parent.add_child(box)
    edit = unreal.new_object(unreal.EditableTextBox, outer=box)
    style = edit.get_editor_property("widget_style")
    style.text_style.font.size = 12
    style.foreground_color = _color((.9, .95, 1))
    style.focused_foreground_color = _color((1, 1, 1))
    style.background_color = _color((.055, .075, .1))
    style.padding = unreal.Margin(8, 5, 8, 5)
    edit.set_editor_property("widget_style", style)
    edit.set_hint_text(hint)
    box.add_child(edit)
    return edit.get_path_name()


def _get(path):
    return unreal.find_object(None, path)


def _pose_line(item):
    def triplet(values):
        return "   ".join(f"{v:.3f}".rstrip("0").rstrip(".") if abs(v) >= .0005 else "0"
                          for v in values)

    return (f"位置   {triplet(item.location)} cm      旋转   {triplet(item.rotation)} °"
            f"      缩放   {triplet(item.scale)}")


def _choose_file():
    # Only invoked by the operator, never from startup, a tick or a commandlet.
    import tkinter
    from tkinter import filedialog

    root = tkinter.Tk()
    root.withdraw()
    try:
        root.attributes("-topmost", True)
        return filedialog.asksaveasfilename(
            parent=root, title="导出弧屏书签", initialfile="弧屏书签.xlsx",
            defaultextension=".xlsx", filetypes=[("Excel 工作簿", "*.xlsx")])
    finally:
        root.destroy()


class ShotPanel:
    """Retain UI paths and primitive shot data only, so the map can unload."""

    def __init__(self, widget):
        self.widget_path = widget.get_path_name()
        self.actions = {}
        self.pending = None
        self.last_pose = None
        self.items = []
        host = widget.get_editor_property("SettingsHost")
        host.clear_children()
        body = unreal.new_object(unreal.VerticalBox, outer=host)
        host.add_child(body).set_padding(unreal.Margin(16, 12, 16, 18))
        _text(body, TITLE, 18, bottom=5)
        _text(body, "实验室   /   YY_LED_ContentRenderOrigin    ·    相对 VP_ContentRoot    ·    X   Y   Z", 10, _MUTED, 6)
        self.current = _text(body, "", 11, _ACCENT, 10).get_path_name()
        row = _actions(body)
        _text(row, "场号", 11)
        self.scene = _field(row, "例  01", 102)
        _text(row, "镜号", 11)
        self.shot = _field(row, "例  003A", 112)
        self.button(row, "保存当前弧屏", self.save, "按场号和镜号新建，保留前导零", _ACCENT)
        self.button(row, "选中弧屏", self.select, "在世界大纲和详情面板中定位实验室弧屏")
        self.button(row, "刷新", self.reload, "重新读取团队同步的书签文件")
        _text(body, " ", 6)
        bar = _actions(body)
        _text(bar, "导出位置", 11)
        self.path = _field(bar, "文件夹或 .xlsx 路径，留空时选择位置", 342)
        self.button(bar, "导出 Excel", self.export, "导出全部书签的场镜号及可粘贴的 Transform", (0.36, 0.84, 0.64))
        self.button(bar, "另存为…", lambda: self.export(True), "选择文件夹和 Excel 文件名")
        _text(body, " ", 6)
        self.status = _text(body, "", 11, _MUTED, 8).get_path_name()
        self.heading = _text(body, "", 13, bottom=7).get_path_name()
        self.static = dict(self.actions)
        rows = unreal.new_object(unreal.VerticalBox, outer=body)
        body.add_child(rows)
        self.rows = rows.get_path_name()
        _text(body, "切换只恢复弧屏的相对变换。保存关卡后可保留下次打开的状态。", 10, _MUTED, 5)
        _text(body, "复制 Excel 的 B 列单元格，在目标 nDisplay 的 Transform 标题上按 Shift + 左键粘贴。", 10, _MUTED)
        self.reload()
        self.update()

    def button(self, row, label, callback, tooltip, tint=None):
        button = unreal.new_object(unreal.Button, outer=row)
        text = _text(button, label, 11, (0.025, 0.035, 0.045))
        text.set_auto_wrap_text(False)
        text.get_editor_property("slot").set_padding(unreal.Margin(10, 5, 10, 5))
        if tint:
            button.set_background_color(unreal.LinearColor(*tint, 1))
        button.set_tool_tip_text(tooltip)
        receiver = unreal.new_object(YYShotButtonReceiver)
        self.actions[receiver.get_path_name()] = (receiver, callback)
        button.on_clicked.add_function(receiver, "handle_click")
        row.add_child(button)

    def message(self, value, warning=False):
        label = _get(self.status)
        label.set_text(value)
        label.set_color_and_opacity(_color(_WARNING if warning else _ACCENT))

    def run(self, callback):
        try:
            if _in_play():
                raise ValueError("请先退出播放。")
            notice = callback()
            self.update()
            if notice:
                self.pending = None
                self.message(notice)
        except Exception as exc:
            self.pending = None
            self.message(str(exc), True)

    def update(self):
        try:
            current = shots.capture("-", "-")
            matches = [s.label for s in self.items
                       if s.transform().is_near_equal(current.transform(), .001, 1e-6, 1e-6)]
            prefix = matches[0] if matches else "当前"
            line = prefix + "    " + _pose_line(current)
        except Exception as exc:
            line = str(exc)
        if line != self.last_pose:
            _get(self.current).set_text(line)
            self.last_pose = line

    def reload(self):
        self.pending = None
        self.items, errors = shots.read_all()
        _get(self.heading).set_text(f"场镜列表    {len(self.items)}")
        rows = _get(self.rows)
        rows.clear_children()
        self.actions = dict(self.static)
        if not self.items:
            _text(rows, "还没有书签。调整实验室弧屏，填写场号和镜号后保存。", 11, _MUTED, 14)
        for item in self.items:
            box = unreal.new_object(unreal.Border, outer=rows)
            box.set_brush_color(unreal.LinearColor(0.035, 0.050, 0.068, 1))
            rows.add_child(box).set_padding(unreal.Margin(0, 0, 0, 8))
            block = unreal.new_object(unreal.VerticalBox, outer=box)
            box.add_child(block).set_padding(unreal.Margin(11, 9, 11, 9))
            row = _actions(block)
            _text(row, item.label + "    ", 12, _ACCENT)
            self.button(row, "切换", lambda s=item: self.apply(s), "恢复弧屏位置、旋转与缩放", _ACCENT)
            self.button(row, "更新", lambda s=item: self.change(s, False), "用当前弧屏覆盖这条书签，需二次确认")
            self.button(row, "删除", lambda s=item: self.change(s, True), "只删除该书签，需二次确认", (1, .55, .42))
            _text(block, _pose_line(item), 10, _MUTED)
        self.message(f"无法读取 {len(errors)} 条。{errors[0]}" if errors else "", bool(errors))

    def confirm(self, key, prompt):
        now = time.monotonic()
        if self.pending and self.pending[0] == key and self.pending[1] > now:
            self.pending = None
            return True
        self.message(prompt + " 请在 8 秒内再点一次确认。", True)
        self.pending = key, now + 8
        return False

    def select(self):
        shots.select_origin()
        return "已选中实验室弧屏，可在详情面板调整 Transform。"

    def save(self):
        item = shots.save(str(_get(self.scene).get_text()), str(_get(self.shot).get_text()))
        self.reload()
        _get(self.shot).set_text("")
        return f"已保存  {item.label}"

    def apply(self, item):
        shots.apply(item)
        return f"已切换到  {item.label}    ·    Ctrl + Z 可撤销位置变更"

    def change(self, item, delete):
        action = "删除" if delete else "更新"
        if not self.confirm((action, item), f"将{action}  {item.label}。"):
            return
        if delete:
            shots.remove(item)
        else:
            shots.save(item.scene, item.shot, previous=item)
        self.reload()
        return f"已{action}  {item.label}"

    def export(self, choose=False):
        if choose:
            self.pending = None
        if not self.items:
            raise ValueError("请先保存书签，或刷新列表。")
        text = str(_get(self.path).get_text()).strip().strip('"')
        choose = choose or not text
        if choose:
            text = _choose_file()
            if not text:
                return "已取消导出。"
        path = Path(os.path.expandvars(text)).expanduser()
        if not path.is_absolute():
            raise ValueError("请输入完整路径，或点击「另存为…」。")
        if path.is_dir():
            path /= "弧屏书签.xlsx"
        if not path.suffix:
            path = path.with_suffix(".xlsx")
        if not path.parent.is_dir():
            raise ValueError("保存目录不存在，请选择已有文件夹。")
        if path.exists() and not choose and not self.confirm(("export", path), f"将覆盖 {path.name}。"):
            return
        count = shots.export(path)
        _get(self.path).set_text(str(path))
        return f"已导出 {count} 条   {path}"


def _attach(widget):
    global _panel
    if not widget:
        _panel = None
    elif (_panel is None or _panel.widget_path != widget.get_path_name()
          or not widget.get_editor_property("SettingsHost").get_children_count()):
        _panel = ShotPanel(widget)
    else:
        _panel.update()
    return _panel


def open_panel():
    bp = unreal.load_asset(WIDGET)
    if not bp:
        raise RuntimeError("缺少 EUW_YY_ShotBookmarks 编辑器面板。")
    return _attach(unreal.get_editor_subsystem(unreal.EditorUtilitySubsystem).spawn_and_register_tab(bp))


def _watch(_delta):
    global _next
    if time.monotonic() < _next:
        return
    _next = time.monotonic() + .4
    if _in_play():
        return
    bp = unreal.find_object(None, WIDGET + ".EUW_YY_ShotBookmarks")
    if bp:
        subsystem = unreal.get_editor_subsystem(unreal.EditorUtilitySubsystem)
        panel = _attach(subsystem.find_utility_widget_from_blueprint(bp))
        if panel and panel.pending and panel.pending[1] <= time.monotonic():
            panel.pending = None
            panel.message("确认已超时，未更改文件。")


def register_menu():
    global _watch_handle
    menus = unreal.ToolMenus.get()
    if not menus or not menus.is_menu_registered(MENU):
        return
    menu = menus.extend_menu(MENU)
    menus.remove_entry(MENU, "VPRehearsal", ENTRY)
    entry = unreal.ToolMenuEntry(name=ENTRY, type=unreal.MultiBlockType.MENU_ENTRY)
    entry.set_label(TITLE)
    entry.set_tool_tip("按场号和镜号保存实验室弧屏变换，切换书签或导出 Excel")
    entry.set_string_command(unreal.ToolMenuStringCommandType.PYTHON, "",
                             "import yy_shot_panel; yy_shot_panel.open_panel()")
    menu.add_menu_entry("VPRehearsal", entry)
    menus.refresh_all_widgets()
    if _watch_handle is not None:
        unreal.unregister_slate_post_tick_callback(_watch_handle)
    _watch_handle = unreal.register_slate_post_tick_callback(_watch)
