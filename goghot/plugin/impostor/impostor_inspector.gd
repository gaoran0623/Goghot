@tool
extends EditorInspectorPlugin
## "Bake Impostor" button at the top of the inspector for MeshInstance3D, MultiMeshInstance3D and
## Node3Ds with meshes under them (e.g. an imported model's root).

const Baker := preload("impostor_baker.gd")

var undo: EditorUndoRedoManager


func _can_handle(object: Object) -> bool:
	if not (object is Node3D) or (object as Node).has_meta("goghot_impostor"):
		return false
	if object is MeshInstance3D or object is MultiMeshInstance3D:
		return true
	if object is GeometryInstance3D:
		return false
	return (object as Node).find_children("*", "MeshInstance3D", true, false).size() > 0


func _parse_begin(object: Object) -> void:
	var node := object as Node3D
	var box := VBoxContainer.new()
	var b := Button.new()
	var imp := Baker.find_impostor(node)
	var nf := int(Baker.setting(Baker.SETTING_FRAMES, 8))
	b.text = "Rebake Impostor" if imp else "Bake Impostor"
	b.tooltip_text = "Bake an octahedral impostor (%d x %d views) and switch to it in the distance.\nSettings: Project Settings > goghot/impostor/*" % [nf, nf]
	var info := Label.new()
	info.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	if imp:
		info.text = "Impostor from %.1f m (%s)" % [imp.visibility_range_begin, imp.name]
	box.add_child(b)
	box.add_child(info)
	b.pressed.connect(_bake.bind(node, b, info))
	add_custom_control(box)


func _bake(node: Node3D, b: Button, info: Label) -> void:
	var parts := Baker.collect_parts(node)
	if parts.is_empty():
		info.text = "No mesh to bake."
		return
	var dir := Baker.output_dir(node)
	b.disabled = true
	info.text = "Baking..."
	var r: Dictionary = await Baker.bake_parts(parts, dir)
	b.disabled = false
	if r.is_empty():
		info.text = "Bake failed."
		return
	var d := Baker.switch_distance(r.radius)
	var old := Baker.find_impostor(node)
	undo.create_action("Bake Impostor", UndoRedo.MERGE_DISABLE, node)
	if old:
		undo.add_do_property(old, "material_override", r.material)
		undo.add_undo_property(old, "material_override", old.material_override)
		undo.add_do_property(old, "visibility_range_begin", d)
		undo.add_undo_property(old, "visibility_range_begin", old.visibility_range_begin)
		# card mesh (strip card when the bake has strips): on the MultiMesh, or the MeshInstance3D
		var card: Mesh = Baker.strip_mesh() if r.get("strips") != null else QuadMesh.new()
		if old is MultiMeshInstance3D and (old as MultiMeshInstance3D).multimesh:
			var mm := (old as MultiMeshInstance3D).multimesh
			undo.add_do_property(mm, "mesh", card)
			undo.add_undo_property(mm, "mesh", mm.mesh)
		elif old is MeshInstance3D:
			undo.add_do_property(old, "mesh", card)
			undo.add_undo_property(old, "mesh", (old as MeshInstance3D).mesh)
	else:
		var gi := Baker.make_impostor_node(node, r)
		var parent: Node = node.get_parent() if node is MultiMeshInstance3D else node
		undo.add_do_method(parent, "add_child", gi, true)
		undo.add_do_property(gi, "owner", EditorInterface.get_edited_scene_root())
		undo.add_do_reference(gi)
		undo.add_undo_method(parent, "remove_child", gi)
	for g in Baker.replaced_geometry(node):
		undo.add_do_property(g, "visibility_range_end", d)
		undo.add_undo_property(g, "visibility_range_end", g.visibility_range_end)
	undo.commit_action()
	EditorInterface.get_resource_filesystem().scan()
	info.text = "Impostor from %.1f m. Files: %s" % [d, dir]
	b.text = "Rebake Impostor"
