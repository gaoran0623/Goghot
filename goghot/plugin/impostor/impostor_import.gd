@tool
extends EditorScenePostImportPlugin
## Impostors on import: a model whose import option "goghot/impostor" is on gets its octahedral
## impostor (GoghotImpostorBaker) as part of the imported scene, like Godot's own import-time LODs.
##
## The "<model>_impostor/" folder next to the model is what keeps it on: the editor imports changed
## files when it starts, before addon plugins are loaded, and an import without this plugin drops the
## unknown option from the .import file. Delete the folder to turn the impostor off.
##
## Baking needs real rendered frames, which cannot happen while a file is being imported. So:
##   - on import, if "<model>_impostor/material.tres" exists, the impostor node is added to the scene
##     (and the model's meshes get the switch distance); if it is missing or older than the model, a
##     bake is queued (goghot_plugin.gd);
##   - after the import, the editor bakes it and reimports the model once, which then attaches it.

const Baker := preload("impostor_baker.gd")
const OPTION := "goghot/impostor"
const META_SOURCE_TIME := "goghot_source_time"

## The EditorPlugin (queue_impostor_bake).
var plugin: EditorPlugin
## Godot asks for the import options of a file right before importing it; _post_process does not get
## the path, so it is remembered here.
var _last_path := ""


func _get_import_options(path: String) -> void:
	_last_path = path
	add_import_option_advanced(TYPE_BOOL, OPTION, false)


func _post_process(scene: Node) -> void:
	if not (scene is Node3D) or _last_path == "":
		return
	var path := _last_path
	var dir := impostor_dir(path)
	if not bool(get_option_value(OPTION)) and not DirAccess.dir_exists_absolute(dir):
		return
	var mp := dir.path_join("material.tres")
	var src_time := FileAccess.get_modified_time(path)
	var fresh := false
	if FileAccess.file_exists(mp):
		var mat := ResourceLoader.load(mp, "", ResourceLoader.CACHE_MODE_REPLACE) as ShaderMaterial
		if mat:
			attach(scene as Node3D, mat)
			fresh = int(mat.get_meta(META_SOURCE_TIME, 0)) == src_time
	if not fresh and plugin:
		plugin.queue_impostor_bake(path, dir, src_time)
	return


static func impostor_dir(p_model_path: String) -> String:
	return p_model_path.get_basename() + "_impostor"


## Model files that have an impostor folder but no attached / up to date impostor in their imported
## scene (imported before the plugin was loaded, or the bake never ran).
static func pending_models(p_dir: EditorFileSystemDirectory, r_out: PackedStringArray) -> void:
	for i in p_dir.get_file_count():
		var path := p_dir.get_file_path(i)
		if p_dir.get_file_import_is_valid(i) and p_dir.get_file_type(i) == "PackedScene" and p_dir.get_file_script_class_name(i) == "" 				and not path.ends_with(".tscn") and not path.ends_with(".scn") and DirAccess.dir_exists_absolute(impostor_dir(path)):
			var mp := impostor_dir(path).path_join("material.tres")
			var ok := false
			if FileAccess.file_exists(mp):
				var mat := ResourceLoader.load(mp) as Resource
				var ps := ResourceLoader.load(path) as PackedScene
				if mat and ps and int(mat.get_meta(META_SOURCE_TIME, 0)) == FileAccess.get_modified_time(path):
					var st := ps.get_state()
					for n in st.get_node_count():
						for m in st.get_node_property_count(n):
							if st.get_node_property_name(n, m) == &"metadata/goghot_impostor":
								ok = true
			if not ok:
				r_out.append(path)
	for d in p_dir.get_subdir_count():
		pending_models(p_dir.get_subdir(d), r_out)


## Adds the impostor node to an imported scene root and sets the switch distance on its meshes.
static func attach(root: Node3D, mat: ShaderMaterial) -> void:
	var box := AABB()
	var first := true
	for p in Baker.collect_parts(root):
		var b: AABB = (p[1] as Transform3D) * (p[0] as Mesh).get_aabb()
		box = b if first else box.merge(b)
		first = false
	var radius := float(mat.get_shader_parameter("radius_local"))
	var strips: Variant = mat.get_shader_parameter("strip_edges")
	var mi := MeshInstance3D.new()
	mi.name = String(root.name) + "Impostor"
	mi.set_meta("goghot_impostor", String(root.name))
	mi.mesh = Baker.strip_mesh() if strips != null else QuadMesh.new()
	mi.material_override = mat
	mi.custom_aabb = box
	var d := Baker.switch_distance(radius)
	mi.visibility_range_begin = d
	mi.gi_mode = GeometryInstance3D.GI_MODE_DISABLED # the full meshes stay in Goghot GI
	for g in Baker.replaced_geometry(root):
		g.visibility_range_end = d
	root.add_child(mi)
	mi.owner = root
