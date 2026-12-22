"""Editor-side actor pairing and teleport ground updates for YuYan_Total."""
from contextlib import contextmanager
import time

import unreal


_COMMANDLET = "-run=" in unreal.SystemLibrary.get_command_line().lower()
_MAP = "/Game/VprodProject/Maps/Preview/YuYan_Total.YuYan_Total"
_LAB = "YY_LabID_"
_STAGE = "YY_StudioID_"
_GENERATED = "YY_CastCopy_"
_PARKED = "YY_CastParked_"
_LEGACY = "YY_CastOriginal_"
_LAYER = "YY_RehearsalCast"
_OLD_TAGS = ("YY_LabPerformer", "YY_StudioPerformer")
_ROOTS = ("YY_LED_ContentRenderOrigin", "YY_LED_Screen", "YY_LED_VRCameraControls")

# Paths alone do not keep the current map or streamed levels alive during a map change.
_paths = ()
_cache = {}
_handle = globals().get("_handle")
_next_update = 0.0
_next_lighting_check = 0.0
_last_error = None
_editing = False
_screen_pose = None
_nav_due = None


def _id(actor):
    return actor.get_editor_property("actor_guid").to_string()


def _tags(actor):
    return [str(t) for t in actor.tags]


def _set_tags(actor, tags):
    if _tags(actor) != tags:
        actor.modify()
        actor.set_editor_property("tags", tags)


def _clean_tags(actor):
    # Duplicating in the editor also copies tags. Never treat inherited tags as ownership.
    return [t for t in _tags(actor) if not t.startswith((_LAB, _STAGE, _GENERATED, _PARKED, _LEGACY))
            and t not in _OLD_TAGS]


def _valid(actor, world):
    return bool(actor and unreal.SystemLibrary.is_valid(actor) and actor.get_world() == world)


def _context():
    global _paths
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    level = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if not editor or not level or (not _COMMANDLET and (level.is_in_play_in_editor() or editor.get_game_world())):
        raise ValueError("请退出播放后再设置演员。")
    world = editor.get_editor_world()
    if not world or world.get_path_name() != _MAP:
        _paths = ()
        _cache.clear()
        raise ValueError("请先打开 YuYan_Total 预演关卡。")
    if _paths:
        roots = tuple(unreal.find_object(None, p) for p in _paths)
        if all(_valid(a, world) and a.get_actor_label() == n for a, n in zip(roots, _ROOTS)):
            return world, *roots
    by_name = {a.get_actor_label(): a for a in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.Actor)
               if a.get_actor_label() in _ROOTS}
    if len(by_name) != len(_ROOTS):
        raise ValueError("请确认已加载 YY_LED_Content 和 YY_LED_Rig。")
    roots = tuple(by_name[n] for n in _ROOTS)
    _paths = tuple(a.get_path_name() for a in roots)
    _cache.clear()
    return world, *roots


def _keys(rig):
    return list(rig.get_editor_property("CastKeys"))


def _set_keys(rig, keys):
    if _keys(rig) != keys:
        rig.modify()
        rig.set_editor_property("CastKeys", keys)
        if _keys(rig) != keys:
            raise RuntimeError("演员列表写入失败，请检查 YY_LED_Rig 是否可编辑。")
    _cache.clear()


def _owned(actor):
    return actor.actor_has_tag(_GENERATED + _id(actor))


def _lookup(world, prefix, key):
    tag = prefix + key
    def matches(a):
        if not _valid(a, world) or not a.actor_has_tag(tag):
            return False
        if prefix == _LAB:
            return _id(a) == key
        return _owned(a) or a.actor_has_tag(_LEGACY + _id(a))
    if tag in _cache:
        item = unreal.find_object(None, _cache[tag])
        if matches(item):
            return item
    found = [a for a in unreal.GameplayStatics.get_all_actors_with_tag(world, tag) if matches(a)]
    if len(found) > 1:
        raise ValueError("演员配对标识重复，请检查场景中的副本。")
    if found:
        _cache[tag] = found[0].get_path_name()
        return found[0]
    return None


def _pairs(world, rig):
    return [dict(id=k, source=_lookup(world, _LAB, k), target=_lookup(world, _STAGE, k))
            for k in _keys(rig)]


def list_pairs():
    world, _, _, rig = _context()
    return _pairs(world, rig)


def _exclude(actor, enabled=True):
    for obj in [actor, *actor.get_all_child_actors()]:
        layers = [str(n) for n in obj.get_editor_property("layers")]
        if enabled != (_LAYER in layers):
            obj.modify()
            obj.set_editor_property("layers", layers + [_LAYER] if enabled else [n for n in layers if n != _LAYER])


def _filter_roots(*roots):
    # Exclude the lab actors from the LED content, while the studio camera sees their twins.
    for actor in roots:
        config = actor.get_editor_property("current_config_data")
        settings = config.get_editor_property("stage_settings")
        hidden = settings.get_editor_property("hide_list")
        layers = list(hidden.get_editor_property("actor_layers"))
        if any(str(x.get_editor_property("name")) == _LAYER for x in layers):
            continue
        actor.modify()
        config.modify()
        layer = unreal.ActorLayer()
        layer.set_editor_property("name", _LAYER)
        hidden.set_editor_property("actor_layers", layers + [layer])


def _studio_lighting(target):
    """Only affect the paired studio actor and its own blueprint children."""
    for actor in [target, *target.get_all_child_actors()]:
        components = list(actor.get_components_by_class(unreal.MeshComponent))
        components.extend(actor.get_components_by_class(unreal.LightComponent))
        for component in components:
            channels = component.get_editor_property("lighting_channels")
            if channels.channel0 or channels.channel1 or not channels.channel2:
                component.modify()
                component.set_lighting_channels(False, False, True)


def _move(source, target, lab, studio, *, check_lighting=True):
    pose = source.get_actor_transform()
    mapped = pose.make_relative(lab.get_actor_transform()) * studio.get_actor_transform()
    mapped.scale3d = pose.scale3d
    if target.get_actor_transform().is_near_equal(mapped, 0.001, 1e-6, 1e-6):
        if check_lighting:
            _studio_lighting(target)
        return False
    target.modify()
    target.root_component.modify()
    target.set_actor_transform(mapped, False, True)
    if not target.get_actor_transform().is_near_equal(mapped, 0.01, 1e-5, 1e-5):
        raise RuntimeError(f"无法更新 {target.get_actor_label()} 的位置，请检查移动性和物理模拟。")
    _studio_lighting(target)
    return True


def _sync_navigation(world, lab, defer):
    """The attachment moves the volume, but UE only notifies navigation on direct volume moves."""
    global _screen_pose, _nav_due
    pose = lab.get_actor_transform()
    if _screen_pose is None and defer:
        _screen_pose = pose
        return
    now = time.monotonic()
    if _screen_pose is None or not pose.is_near_equal(_screen_pose, 0.001, 1e-7, 1e-7):
        _screen_pose = pose
        _nav_due = now + 0.15
    if _nav_due is None or (defer and now < _nav_due):
        return

    # Only the attached lab volume. The studio has its own independent bounds.
    for volume in lab.get_attached_actors():
        if not isinstance(volume, unreal.NavMeshBoundsVolume) or volume.get_actor_label() != "YY_Lab_NavBounds":
            continue
        nav = unreal.NavigationSystemV1.get_navigation_system(world)
        if not nav:
            return
        for plane in volume.get_components_by_class(unreal.StaticMeshComponent):
            if plane.get_name() == "Plane":
                # Refresh the editor collision proxy without changing the local pose or profile.
                plane.set_editor_property("relative_location", plane.relative_location,
                                          unreal.PropertyAccessChangeNotifyMode.ALWAYS)
        nav.on_navigation_bounds_updated(volume)
    _nav_due = None


def sync_now(*, defer_navigation=False, check_lighting=True):
    """Synchronize world transforms without holding editor objects between ticks."""
    world, lab, studio, rig = _context()
    _sync_navigation(world, lab, defer_navigation)
    moved = False
    for pair in _pairs(world, rig):
        if pair["source"] and pair["target"]:
            moved |= _move(pair["source"], pair["target"], lab, studio,
                           check_lighting=check_lighting)
    if moved and not _COMMANDLET:
        unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_invalidate_viewports()
    return moved


@contextmanager
def _edit(title):
    global _editing
    world, lab, studio, rig = _context()
    editor = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    level = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    selected = list(editor.get_selected_level_actors())
    before = level.get_current_level().get_outermost().get_name().split("/")[-1]
    _editing = True
    try:
        if before != "YuYan_Total" and not level.set_current_level_by_name("YuYan_Total"):
            raise RuntimeError("无法切换到 YuYan_Total 持久关卡。")
        with unreal.ScopedEditorTransaction(title):
            _filter_roots(lab, studio)
            yield world, lab, studio, rig
    finally:
        _cache.clear()
        _editing = False
        if before != "YuYan_Total":
            level.set_current_level_by_name(before)
        editor.set_selected_level_actors([a for a in selected if _valid(a, world)])
        level.editor_invalidate_viewports()


def _validate(actor, world, lab, studio, rig):
    if not _valid(actor, world) or not actor.root_component:
        raise ValueError("请选中场景中有效的演员。")
    label = actor.get_actor_label()
    if actor in (lab, studio, rig) or isinstance(actor, (unreal.CameraActor, unreal.DisplayClusterRootActor)):
        raise ValueError(f"{label} 属于虚拍设备，不能设为演员。")
    if _owned(actor) or actor.actor_has_tag(_LEGACY + _id(actor)):
        raise ValueError("请选择虚拟场景的原件，不能选择摄影棚副本。")
    if actor.get_parent_actor():
        raise ValueError("请选中独立演员或包含该子演员的蓝图。")
    if not any(a.get_components_by_class(unreal.MeshComponent) for a in [actor, *actor.get_all_child_actors()]):
        raise ValueError(f"{label} 没有可复制的模型，请选择骨骼网格、静态网格或含模型的蓝图。")
    if actor.get_distance_to(studio) < actor.get_distance_to(lab):
        raise ValueError(f"{label} 位于摄影棚一侧，请先把原件放到实验室。")
    if _id(actor) in _keys(rig):
        raise ValueError(f"{label} 已在列表中。更新模型请点击「重新同步」。")


def _duplicate(actor, world, lab, studio):
    editor = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    target = editor.duplicate_actor(actor, world, unreal.Vector(0, 0, 0))
    if not target or target == actor:
        raise RuntimeError(f"无法复制 {actor.get_actor_label()}。")
    try:
        keep = unreal.DetachmentRule.KEEP_WORLD
        if target.get_attach_parent_actor():
            target.detach_from_actor(keep, keep, keep)
        target.set_actor_label("YY_Studio_" + actor.get_actor_label())
        target.set_folder_path("YY_Stage/Performers")
        _set_tags(target, _clean_tags(target) + [_STAGE + _id(actor), _GENERATED + _id(target)])
        target.root_component.set_mobility(unreal.ComponentMobility.MOVABLE)
        target.set_actor_enable_collision(False)
        _exclude(target)
        _move(actor, target, lab, studio)
        return target
    except Exception:
        editor.destroy_actor(target)
        raise


def _link(actor):
    _set_tags(actor, _clean_tags(actor) + [_LAB + _id(actor)])
    _exclude(actor)


def _unlink(pair):
    source, target = pair["source"], pair["target"]
    if target:
        if _owned(target):
            if not unreal.get_editor_subsystem(unreal.EditorActorSubsystem).destroy_actor(target):
                raise RuntimeError("无法移除受管理的副本。")
        else:
            # The original hand-placed character predates this tool; never destroy it.
            _set_tags(target, _clean_tags(target) + [_LEGACY + _id(target), _PARKED + pair["id"]])
            target.root_component.modify()
            target.root_component.set_visibility(False, True)
            target.set_actor_enable_collision(False)
    if source:
        _set_tags(source, _clean_tags(source))
        # Keep the original out of the LED feed after replacement, too.
        _exclude(source)


def _new_target(source, world, lab, studio):
    parked = unreal.GameplayStatics.get_all_actors_with_tag(world, _PARKED + _id(source))
    for actor in parked:
        if actor.actor_has_tag(_LEGACY + _id(actor)):
            _set_tags(actor, _clean_tags(actor) + [_LEGACY + _id(actor), _STAGE + _id(source)])
            actor.root_component.modify()
            actor.root_component.set_visibility(True, True)
            actor.set_actor_enable_collision(True)
            _move(source, actor, lab, studio)
            return actor
    return _duplicate(source, world, lab, studio)


def add_actors(actors):
    world, lab, studio, rig = _context()
    if not actors:
        raise ValueError("请先选中至少一名演员。")
    actors = list(dict.fromkeys(actors))
    for actor in actors:
        _validate(actor, world, lab, studio, rig)
    with _edit("添加虚拍演员"):
        for actor in actors:
            _new_target(actor, world, lab, studio)
            _link(actor)
            _set_keys(rig, _keys(rig) + [_id(actor)])


def _pair(pair_id):
    for pair in list_pairs():
        if pair["id"] == pair_id:
            return pair
    raise ValueError("这条记录已变化，请刷新面板。")


def remove_actor(pair_id):
    pair = _pair(pair_id)
    with _edit("移除虚拍演员") as (_, _, _, rig):
        _unlink(pair)
        _set_keys(rig, [k for k in _keys(rig) if k != pair_id])


def replace_actor(pair_id, actor):
    pair = _pair(pair_id)
    world, lab, studio, rig = _context()
    _validate(actor, world, lab, studio, rig)
    with _edit("替换虚拍演员"):
        _new_target(actor, world, lab, studio)
        _link(actor)
        _unlink(pair)
        _set_keys(rig, [_id(actor) if k == pair_id else k for k in _keys(rig)])


def _refresh_meshes(source, target):
    # Retain identity, external references and studio-only lighting/collision settings.
    for cls, prop, setter in (
        (unreal.SkeletalMeshComponent, "skeletal_mesh_asset", "set_skeletal_mesh_asset"),
        (unreal.StaticMeshComponent, "static_mesh", "set_static_mesh"),
    ):
        components = {c.get_name(): c for c in target.get_components_by_class(cls)}
        for component in source.get_components_by_class(cls):
            twin = components.get(component.get_name())
            if not twin:
                continue
            mesh = component.get_editor_property(prop)
            if mesh != twin.get_editor_property(prop):
                twin.modify()
                getattr(twin, setter)(mesh)
            materials = list(component.get_editor_property("override_materials"))
            if materials != list(twin.get_editor_property("override_materials")):
                twin.modify()
                twin.set_editor_property("override_materials", materials)


def refresh():
    with _edit("重新同步虚拍演员") as (world, lab, studio, rig):
        for pair in _pairs(world, rig):
            source, target = pair["source"], pair["target"]
            if not source:
                continue
            if not target:
                target = _new_target(source, world, lab, studio)
            _exclude(source)
            _exclude(target)
            _refresh_meshes(source, target)
            _move(source, target, lab, studio)


def _tick(_delta):
    global _next_update, _next_lighting_check, _last_error, _paths, _screen_pose, _nav_due
    now = time.monotonic()
    if _editing or _COMMANDLET or now < _next_update:
        return
    _next_update = now + 1.0
    try:
        if unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).is_in_play_in_editor():
            return
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
        if not world or world.get_path_name() != _MAP:
            _paths = ()
            _screen_pose = _nav_due = None
            _cache.clear()
            return
        # Construction scripts can rebuild clothing even on a stationary actor.
        check_lighting = now >= _next_lighting_check
        sync_now(defer_navigation=True, check_lighting=check_lighting)
        if check_lighting:
            _next_lighting_check = now + 1.0
        _last_error = None
        _next_update = now + 1 / 30
    except Exception as exc:
        if str(exc) != _last_error:
            _last_error = str(exc)
            unreal.log_warning(f"虚拍演员同步暂停，稍后重试。{exc}")


def unregister():
    global _handle, _paths, _screen_pose, _nav_due
    if _handle is not None:
        unreal.unregister_slate_post_tick_callback(_handle)
        _handle = None
    _paths = ()
    _screen_pose = _nav_due = None
    _cache.clear()


def register():
    global _handle, _next_update
    unregister()
    _next_update = 0.0
    _handle = unreal.register_slate_post_tick_callback(_tick)
