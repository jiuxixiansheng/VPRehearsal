"""Store the nDisplay content origin in its Details-panel coordinate system."""

from dataclasses import asdict, dataclass
from hashlib import sha256
import json
import math
import os
from pathlib import Path
import re
import tempfile

import unreal

import yy_lab_blocking
from yy_shot_excel import read_xlsx, write_xlsx


DIRECTORY = Path(unreal.Paths.convert_relative_path_to_full(
    unreal.Paths.project_config_dir())) / "VPRehearsal" / "ShotBookmarks"
ORIGIN = "YY_LED_ContentRenderOrigin"
PARENT = "VP_ContentRoot"
_MAP = "/Game/VprodProject/Maps/Preview/YuYan_Total.YuYan_Total"
_PLAN = "/Game/Developers/SZA/VPStage/LED/Monitor/M_YY_StudioPlan"


def _number(text):
    if not isinstance(text, str) or not text.strip():
        raise ValueError("请填写场号和镜号。")
    if len(text.strip()) > 64 or any(ord(c) < 32 for c in text):
        raise ValueError("场号和镜号各限 64 个字符，不可包含换行或制表符。")
    return text.strip()


def _sort(text):
    return tuple((0, int(p)) if p.isdecimal() else (1, p.casefold())
                 for p in re.split(r"(\d+)", text))


def _name(scene, shot):
    # The suffix distinguishes identifiers that are unsafe or equivalent on Windows.
    key = _number(scene) + "\0" + _number(shot)
    slug = re.sub(r"[^\w-]", "_", "S" + scene[:20] + "_C" + shot[:20])
    return slug + "_" + sha256(key.encode("utf-8")).hexdigest()[:12] + ".json"


@dataclass(frozen=True)
class Bookmark:
    scene: str
    shot: str
    location: tuple
    rotation: tuple  # Roll, Pitch, Yaw in degrees
    scale: tuple
    mobility: str

    def __post_init__(self):
        for name in ("scene", "shot"):
            object.__setattr__(self, name, _number(getattr(self, name)))
        for name in ("location", "rotation", "scale"):
            triple = tuple(float(v) for v in getattr(self, name))
            if len(triple) != 3 or not all(math.isfinite(v) for v in triple):
                raise ValueError("Transform 数据不完整。")
            object.__setattr__(self, name, triple)
        if min(abs(v) for v in self.scale) < 1e-6:
            raise ValueError("弧屏缩放不能为零。")
        if self.mobility not in ("Static", "Stationary", "Movable"):
            raise ValueError("移动性设置无效。")

    @property
    def label(self):
        return f"场 {self.scene}  /  镜 {self.shot}"

    @property
    def path(self):
        return DIRECTORY / _name(self.scene, self.shot)

    def transform(self):
        roll, pitch, yaw = self.rotation
        return unreal.Transform(location=unreal.Vector(*self.location),
                                rotation=unreal.Rotator(roll=roll, pitch=pitch, yaw=yaw),
                                scale=unreal.Vector(*self.scale))

    def clipboard(self):
        # UE 5.8 requires an exact match with every field on the Actor's Transform
        # category, including Mobility. Keep the JSON on a single Excel cell line.
        def xyz(v):
            return "(X=%.9f,Y=%.9f,Z=%.9f)" % v

        roll, pitch, yaw = self.rotation
        props = [
            ["RelativeLocation", xyz(self.location)],
            ["RelativeRotation", "(Pitch=%.9f,Yaw=%.9f,Roll=%.9f)" % (pitch, yaw, roll)],
            ["RelativeScale3D", xyz(self.scale)],
            ["Mobility", self.mobility],
        ]
        return json.dumps({"Tagged": props}, separators=(",", ":"))


def _origin():
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    if unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).is_in_play_in_editor() or editor.get_game_world():
        raise ValueError("退出播放后可使用弧屏书签。")
    world = editor.get_editor_world()
    if not world or world.get_path_name() != _MAP:
        raise ValueError("请先打开 YuYan_Total。")
    roots = [a for a in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.DisplayClusterRootActor)
             if a.get_actor_label() == ORIGIN]
    if len(roots) != 1:
        raise ValueError(f"需要唯一的 {ORIGIN}，请确认 YY_LED_Content 已加载。")
    actor = roots[0]
    parent = actor.get_attach_parent_actor()
    if not parent or parent.get_actor_label() != PARENT or any(
            actor.root_component.get_editor_property("absolute_" + n)
            for n in ("location", "rotation", "scale")):
        raise ValueError(f"弧屏的父级或坐标系发生变化，请检查 {PARENT} 下的相对变换。")
    return actor


def select_origin():
    unreal.get_editor_subsystem(unreal.EditorActorSubsystem).set_selected_level_actors([_origin()])


def _entry_context():
    lab = _origin()
    world = lab.get_world()
    starts = [a for a in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.PlayerStart)
              if a.actor_has_tag("YYKey:EntryPlayerStart")]
    if len(starts) != 1:
        raise ValueError("需要唯一带有 YYKey:EntryPlayerStart 标签的出生点。")
    root = starts[0].root_component
    if root.get_attach_parent() != lab.root_component or root.get_editor_property("absolute_location"):
        raise ValueError("请将出生点直接挂在虚拟弧屏下，并使用相对位置。")
    screens = [a for a in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.DisplayClusterRootActor)
               if a.get_actor_label() == "YY_LED_Screen"]
    if len(screens) != 1:
        raise ValueError("请确认已加载摄影棚弧屏 YY_LED_Screen。")
    # Both the live plan and the exported TopView use this same material parameter.
    plan = unreal.load_asset(_PLAN)
    library = unreal.MaterialEditingLibrary
    if not plan or "PlanOriginCm" not in map(str, library.get_vector_parameter_names(plan)):
        raise ValueError("请更新 M_YY_StudioPlan，缺少俯视图原点 PlanOriginCm。")
    origin = library.get_material_default_vector_parameter_value(plan, "PlanOriginCm")
    return lab, starts[0], screens[0].get_actor_transform(), origin


def _drawing_xy(studio, origin, relative):
    p = studio.transform_location(relative)
    return (origin.r - p.x) / 100.0, (p.y - origin.g) / 100.0


def entry_xy():
    _, start, studio, origin = _entry_context()
    return _drawing_xy(studio, origin, start.root_component.relative_location)


def _metres(value, axis):
    try:
        number = float(str(value).strip().replace("−", "-"))
    except ValueError:
        number = math.nan
    if not math.isfinite(number) or not math.isfinite(number * 100.0):
        raise ValueError(f"{axis} 请输入有效的米数，可填负数或小数。")
    return number


def set_entry_xy(x, y):
    """Invert the CAM card in the studio, then use the same local point under the virtual wall."""
    x, y = _metres(x, "X"), _metres(y, "Y")
    lab, start, studio, origin = _entry_context()
    root = start.root_component
    before = root.relative_location
    point = unreal.Vector(origin.r - 100.0 * x, origin.g + 100.0 * y, studio.transform_location(before).z)
    relative = studio.inverse_transform_location(point)
    relative.z = before.z
    floors = [c for a in lab.get_attached_actors() if isinstance(a, unreal.NavMeshBoundsVolume)
              for c in a.get_components_by_class(unreal.StaticMeshComponent)
              if c.component_has_tag("YYTeleportSurface") and c.static_mesh]
    if len(floors) != 1:
        raise ValueError("请检查虚拟弧屏下的传送地面及 YYTeleportSurface 标签。")
    floor = floors[0]
    local = floor.get_world_transform().inverse_transform_location(lab.get_actor_transform().transform_location(relative))
    bounds = floor.static_mesh.get_bounding_box()
    if not (bounds.min.x <= local.x <= bounds.max.x and bounds.min.y <= local.y <= bounds.max.y):
        raise ValueError("坐标超出弧屏传送地面，出生点未更改。")
    if (relative - before).length() > 0.001:
        with unreal.ScopedEditorTransaction("设置 VR 出生坐标"):
            start.modify()
            root.modify()
            start.set_actor_relative_location(relative, False, True)
            if (root.relative_location - relative).length() > 0.001:
                start.set_actor_relative_location(before, False, True)
                raise RuntimeError("出生点移动失败，请检查 YY_LED_Content 是否可编辑。")
        unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_invalidate_viewports()
    return _drawing_xy(studio, origin, root.relative_location)


def capture(scene, shot):
    scene, shot = _number(scene), _number(shot)
    get = _origin().root_component.get_editor_property
    return Bookmark(scene, shot, get("relative_location").to_tuple(),
                    get("relative_rotation").to_tuple(), get("relative_scale3d").to_tuple(),
                    get("mobility").name.title())


def _read(path):
    data = json.loads(path.read_text(encoding="utf-8-sig"))
    if data["version"] != 1 or data["origin"] != ORIGIN or data["parent"] != PARENT:
        raise ValueError("书签的版本或坐标系不兼容。")
    item = Bookmark(**data["bookmark"])
    if item.path != path:
        raise ValueError("文件名与场镜号不匹配。")
    return item


def read_all():
    shots, errors = [], []
    for path in DIRECTORY.glob("*.json"):
        try:
            shots.append(_read(path))
        except (OSError, ValueError, KeyError, TypeError, OverflowError) as exc:
            errors.append(f"{path.name}  {exc}")
    return sorted(shots, key=lambda s: (_sort(s.scene), _sort(s.shot), s.label)), errors


def _unchanged(item):
    if not item.path.exists() or item != _read(item.path):
        raise ValueError("书签已在外部变更，请刷新列表后重试。")


def save(scene, shot, previous=None):
    return _write(capture(scene, shot), previous)


def _write(item, previous=None, payload=None):
    if previous and item.path != previous.path:
        raise ValueError("更新时请保持原场镜号。")
    DIRECTORY.mkdir(parents=True, exist_ok=True)
    if payload is None:
        data = {"version": 1, "origin": ORIGIN, "parent": PARENT, "bookmark": asdict(item)}
        payload = (json.dumps(data, ensure_ascii=False, indent=2, allow_nan=False) + "\n").encode("utf-8")
    temp = tempfile.NamedTemporaryFile(dir=DIRECTORY, delete=False, suffix=".tmp")
    try:
        with temp:
            temp.write(payload)
        if previous:
            _unchanged(previous)
            os.replace(temp.name, item.path)
        else:
            try:
                # Never overwrite a teammate's existing shot on a new save.
                if os.name == "nt":
                    os.rename(temp.name, item.path)
                else:
                    os.link(temp.name, item.path)
            except FileExistsError:
                raise ValueError(f"{item.label} 已存在。需要覆盖时请点该行的「更新」。") from None
    finally:
        Path(temp.name).unlink(missing_ok=True)
    return item


def remove(item):
    _unchanged(item)
    item.path.unlink()


def apply(item):
    _unchanged(item)
    actor = _origin()
    component = actor.root_component
    wanted = item.transform()
    before = component.get_relative_transform()
    if before.is_near_equal(wanted, 1e-5, 1e-7, 1e-7):
        return
    with unreal.ScopedEditorTransaction("切换弧屏书签 " + item.label):
        actor.modify()
        component.modify()
        component.set_relative_transform(wanted, False, True)
        if not component.get_relative_transform().is_near_equal(wanted, 0.001, 1e-6, 1e-6):
            component.set_relative_transform(before, False, True)
            raise RuntimeError("未能应用变换，请检查关卡锁定状态。")
        # Recompute the studio twins in the same undo transaction. The lab
        # performers and the physical screen remain in their existing places.
        try:
            yy_lab_blocking.sync_now()
        except Exception:
            component.set_relative_transform(before, False, True)
            yy_lab_blocking.sync_now()
            raise
    unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_invalidate_viewports()


def export(path):
    items, errors = read_all()
    if errors:
        raise ValueError("书签文件有误，无法导出完整列表。 " + errors[0])
    if not items:
        raise ValueError("请先保存至少一个弧屏书签。")
    write_xlsx(path, [(s.label, s.clipboard()) for s in items])
    return len(items)


def _triple(text, axes):
    # Parse by axis name. The clipboard writes Pitch/Yaw/Roll, the file stores Roll/Pitch/Yaw.
    text = text.strip()
    if not (text.startswith("(") and text.endswith(")")):
        raise ValueError("Transform 的坐标格式有误。")
    values = {}
    for part in text[1:-1].split(","):
        key, _, value = part.partition("=")
        key, value = key.strip(), value.strip()
        if key not in axes or key in values or not re.fullmatch(
                r"[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?", value):
            raise ValueError(f"请检查 Transform 中的 {'、'.join(axes)}。")
        values[key] = float(value)
    if len(values) != 3:
        raise ValueError(f"Transform 需要完整的 {'、'.join(axes)}。")
    return tuple(values[k] for k in axes)


def _from_cells(label, text):
    # Prefer the exporter's exact delimiter so e.g. a slash in a scene title survives.
    parts = label.strip().removeprefix("场").split("  /  镜 ")
    if len(parts) == 1:
        parts = re.split(r"/\s*镜", parts[0])
    if not label.strip().startswith("场") or len(parts) != 2:
        raise ValueError("场镜号应采用「场 01  /  镜 003A」格式。")
    try:
        props = json.loads(text)["Tagged"]
    except (ValueError, KeyError, TypeError, RecursionError):
        raise ValueError("无法解析 Transform，请保留导出的 B 列完整内容。") from None
    if not (isinstance(props, list) and len(props) == 4 and all(
            isinstance(pair, list) and len(pair) == 2 and all(isinstance(v, str) for v in pair)
            for pair in props)):
        raise ValueError("Transform 的 Tagged 属性格式不正确。")
    fields = dict(props)
    if fields.keys() != {"RelativeLocation", "RelativeRotation", "RelativeScale3D", "Mobility"}:
        raise ValueError("Transform 需要相对位置、旋转、缩放和 Mobility 四项。")
    xyz = ("X", "Y", "Z")
    return Bookmark(*parts, _triple(fields["RelativeLocation"], xyz),
                    _triple(fields["RelativeRotation"], ("Roll", "Pitch", "Yaw")),
                    _triple(fields["RelativeScale3D"], xyz), fields["Mobility"])


@dataclass
class ImportPlan:
    additions: list
    updates: list  # (incoming, previous) pairs, retained for the overwrite check
    unchanged: int


def prepare_import(path):
    """Validate the whole sheet before offering any writes to the operator."""
    plan = ImportPlan([], [], 0)
    seen = {}
    for row, label, text in read_xlsx(path):
        try:
            item = _from_cells(label, text)
            if item.path in seen:
                raise ValueError(f"{item.label} 与第 {seen[item.path]} 行重复。")
            seen[item.path] = row
            if not item.path.exists():
                plan.additions.append(item)
                continue
            previous = _read(item.path)
            # Compare at the nine-decimal export precision. Preserve the original full precision.
            if previous.clipboard() == item.clipboard():
                plan.unchanged += 1
            else:
                plan.updates.append((item, previous))
        except (ValueError, OSError, TypeError, KeyError, OverflowError) as exc:
            raise ValueError(f"第 {row} 行导入失败。{exc}") from exc
    return plan


def commit_import(plan, overwrite=False):
    """Merge by scene/shot, leaving all other files and the live screen alone."""
    changes = [(item, None) for item in plan.additions]
    if overwrite:
        changes.extend(plan.updates)
    written = []
    try:
        for item, previous in changes:
            backup = previous.path.read_bytes() if previous else None
            _write(item, previous)
            written.append((item, previous, backup))
    except Exception as exc:
        failed = []
        for saved, previous, backup in reversed(written):
            try:
                if previous:
                    _write(previous, saved, backup)
                else:
                    remove(saved)
            except Exception:
                failed.append(saved.label)
        if failed:
            raise RuntimeError(f"导入失败。{exc} 请检查未能还原的书签 {', '.join(failed)}。") from exc
        raise RuntimeError(f"{item.label} 导入失败，本次更改已撤销。{exc}") from exc
    return len(changes)
