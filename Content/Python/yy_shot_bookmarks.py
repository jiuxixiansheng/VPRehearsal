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
from yy_shot_excel import write_xlsx


DIRECTORY = Path(unreal.Paths.convert_relative_path_to_full(
    unreal.Paths.project_config_dir())) / "VPRehearsal" / "ShotBookmarks"
ORIGIN = "YY_LED_ContentRenderOrigin"
PARENT = "VP_ContentRoot"
_MAP = "/Game/VprodProject/Maps/Preview/YuYan_Total.YuYan_Total"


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
    item = capture(scene, shot)
    if previous and item.path != previous.path:
        raise ValueError("更新时请保持原场镜号。")
    DIRECTORY.mkdir(parents=True, exist_ok=True)
    data = {"version": 1, "origin": ORIGIN, "parent": PARENT, "bookmark": asdict(item)}
    temp = tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=DIRECTORY,
                                       delete=False, suffix=".tmp", newline="\n")
    try:
        with temp:
            json.dump(data, temp, ensure_ascii=False, indent=2, allow_nan=False)
            temp.write("\n")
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
