"""Mirror lab blocking in the studio while editing YuYan_Total. PIE uses the rig Blueprint."""

import time

import unreal


_MAP = "/Game/VprodProject/Maps/Preview/YuYan_Total.YuYan_Total"
_LAB_TAG = "YY_LabPerformer"
_STUDIO_TAG = "YY_StudioPerformer"
_LAB_ROOT = "YY_LED_ContentRenderOrigin"
_STUDIO_ROOT = "YY_LED_Screen"

# Keep only paths between frames. Holding actor wrappers can keep sublevels alive.
_paths = ()
_handle = globals().get("_handle")
_next_update = 0.0
_last_error = None


def _find_pair(world):
    global _paths
    if _paths:
        actors = tuple(unreal.find_object(None, path) for path in _paths)
        if all(unreal.SystemLibrary.is_valid(a) and a.get_world() == world for a in actors):
            lab, studio, source, target = actors
            if (lab.actor_has_tag(_LAB_TAG) and studio.actor_has_tag(_STUDIO_TAG)
                    and source.get_actor_label() == _LAB_ROOT and target.get_actor_label() == _STUDIO_ROOT):
                return actors
        _paths = ()

    get_actors = unreal.GameplayStatics.get_all_actors_of_class
    performers = [a for a in get_actors(world, unreal.SkeletalMeshActor)
                  if a.get_outermost() == world.get_outermost()]
    roots = get_actors(world, unreal.DisplayClusterRootActor)
    groups = (
        [a for a in performers if a.actor_has_tag(_LAB_TAG)],
        [a for a in performers if a.actor_has_tag(_STUDIO_TAG)],
        [a for a in roots if a.get_actor_label() == _LAB_ROOT],
        [a for a in roots if a.get_actor_label() == _STUDIO_ROOT],
    )
    if any(len(group) != 1 for group in groups) or groups[0][0] == groups[1][0]:
        return None
    actors = tuple(group[0] for group in groups)
    _paths = tuple(a.get_path_name() for a in actors)
    return actors


def sync_now():
    """Return True only when this call moved the studio performer."""
    global _paths
    level = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if not level or level.is_in_play_in_editor():
        return False
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    if not editor or editor.get_game_world():
        return False
    world = editor.get_editor_world()
    if not world or world.get_path_name() != _MAP:
        _paths = ()
        return False
    actors = _find_pair(world)
    if not actors:
        return False
    lab, studio, source, target = actors
    pose = lab.get_actor_transform()
    mapped = pose.make_relative(source.get_actor_transform()) * target.get_actor_transform()
    mapped.scale3d = pose.scale3d
    if studio.get_actor_transform().is_near_equal(mapped, 0.001, 1e-6, 1e-6):
        return False
    studio.modify()
    studio.root_component.modify()
    studio.set_actor_transform(mapped, False, True)
    level.editor_invalidate_viewports()
    return True


def _tick(_delta):
    global _paths, _next_update, _last_error
    now = time.monotonic()
    if now < _next_update:
        return
    try:
        sync_now()
        _last_error = None
    except Exception as exc:
        _paths = ()
        if str(exc) != _last_error:
            _last_error = str(exc)
            unreal.log_warning(f"YuYan 演员站位同步失败，稍后重试。{exc}")
    _next_update = now + (1 / 30 if _paths else 1.0)


def unregister():
    global _handle, _paths
    if _handle is not None:
        unreal.unregister_slate_post_tick_callback(_handle)
        _handle = None
    _paths = ()


def register():
    global _handle, _next_update
    unregister()
    _next_update = 0.0
    _handle = unreal.register_slate_post_tick_callback(_tick)
