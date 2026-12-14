@tool
extends EditorPlugin
## Goghot editor tools: "Bake Impostor" in the inspector, impostors on model import (impostor/),
## Goghot exposure settings.

const Baker := preload("impostor/impostor_baker.gd")
const ImportPlugin := preload("impostor/impostor_import.gd")
var inspector: EditorInspectorPlugin
var importer: EditorScenePostImportPlugin
var _bake_queue: Array = [] # [model path, impostor dir, model modified time]
var _baking := false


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
	importer = ImportPlugin.new()
	importer.plugin = self
	add_scene_post_import_plugin(importer)
	_reimport_pending.call_deferred()


## Models imported before this plugin was loaded (editor start) lack their impostor: reimport them.
func _reimport_pending() -> void:
	var fs := EditorInterface.get_resource_filesystem()
	while fs.is_scanning():
		await get_tree().process_frame
	var models := PackedStringArray()
	ImportPlugin.pending_models(fs.get_filesystem(), models)
	if not models.is_empty():
		print("Goghot impostor: reimporting %s" % ", ".join(models))
		fs.reimport_files(models)

## Called by the import plugin: bake the impostor of an imported model after the import, then
## reimport it (the import then attaches the impostor). One at a time.
func queue_impostor_bake(p_path: String, p_dir: String, p_time: int) -> void:
	for j in _bake_queue:
		if j[0] == p_path:
			return
	_bake_queue.append([p_path, p_dir, p_time])
	if not _baking:
		_run_bake_queue.call_deferred()


func _run_bake_queue() -> void:
	_baking = true
	while not _bake_queue.is_empty():
		var job: Array = _bake_queue.pop_front()
		# wait for the import that queued it to finish (the imported scene must be loadable)
		var fs := EditorInterface.get_resource_filesystem()
		while fs.is_scanning():
			await get_tree().process_frame
		await get_tree().process_frame
		var ps := ResourceLoader.load(job[0], "", ResourceLoader.CACHE_MODE_REPLACE) as PackedScene
		if ps == null:
			push_warning("Goghot impostor: cannot load %s" % job[0])
			continue
		var inst := ps.instantiate() as Node3D
		if inst == null:
			continue
		print("Goghot impostor: baking %s" % job[0])
		var r: Dictionary = await Baker.bake_parts(Baker.collect_parts(inst), job[1])
		inst.free()
		if r.is_empty():
			continue
		var mat: ShaderMaterial = r.material
		mat.set_meta(ImportPlugin.META_SOURCE_TIME, job[2])
		ResourceSaver.save(mat, job[1].path_join("material.tres"))
		fs.update_file(job[1].path_join("material.tres"))
		fs.reimport_files(PackedStringArray([job[0]]))
	_baking = false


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
	["local_highlight_contrast", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["local_shadow_contrast", PROPERTY_HINT_RANGE, "0,1,0.01"],
	["local_blurred_blend", PROPERTY_HINT_RANGE, "0,1,0.01"],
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
	remove_scene_post_import_plugin(importer)
	remove_inspector_plugin(inspector)
