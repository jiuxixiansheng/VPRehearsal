"""Editor controls for the rehearsal stage and its VR Preview."""

import os
from pathlib import Path
import time
from dataclasses import dataclass

import unreal
import vp_shot_capture as shots


WIDGET = "/Game/Developers/SZA/VPStage/Tools/EUW_YY_PreviewQuality"
QUALITY_ACTOR_CLASS = (
    "/Game/Developers/SZA/VPStage/LED/BP_YY_VRPreviewQuality.BP_YY_VRPreviewQuality_C"
)
CONTROLLER_CLASS = (
    "/Game/Developers/SZA/VPStage/LED/BP_YY_LeftControllerCamera.BP_YY_LeftControllerCamera_C"
)
LENS_PROPERTIES = ("LensPreset1", "LensPreset2", "LensPreset3")
DEFAULT_LENSES = (35.0, 50.0, 85.0)
LENS_MIN, LENS_MAX = 17, 120
RIG_PACKAGE = "/Game/Developers/SZA/VPStage/LED/YY_LED_Rig"
TOOLS_MENU = "LevelEditor.MainMenu.Tools"
MENU_NAME = "VPRehearsalPreviewQuality"
AA_OPTIONS = {"关闭": 0, "FXAA": 1, "TAA": 2, "TSR": 4}
# UE's CineCamera already de-squeezes this full gate. Match its output,
# keeping the entire image behind the 2.39 framing guides on the monitor.
GATE_WIDTH, GATE_HEIGHT = 2799, 1922
SQUEEZE = 1.5
MONITOR_ASPECT = GATE_WIDTH * SQUEEZE / GATE_HEIGHT
# Even dimensions after CineCapture's truncation, within 0.001 of its aspect
# ratio and near the pixel budget of each previous quality level.
MONITOR_WIDTHS = (568, 826, 1158, 1560, 1966)
LEGACY_WIDTHS = {
    old: current
    for widths in (
        (480, 640, 960, 1280, 1600),
        (470, 658, 940, 1269, 1598),
        (472, 670, 938, 1270, 1602),
    )
    for old, current in zip(widths, MONITOR_WIDTHS)
}

_panel = None
_restore_callback = None


def _monitor_height(width):
    return int(width / MONITOR_ASPECT)


@dataclass(frozen=True)
class PreviewSettings:
    headset_percent: int
    anti_aliasing: str
    wall_percent: int
    monitor_width: int
    # Quality-only presets and callers leave the current lens choices untouched.
    lens_presets: tuple[float, float, float] | None = None

    def validate(self):
        if not 50 <= self.headset_percent <= 120:
            raise ValueError("头显渲染比例请输入 50 至 120。")
        if not 10 <= self.wall_percent <= 35:
            raise ValueError("弧屏预览比例请输入 10 至 35。")
        width = LEGACY_WIDTHS.get(self.monitor_width, self.monitor_width)
        if self.anti_aliasing not in AA_OPTIONS or width not in MONITOR_WIDTHS:
            raise ValueError("请从菜单选择抗锯齿方式和手持监视器分辨率。")
        if self.lens_presets is not None and (
            len(self.lens_presets) != len(LENS_PROPERTIES)
            or not all(LENS_MIN <= mm <= LENS_MAX for mm in self.lens_presets)
        ):
            raise ValueError(f"请输入三个焦距，每个焦距应在 {LENS_MIN} 至 {LENS_MAX} mm 之间。")


PRESETS = {
    "流畅": PreviewSettings(65, "TAA", 16, MONITOR_WIDTHS[0]),
    "均衡": PreviewSettings(80, "TAA", 25, MONITOR_WIDTHS[2]),
    "清晰": PreviewSettings(100, "TSR", 30, MONITOR_WIDTHS[3]),
}


def _find_stage():
    subsystem = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    game_world = subsystem.get_game_world()
    world = game_world or subsystem.get_editor_world()
    if world is None:
        raise ValueError("请先打开预演关卡 YuYan_Total。")
    if game_world and not unreal.HeadMountedDisplayFunctionLibrary.is_head_mounted_display_enabled():
        raise ValueError("请退出普通播放，或从 VR Preview 调整这些设置。")
    stage = next(
        (a for a in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.DisplayClusterRootActor)
         if a.get_actor_label() == "YY_LED_Screen"),
        None,
    )
    camera = next(
        (a for a in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.CineCameraActor)
         if a.get_actor_label() == "YY_LED_CineCamera"),
        None,
    )
    quality_class = unreal.load_class(None, QUALITY_ACTOR_CLASS)
    quality = unreal.GameplayStatics.get_actor_of_class(world, quality_class) if quality_class else None
    controller_class = unreal.load_class(None, CONTROLLER_CLASS)
    controller = unreal.GameplayStatics.get_actor_of_class(world, controller_class) if controller_class else None
    capture = camera.get_component_by_class(unreal.CineCaptureComponent2D) if camera else None
    if not (stage and quality and controller and capture and capture.get_editor_property("texture_target")):
        raise ValueError("当前关卡缺少弧屏、手持监视器或预演控制器。请打开 YuYan_Total。")
    return world, bool(game_world), stage, quality, camera, capture, controller


def read_settings():
    _, in_vr, stage, quality, _, capture, controller = _find_stage()
    if in_vr and quality.get_editor_property("QualityApplied"):
        aa = unreal.SystemLibrary.get_console_variable_int_value("r.AntiAliasingMethod")
        headset = round(unreal.SystemLibrary.get_console_variable_float_value("r.ScreenPercentage"))
    else:
        aa = int(quality.get_editor_property("VRAntiAliasingCommand").split()[-1])
        headset = int(quality.get_editor_property("VRScreenPercentageCommand").split()[-1])
    width = capture.get_editor_property("render_target_highest_dimension")
    return PreviewSettings(
        headset,
        next((label for label, value in AA_OPTIONS.items() if value == aa), "TAA"),
        round(stage.get_editor_property("preview_render_target_ratio_mult") * 100),
        LEGACY_WIDTHS.get(width, width),
        tuple(controller.get_editor_property(name) for name in LENS_PROPERTIES),
    )


def apply_settings(settings, save=False):
    settings.validate()
    world, in_vr, stage, quality, camera, capture, controller = _find_stage()
    if in_vr and save:
        raise ValueError("请退出 VR Preview 后再保存为关卡默认。")
    command_screen = f"r.ScreenPercentage {settings.headset_percent}"
    command_aa = f"r.AntiAliasingMethod {AA_OPTIONS[settings.anti_aliasing]}"
    quiet = unreal.PropertyAccessChangeNotifyMode.NEVER
    target = capture.get_editor_property("texture_target")
    width = LEGACY_WIDTHS.get(settings.monitor_width, settings.monitor_width)

    def update_rig():
        stage.set_editor_property("preview_max_texture_dimension", 4096, quiet)
        stage.set_editor_property("preview_render_target_ratio_mult", settings.wall_percent / 100, quiet)
        capture.set_editor_property("render_target_highest_dimension", width, quiet)
        quality.set_editor_property("VRScreenPercentageCommand", command_screen, quiet)
        quality.set_editor_property("VRAntiAliasingCommand", command_aa, quiet)
        if settings.lens_presets is not None:
            for name, mm in zip(LENS_PROPERTIES, settings.lens_presets):
                controller.set_editor_property(name, float(mm), quiet)

    if not in_vr:
        package = stage.get_outermost()
        if package.get_name() != RIG_PACKAGE or controller.get_outermost() != package:
            raise ValueError("当前弧屏或摄影机控制器不在预演 Rig 子关卡中。")
        with unreal.ScopedEditorTransaction("Adjust VP Preview Quality and Lens Presets"):
            for obj in (stage, quality, camera, capture, target, controller):
                obj.modify()
            update_rig()
            target.set_editor_property("size_x", width)
            target.set_editor_property("size_y", _monitor_height(width))
        if save:
            if not unreal.EditorAssetLibrary.save_loaded_asset(target, False):
                raise ValueError("手持监视器纹理保存失败，调整仍在编辑器中。")
            if not unreal.EditorLoadingAndSavingUtils.save_packages([package], False):
                raise ValueError("预演 Rig 保存失败，调整仍在编辑器中。")
        return "已保存为关卡默认。" if save else "已应用。头显参数将在下次进入 VR Preview 时生效。"

    update_rig()
    if quality.get_editor_property("QualityApplied"):
        unreal.SystemLibrary.execute_console_command(world, command_screen)
        unreal.SystemLibrary.execute_console_command(world, command_aa)
    return "已应用到本次 VR Preview。"


class PreviewPanel:
    def __init__(self, widget):
        self.widget = widget
        host = widget.get_editor_property("SettingsHost")
        host.clear_children()
        self.body = unreal.new_object(unreal.VerticalBox, outer=host)
        host.add_child(self.body).set_padding(unreal.Margin(18, 14, 18, 16))

        title = self._text("虚拍预览与焦距", size=19)
        self._add(title, 12)
        self._add(self._text("右手 A 键循环焦距 (mm)"), 4)
        lens_row = self._row()
        self.lenses = []
        for mm in DEFAULT_LENSES:
            control = self._spin_box(LENS_MIN, LENS_MAX, decimals=1)
            control.set_value(mm)
            slot = lens_row.add_child(control)
            slot.set_size(unreal.SlateChildSize())
            slot.set_padding(unreal.Margin(0, 0, 6, 0))
            self.lenses.append(control)
        hint = self._text(f"从左到右切换，范围 {LENS_MIN}–{LENS_MAX} mm。左手 X / Y 可连续变焦。", size=10)
        hint.set_auto_wrap_text(True)
        self._add(hint, 16)
        self._add(self._text("清晰度预设"), 4)
        presets = self._row()
        for name, settings in PRESETS.items():
            self._button(presets, name, self._preset_action(settings))

        self.headset = self._number("头显渲染比例 (%)", 50, 120)
        self.aa = self._choice("头显抗锯齿", tuple(AA_OPTIONS))
        self.wall = self._number("弧屏预览比例 (%)", 10, 35)
        self.monitor = self._choice(
            f"手持监视器 · {SQUEEZE}× 还原 ({MONITOR_ASPECT:.4f}:1)",
            tuple(self._monitor_label(w) for w in MONITOR_WIDTHS),
        )

        guides = self._text("上下灰色遮幅之间为 2.39:1 成片范围，导出保留完整画面。", size=10)
        guides.set_auto_wrap_text(True)
        self._add(guides, 8)

        actions = self._row()
        self._button(actions, "应用", self.apply)
        self._button(actions, "保存为关卡默认", self.save)
        self._button(actions, "读取当前", self.refresh)
        self.status = self._text("", size=11)
        self.status.set_auto_wrap_text(True)
        self._add(self.status, 8)
        self.refresh()
        self._capture_section()

    def _capture_section(self):
        self.saved_dir = Path(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir()))
        self._add(self._text("机位导出", size=17), 6)
        hint = self._text("VR 中按一次左手扳机，同时保存摄影机画面和俯视图两张 PNG。已有机位自动跳过。", size=11)
        hint.set_auto_wrap_text(True)
        self._add(hint, 10)

        self._add(self._text("输出目录  ·  留空使用项目 Saved/VPShots"), 4)
        path_row = self._row()
        self.output_dir = self._field("Saved/VPShots")
        path_row.add_child(self.output_dir).set_size(unreal.SlateChildSize())
        self._button(path_row, "浏览…", self._browse_output)

        ids = self._row()
        self.scene = self._field("01")
        self.shot = self._field("001")
        self.first_take = self._spin_box(1, shots.MAX_TAKE)
        for label, field in (("场号", self.scene), ("镜号", self.shot), ("起始机位", self.first_take)):
            column = unreal.new_object(unreal.VerticalBox, outer=ids)
            slot = ids.add_child(column)
            slot.set_size(unreal.SlateChildSize())
            slot.set_padding(unreal.Margin(0, 0, 6, 0))
            column.add_child(self._text(label, size=11)).set_padding(unreal.Margin(0, 0, 0, 4))
            column.add_child(field)

        options = self._row()
        self.focal = unreal.new_object(unreal.CheckBox, outer=options)
        self.focal.add_child(self._text("  图片显示焦距", size=11))
        options.add_child(self.focal).set_padding(unreal.Margin(0, 0, 14, 0))
        self._button(options, "读取弧屏书签", self._read_shot)
        actions = self._row()
        self._button(actions, "保存导出设置", self._save_capture)
        self._button(actions, "打开输出文件夹", self._open_output)
        self.capture_status = self._text("导出设置只保存在本机，修改后请点击「保存导出设置」。", size=10)
        self.capture_status.set_auto_wrap_text(True)
        self._add(self.capture_status, 8)
        try:
            settings = shots.CaptureSettings.load(self.saved_dir)
        except Exception as error:
            settings = shots.CaptureSettings()
            self.capture_status.set_text(f"读取导出设置失败，请核对后重新保存。{error}")
        self.output_dir.set_text(settings.output_dir)
        self.scene.set_text(settings.scene)
        self.shot.set_text(settings.shot)
        self.first_take.set_value(settings.first_take)
        self.focal.set_is_checked(settings.show_focal_length)

    def _field(self, hint):
        field = unreal.new_object(unreal.EditableTextBox, outer=self.body)
        style = field.get_editor_property("widget_style")
        style.text_style.font.size = 12
        style.padding = unreal.Margin(7, 5, 7, 5)
        field.set_editor_property("widget_style", style)
        field.set_hint_text(hint)
        return field

    def _capture_settings(self):
        return shots.CaptureSettings(
            str(self.output_dir.get_text()).strip().strip('"'),
            str(self.scene.get_text()), str(self.shot.get_text()),
            round(self.first_take.get_value()), self.focal.is_checked(),
        )

    def _save_capture(self):
        try:
            settings = self._capture_settings()
            settings.save(self.saved_dir)
            self.capture_status.set_text(f"导出设置已保存。图片目录  {settings.shot_dir(self.saved_dir)}")
        except Exception as error:
            self.capture_status.set_text(f"导出设置未保存。{error}")

    def _open_output(self):
        try:
            settings = self._capture_settings()
            directory = settings.shot_dir(self.saved_dir)
            if not directory.is_dir():
                directory = shots.output_root(settings.output_dir, self.saved_dir)
                directory.mkdir(parents=True, exist_ok=True)
            os.startfile(str(directory))
        except Exception as error:
            self.capture_status.set_text(f"无法打开输出目录。{error}")

    def _browse_output(self):
        try:
            try:
                initial = shots.output_root(str(self.output_dir.get_text()), self.saved_dir)
            except ValueError:
                initial = self.saved_dir
            selected = shots.choose_directory(initial if initial.is_dir() else self.saved_dir)
            if selected:
                self.output_dir.set_text(selected)
                self.capture_status.set_text("已选择输出目录，点击「保存导出设置」后生效。")
        except Exception as error:
            self.capture_status.set_text(f"可手动填写输出目录。{error}")

    def _read_shot(self):
        try:
            import yy_shot_bookmarks as bookmarks

            pose = bookmarks.capture("-", "-").transform()
            items, _ = bookmarks.read_all()
            matching = [s for s in items if s.transform().is_near_equal(pose, .001, 1e-6, 1e-6)]
            if len(matching) != 1:
                self.capture_status.set_text(f"当前弧屏位置匹配 {len(matching)} 条书签，请手动填写场号和镜号。")
                return
            item = matching[0]
            self.scene.set_text(item.scene)
            self.shot.set_text(item.shot)
            self.capture_status.set_text(f"已填入 {item.label}，点击「保存导出设置」后生效。")
        except Exception as error:
            self.capture_status.set_text(str(error))

    def _text(self, value, size=12):
        text = unreal.new_object(unreal.TextBlock, outer=self.body)
        text.set_text(value)
        font = text.get_editor_property("font")
        font.set_editor_property("size", float(size))
        text.set_font(font)
        return text

    def _add(self, widget, bottom):
        self.body.add_child(widget).set_padding(unreal.Margin(0, 0, 0, bottom))

    def _row(self):
        row = unreal.new_object(unreal.HorizontalBox, outer=self.body)
        self._add(row, 12)
        return row

    def _button(self, row, caption, action):
        control = unreal.new_object(unreal.Button, outer=self.body)
        label = self._text(caption)
        label.set_color_and_opacity(unreal.SlateColor(specified_color=unreal.LinearColor(0.08, 0.08, 0.08, 1)))
        control.add_child(label).set_padding(unreal.Margin(10, 5, 10, 5))
        row.add_child(control).set_padding(unreal.Margin(0, 0, 6, 0))
        control.on_clicked.add_callable(action)

    def _number(self, label, lo, hi):
        self._add(self._text(label), 4)
        control = self._spin_box(lo, hi)
        self._add(control, 12)
        return control

    def _spin_box(self, lo, hi, decimals=0):
        control = unreal.new_object(unreal.SpinBox, outer=self.body)
        control.set_min_value(lo)
        control.set_max_value(hi)
        control.set_min_slider_value(lo)
        control.set_max_slider_value(hi)
        control.set_editor_property("min_fractional_digits", 0)
        control.set_editor_property("max_fractional_digits", decimals)
        control.set_editor_property("delta", 10.0 ** -decimals)
        control.set_foreground_color(unreal.SlateColor(specified_color=unreal.LinearColor(0.08, 0.08, 0.08, 1)))
        return control

    def _choice(self, label, options):
        self._add(self._text(label), 4)
        control = unreal.new_object(unreal.ComboBoxString, outer=self.body)
        for option in options:
            control.add_option(option)
        self._add(control, 12)
        return control

    @staticmethod
    def _monitor_label(width):
        width = LEGACY_WIDTHS.get(width, width)
        return f"{width} × {_monitor_height(width)}"

    def _set_input_values(self, settings):
        self.headset.set_value(settings.headset_percent)
        self.aa.set_selected_option(settings.anti_aliasing)
        self.wall.set_value(settings.wall_percent)
        self.monitor.set_selected_option(self._monitor_label(settings.monitor_width))
        if settings.lens_presets is not None:
            for control, mm in zip(self.lenses, settings.lens_presets):
                control.set_value(mm)

    def _load_preset(self, settings):
        self._set_input_values(settings)
        self.status.set_text("已选中预设。点击应用查看效果。")

    def _preset_action(self, settings):
        def load_preset():
            self._load_preset(settings)

        return load_preset

    def refresh(self):
        try:
            settings = read_settings()
            self._set_input_values(settings)
            self.status.set_text("已读取当前设置。")
        except Exception as error:
            self._show_error(error)

    def apply(self):
        self._apply(save=False)

    def save(self):
        self._apply(save=True)

    def _apply(self, save):
        try:
            settings = PreviewSettings(
                round(self.headset.get_value()),
                self.aa.get_selected_option(),
                round(self.wall.get_value()),
                int(self.monitor.get_selected_option().split()[0]),
                tuple(control.get_value() for control in self.lenses),
            )
            self.status.set_text(apply_settings(settings, save))
        except Exception as error:
            self._show_error(error)

    def _show_error(self, error):
        self.status.set_text(str(error))
        unreal.log_warning(f"VP Preview Quality: {error}")


def _attach(widget):
    global _panel
    if _panel is None or _panel.widget != widget:
        _panel = PreviewPanel(widget)
    return _panel


def open_panel():
    blueprint = unreal.load_asset(WIDGET)
    if blueprint is None:
        unreal.log_error("找不到虚拍预览清晰度面板资源。")
        return
    subsystem = unreal.get_editor_subsystem(unreal.EditorUtilitySubsystem)
    widget = subsystem.spawn_and_register_tab(blueprint)
    return _attach(widget)


def _reattach_restored_tab():
    """Bind an editor layout's restored tab after startup has created it."""
    global _restore_callback
    if _restore_callback is not None:
        return
    deadline = time.monotonic() + 12
    next_check = time.monotonic() + 0.5
    blueprint = unreal.load_asset(WIDGET)
    if blueprint is None:
        return

    def on_tick(_):
        global _restore_callback
        nonlocal next_check
        now = time.monotonic()
        if now < next_check:
            return
        next_check = now + 0.5
        if now >= deadline:
            unreal.unregister_slate_post_tick_callback(_restore_callback)
            _restore_callback = None
            return
        subsystem = unreal.get_editor_subsystem(unreal.EditorUtilitySubsystem)
        widget = subsystem.find_utility_widget_from_blueprint(blueprint)
        if widget:
            unreal.unregister_slate_post_tick_callback(_restore_callback)
            _restore_callback = None
            _attach(widget)

    _restore_callback = unreal.register_slate_post_tick_callback(on_tick)


def _on_map_opened(_filename, _as_template):
    global _panel
    _panel = None
    _reattach_restored_tab()


def register_menu():
    menus = unreal.ToolMenus.get()
    if menus is None or not menus.is_menu_registered(TOOLS_MENU):
        return
    menu = menus.extend_menu(TOOLS_MENU)
    menu.add_section("VPRehearsal", "虚拟拍摄")
    menus.remove_entry(TOOLS_MENU, "VPRehearsal", MENU_NAME)
    entry = unreal.ToolMenuEntry(name=MENU_NAME, type=unreal.MultiBlockType.MENU_ENTRY)
    entry.set_label("虚拍预览清晰度")
    entry.set_tool_tip("设置焦距预设、预览清晰度和左手扳机的机位图片导出目录")
    entry.set_string_command(
        unreal.ToolMenuStringCommandType.PYTHON,
        "",
        "import vp_preview_quality; vp_preview_quality.open_panel()",
    )
    menu.add_menu_entry("VPRehearsal", entry)
    menus.refresh_all_widgets()
    unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).on_map_opened.add_callable_unique(_on_map_opened)
    _reattach_restored_tab()
