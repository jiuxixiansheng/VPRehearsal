"""Editor-only cast management for YuYan_Total."""

import time

import unreal

import yy_lab_blocking as blocking


WIDGET = "/Game/Developers/SZA/VPStage/Tools/EUW_YY_Performers"
TOOLS_MENU = "LevelEditor.MainMenu.Tools"
ENTRY = "VPRehearsalPerformers"
TITLE = "虚拍演员设置"
_ACCENT = (0.20, 0.80, 0.85)
_MUTED = (0.53, 0.61, 0.71)
_WARNING = (1.0, 0.46, 0.25)

_panel = None
_watch_handle = globals().get("_watch_handle")
_next_check = 0.0


@unreal.uclass()
class YYPerformerClickProxy(unreal.Object):
    """A transient receiver kept alive by the panel, including across PIE garbage collection."""

    @unreal.ufunction()
    def handle_click(self):
        if _panel:
            binding = _panel.actions.get(self.get_path_name())
            if binding:
                binding[1]()


def _color(rgb):
    return unreal.SlateColor(specified_color=unreal.LinearColor(*rgb, 1))


def _text(parent, caption, size=11, color=None, bottom=0):
    label = unreal.new_object(unreal.TextBlock, outer=parent)
    font = label.get_editor_property("font")
    font.set_editor_property("size", float(size))
    label.set_font(font)
    label.set_text(caption)
    label.set_auto_wrap_text(True)
    if color:
        label.set_color_and_opacity(_color(color))
    parent.add_child(label).set_padding(unreal.Margin(0, 0, 0, bottom))
    return label


def _actions(parent):
    row = unreal.new_object(unreal.WrapBox, outer=parent)
    row.set_inner_slot_padding(unreal.Vector2D(6, 6))
    parent.add_child(row)
    return row


def _button(row, caption, tip, action, bindings, tint=None, enabled=True):
    button = unreal.new_object(unreal.Button, outer=row)
    label = _text(button, caption, 11, (0.025, 0.035, 0.045))
    label.get_editor_property("slot").set_padding(unreal.Margin(10, 5, 10, 5))
    label.set_auto_wrap_text(False)
    if tint:
        button.set_background_color(unreal.LinearColor(*tint, 1))
    button.set_tool_tip_text(tip)
    button.set_is_enabled(enabled)
    receiver = unreal.new_object(YYPerformerClickProxy)
    bindings[receiver.get_path_name()] = (receiver, action)
    button.on_clicked.add_function(receiver, "handle_click")
    row.add_child(button)


def _actor_name(actor):
    return actor.get_actor_label() if actor and unreal.SystemLibrary.is_valid(actor) else ""


def _in_play():
    return unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).is_in_play_in_editor()


class PerformerPanel:
    """Keep only UI paths, strings and pair IDs between events, never actors or worlds."""

    def __init__(self, widget):
        self.actions = {}
        self.widget_path = widget.get_path_name()
        host = widget.get_editor_property("SettingsHost")
        host.clear_children()
        body = unreal.new_object(unreal.VerticalBox, outer=host)
        host.add_child(body).set_padding(unreal.Margin(16, 14, 16, 16))
        _text(body, TITLE, 18, bottom=8)
        _text(body, "在世界大纲中选中虚拟场景里的演员。支持多选，摄影棚副本会自动生成。", 11, _MUTED, 10)
        self.selection = _text(body, "", 11, _ACCENT, 8).get_path_name()
        bar = _actions(body)
        _button(bar, "添加所选演员", "将当前选择加入同步列表", self.add_selected, self.actions, _ACCENT)
        _button(bar, "重新同步", "刷新演员模型和材质，补建缺失的摄影棚副本", self.refresh, self.actions)
        self.header_actions = dict(self.actions)
        body.add_child(unreal.new_object(unreal.Spacer, outer=body)).set_padding(unreal.Margin(0, 10, 0, 0))
        self.status = _text(body, "", 10, _MUTED, 14).get_path_name()
        self.heading = _text(body, "", 13, bottom=8).get_path_name()
        rows = unreal.new_object(unreal.VerticalBox, outer=body)
        body.add_child(rows)
        self.rows = rows.get_path_name()
        _text(body, "替换时，先在世界大纲选中新演员。移除只清理受管理的棚内副本，保留虚拟场景原件。", 10, _MUTED, 4)
        _text(body, "修改完成后，请保存相关关卡。", 10, _MUTED)
        self._signature = None
        self._selected = None
        self._list_error = None
        self.update()

    def _message(self, message, error=False):
        label = unreal.find_object(None, self.status)
        label.set_text(message)
        label.set_color_and_opacity(_color(_WARNING if error else _ACCENT))

    def _row(self, rows, index, pair_id, source, target):
        card = unreal.new_object(unreal.Border, outer=rows)
        card.set_brush_color(unreal.LinearColor(0.038, 0.050, 0.064, 1))
        rows.add_child(card).set_padding(unreal.Margin(0, 0, 0, 9))
        block = unreal.new_object(unreal.VerticalBox, outer=card)
        card.add_child(block).set_padding(unreal.Margin(11, 9, 11, 11))
        _text(block, f"{index:02d}    {source or '原件缺失'}", 12, _ACCENT if source else _WARNING, 4)
        _text(block, "摄影棚    " + (target or "副本缺失，请重新同步"), 10, _MUTED if target else _WARNING, 10)
        bar = _actions(block)
        _button(bar, "选原件", "选中虚拟场景中的原件", lambda: self.select(pair_id, "source"), self.actions, enabled=bool(source))
        _button(bar, "选副本", "选中摄影棚中的副本", lambda: self.select(pair_id, "target"), self.actions, enabled=bool(target))
        _button(bar, "替换", "使用世界大纲中选中的一个新演员替换本行", lambda: self.replace_selected(pair_id), self.actions)
        _button(bar, "移除", "停止同步并移除对应的棚内副本，保留原件", lambda: self.remove(pair_id), self.actions, (1, 0.56, 0.43))

    def update(self):
        if _in_play():
            return
        actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
        selected = actors.get_selected_level_actors()
        summary = f"当前选中 {len(selected)} 个对象" if len(selected) != 1 else f"当前选中    {_actor_name(selected[0])}"
        if summary != self._selected:
            unreal.find_object(None, self.selection).set_text(summary)
            self._selected = summary
        try:
            signature = tuple(
                (p["id"], _actor_name(p["source"]), _actor_name(p["target"])) for p in blocking.list_pairs()
            )
            error = None
        except Exception as exc:
            signature = ()
            error = str(exc)
        if error != self._list_error:
            self._message(error or "", bool(error))
            self._list_error = error
        if signature == self._signature:
            return
        rows = unreal.find_object(None, self.rows)
        rows.clear_children()
        self.actions = dict(self.header_actions)
        unreal.find_object(None, self.heading).set_text(f"演员列表    {len(signature)}")
        if not signature:
            _text(rows, "尚未添加演员", 11, _MUTED, 12)
        for i, data in enumerate(signature, 1):
            self._row(rows, i, *data)
        self._signature = signature

    def _perform(self, operation):
        try:
            if _in_play():
                raise ValueError("请先退出播放，再调整演员。")
            message = operation()
            self.update()
            if not self._list_error:
                self._message(message)
        except Exception as exc:
            self._message(str(exc), error=True)
            unreal.log_warning(f"虚拍演员设置  {exc}")

    def add_selected(self):
        def add():
            selected = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_selected_level_actors()
            if not selected:
                raise ValueError("请先在世界大纲中选中要添加的演员。")
            blocking.add_actors(list(selected))
            return "已更新演员列表和棚内副本。"

        self._perform(add)

    def replace_selected(self, pair_id):
        def replace():
            selected = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_selected_level_actors()
            if len(selected) != 1:
                raise ValueError("请只选中一个新演员，再点击需要替换的行。")
            blocking.replace_actor(pair_id, selected[0])
            return "已替换演员，旧原件仍保留在虚拟场景中。"

        self._perform(replace)

    def remove(self, pair_id):
        def remove_pair():
            blocking.remove_actor(pair_id)
            return "已移除同步关系并保留原件。"

        self._perform(remove_pair)

    def refresh(self):
        def sync():
            blocking.refresh()
            return "已重新同步摄影棚副本。"

        self._perform(sync)

    def select(self, pair_id, side):
        def pick():
            pair = next((p for p in blocking.list_pairs() if p["id"] == pair_id), None)
            actor = pair[side] if pair else None
            if not _actor_name(actor):
                raise ValueError("找不到该演员，请检查场景并重新同步。")
            unreal.get_editor_subsystem(unreal.EditorActorSubsystem).set_selected_level_actors([actor])
            return "已选中对象。在视口按 F 可聚焦。"

        self._perform(pick)


def _attach(widget):
    global _panel
    if not widget:
        _panel = None
    elif (_panel is None or _panel.widget_path != widget.get_path_name()
          or not widget.get_editor_property("SettingsHost").get_children_count()):
        _panel = PerformerPanel(widget)
    else:
        _panel.update()
    return _panel


def open_panel():
    blueprint = unreal.load_asset(WIDGET)
    if not blueprint:
        unreal.log_error("缺少虚拍演员设置面板资源。")
        return None
    subsystem = unreal.get_editor_subsystem(unreal.EditorUtilitySubsystem)
    return _attach(subsystem.spawn_and_register_tab(blueprint))


def _watch(_delta):
    """Support restored tabs, direct EUW launches and selection/undo changes."""
    global _next_check
    now = time.monotonic()
    if now < _next_check:
        return
    _next_check = now + 0.5
    if _in_play():
        return
    blueprint = unreal.find_object(None, WIDGET + ".EUW_YY_Performers")
    if blueprint:
        subsystem = unreal.get_editor_subsystem(unreal.EditorUtilitySubsystem)
        _attach(subsystem.find_utility_widget_from_blueprint(blueprint))


def register_menu():
    global _watch_handle
    menus = unreal.ToolMenus.get()
    if menus is None or not menus.is_menu_registered(TOOLS_MENU):
        return
    menu = menus.extend_menu(TOOLS_MENU)
    menus.remove_entry(TOOLS_MENU, "VPRehearsal", ENTRY)
    entry = unreal.ToolMenuEntry(name=ENTRY, type=unreal.MultiBlockType.MENU_ENTRY)
    entry.set_label(TITLE)
    entry.set_tool_tip("指定虚拟场景的演员，管理摄影棚副本与站位同步")
    entry.set_string_command(unreal.ToolMenuStringCommandType.PYTHON, "",
                             "import yy_performer_panel; yy_performer_panel.open_panel()")
    menu.add_menu_entry("VPRehearsal", entry)
    menus.refresh_all_widgets()
    if _watch_handle is not None:
        unreal.unregister_slate_post_tick_callback(_watch_handle)
    _watch_handle = unreal.register_slate_post_tick_callback(_watch)
