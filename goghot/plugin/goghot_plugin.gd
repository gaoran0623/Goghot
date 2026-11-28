@tool
extends EditorPlugin
## Goghot editor tools: "Bake Impostor" in the inspector (impostor/).

const Baker := preload("impostor/impostor_baker.gd")
var inspector: EditorInspectorPlugin


func _enter_tree() -> void:
	for s in [[Baker.SETTING_FRAMES, 8, PROPERTY_HINT_RANGE, "4,16"],
			[Baker.SETTING_FRAME_SIZE, 256, PROPERTY_HINT_ENUM, "64,128,256,512"],
			[Baker.SETTING_SWITCH, 0.1, PROPERTY_HINT_RANGE, "0.02,0.5,0.01"]]:
		if not ProjectSettings.has_setting(s[0]):
			ProjectSettings.set_setting(s[0], s[1])
		ProjectSettings.set_initial_value(s[0], s[1])
		ProjectSettings.add_property_info({"name": s[0], "type": typeof(s[1]), "hint": s[2], "hint_string": s[3]})
		ProjectSettings.set_as_basic(s[0], true)
	inspector = preload("impostor/impostor_inspector.gd").new()
	inspector.undo = get_undo_redo()
	add_inspector_plugin(inspector)


func _exit_tree() -> void:
	remove_inspector_plugin(inspector)
