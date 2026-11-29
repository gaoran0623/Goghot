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
	_register_exposure_settings()
	inspector = preload("impostor/impostor_inspector.gd").new()
	inspector.undo = get_undo_redo()
	add_inspector_plugin(inspector)


## Goghot histogram exposure (Environment GI): "goghot/exposure/enabled" and every tunable property of
## GoghotHistogramExposure as "goghot/exposure/<property>" (read by the extension, live). Defaults come
## from the extension itself, so an untouched setting is not written to project.godot and matches it.
const EXPOSURE_PROPS := [
	["low_percentile", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["high_percentile", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["key", PROPERTY_HINT_RANGE, "0.01,1,0.01"],
	["compensation_ev", PROPERTY_HINT_RANGE, "-8,8,0.1,suffix:EV"],
	["min_ev", PROPERTY_HINT_RANGE, "-24,16,0.1,suffix:EV"],
	["max_ev", PROPERTY_HINT_RANGE, "-16,16,0.1,suffix:EV"],
	["speed_up", PROPERTY_HINT_RANGE, "0,20,0.1,suffix:1/s"],
	["speed_down", PROPERTY_HINT_RANGE, "0,20,0.1,suffix:1/s"],
	["center_weight", PROPERTY_HINT_RANGE, "0,10,0.1"],
	["center_sigma", PROPERTY_HINT_RANGE, "0.05,1,0.01"],
	["adaptation", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["eye_adaptation", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["chiaro_start", PROPERTY_HINT_RANGE, "0.001,10,0.001,exp,suffix:cd/m²"],
	["chiaro_full", PROPERTY_HINT_RANGE, "0.0001,10,0.0001,exp,suffix:cd/m²"],
	["hl_key", PROPERTY_HINT_RANGE, "0.01,2,0.01"],
	["hl_low_percentile", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["hl_high_percentile", PROPERTY_HINT_RANGE, "0,1,0.01"],
]


func _register_exposure_settings() -> void:
	if not ClassDB.class_exists(&"GoghotHistogramExposure"):
		return # extension not loaded
	var defaults: Object = ClassDB.instantiate(&"GoghotHistogramExposure")
	var list := [["enabled", false, PROPERTY_HINT_NONE, ""]]
	for p in EXPOSURE_PROPS:
		list.append([p[0], defaults.get(p[0]), p[1], p[2]])
	for s in list:
		var name: String = "goghot/exposure/" + s[0]
		if not ProjectSettings.has_setting(name):
			ProjectSettings.set_setting(name, s[1])
		ProjectSettings.set_initial_value(name, s[1])
		ProjectSettings.add_property_info({"name": name, "type": typeof(s[1]), "hint": s[2], "hint_string": s[3]})
		ProjectSettings.set_as_basic(name, true)


func _exit_tree() -> void:
	remove_inspector_plugin(inspector)
