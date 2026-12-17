import unreal

if "-run=" not in unreal.SystemLibrary.get_command_line().lower():
    import vp_preview_quality
    import yy_lab_blocking
    import yy_performer_panel
    import yy_shot_panel

    yy_lab_blocking.register()
    vp_preview_quality.register_menu()
    yy_performer_panel.register_menu()
    yy_shot_panel.register_menu()
