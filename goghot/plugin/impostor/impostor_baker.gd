@tool
class_name GoghotImpostorBaker
extends RefCounted
## Octahedral impostors: bake any mesh / scene (StandardMaterial3D, or ShaderMaterials that keep
## BaseMaterial3D's uniform names) into two atlases (albedo + coverage, octahedral normal + depth) of
## frames x frames views over the upper hemisphere, and set up the far LOD that draws it.
## Editor: select a MeshInstance3D, MultiMeshInstance3D or a Node3D with meshes under it, press
## "Bake Impostor" in the inspector. Scripts:
##   var r: Dictionary = await GoghotImpostorBaker.bake_parts(GoghotImpostorBaker.collect_parts(node), "res://x_impostor")
##   GoghotImpostorBaker.material(r)  -> ShaderMaterial for a 1x1 QuadMesh

const IMPOSTOR_SHADER := preload("impostor.gdshader")
const CAPTURE_SHADER := preload("impostor_capture.gdshader")

const SETTING_FRAMES := "goghot/impostor/frames"
const SETTING_FRAME_SIZE := "goghot/impostor/frame_size"
const SETTING_SWITCH := "goghot/impostor/switch_screen_height"


static func setting(name: String, default: Variant) -> Variant:
	return ProjectSettings.get_setting(name, default)


## [[Mesh, Transform3D (relative to p_root), material overrides (Array, per surface, may hold null)], ...]
static func collect_parts(p_root: Node3D) -> Array:
	var parts := []
	if p_root is MultiMeshInstance3D:
		var mmi := p_root as MultiMeshInstance3D
		if mmi.multimesh and mmi.multimesh.mesh:
			parts.append([mmi.multimesh.mesh, Transform3D.IDENTITY, _overrides(mmi, mmi.multimesh.mesh)])
		return parts
	var inv := p_root.global_transform.affine_inverse() if p_root.is_inside_tree() else Transform3D.IDENTITY
	var stack: Array[Node] = [p_root]
	while not stack.is_empty():
		var n: Node = stack.pop_back()
		if n.has_meta("goghot_impostor"):
			continue
		if n is Node3D and not (n as Node3D).visible:
			continue
		if n is MeshInstance3D and (n as MeshInstance3D).mesh:
			var mi := n as MeshInstance3D
			var xf := inv * mi.global_transform if p_root.is_inside_tree() else _local_to(p_root, mi)
			parts.append([mi.mesh, xf, _overrides(mi, mi.mesh)])
		stack.append_array(n.get_children())
	return parts


static func _local_to(p_root: Node3D, p_node: Node3D) -> Transform3D:
	var xf := Transform3D.IDENTITY
	var n: Node = p_node
	while n and n != p_root:
		if n is Node3D:
			xf = (n as Node3D).transform * xf
		n = n.get_parent()
	return xf


static func _overrides(gi: GeometryInstance3D, mesh: Mesh) -> Array:
	var out := []
	for si in mesh.get_surface_count():
		var m: Material = gi.material_override
		if m == null and gi is MeshInstance3D and si < (gi as MeshInstance3D).get_surface_override_material_count():
			m = (gi as MeshInstance3D).get_surface_override_material(si)
		if m == null:
			m = mesh.surface_get_material(si)
		out.append(m)
	return out


## Bounding sphere of the parts: [centre, radius]
static func bounds(parts: Array) -> Array:
	var a := AABB()
	var first := true
	for pr in parts:
		var b: AABB = (pr[1] as Transform3D) * (pr[0] as Mesh).get_aabb()
		a = b if first else a.merge(b)
		first = false
	return [a.get_center(), maxf(a.size.length() * 0.5, 0.01), a]


static func _param(sm: ShaderMaterial, name: String) -> Variant:
	var v: Variant = sm.get_shader_parameter(name)
	if v == null and sm.shader:
		v = RenderingServer.shader_get_parameter_default(sm.shader.get_rid(), name)
	return v


## Capture material for one source material (mode set per pass).
static func _capture_material(src: Material) -> ShaderMaterial:
	var m := ShaderMaterial.new()
	m.shader = CAPTURE_SHADER
	if src is BaseMaterial3D:
		var b := src as BaseMaterial3D
		m.set_shader_parameter("albedo_color", b.albedo_color)
		m.set_shader_parameter("albedo_texture", b.albedo_texture)
		m.set_shader_parameter("use_texture", b.albedo_texture != null)
		m.set_shader_parameter("use_vertex_color", b.vertex_color_use_as_albedo)
		m.set_shader_parameter("uv_scale", b.uv1_scale)
		m.set_shader_parameter("uv_offset", b.uv1_offset)
		if b.transparency == BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR:
			m.set_shader_parameter("alpha_cut", b.alpha_scissor_threshold)
		elif b.transparency != BaseMaterial3D.TRANSPARENCY_DISABLED:
			m.set_shader_parameter("alpha_cut", 0.5)
	elif src is ShaderMaterial:
		var sm := src as ShaderMaterial
		var code := sm.shader.code if sm.shader else ""
		var a: Variant = _param(sm, "albedo")
		if a == null:
			a = _param(sm, "albedo_color")
		if a is Color:
			m.set_shader_parameter("albedo_color", a)
		var t: Variant = _param(sm, "texture_albedo")
		if t == null:
			t = _param(sm, "albedo_texture")
		if t is Texture2D:
			m.set_shader_parameter("albedo_texture", t)
			m.set_shader_parameter("use_texture", true)
		var s: Variant = _param(sm, "uv1_scale")
		if s is Vector3:
			m.set_shader_parameter("uv_scale", s)
		var o: Variant = _param(sm, "uv1_offset")
		if o is Vector3:
			m.set_shader_parameter("uv_offset", o)
		var cut: Variant = _param(sm, "alpha_scissor_threshold")
		if (cut is float) and code.contains("ALPHA_SCISSOR"):
			m.set_shader_parameter("alpha_cut", cut)
	return m


## (Coroutine: await it.) Bake parts into "<p_dir>/albedo.res", "normal_depth.res", "material.tres" (p_dir "" = keep in memory).
## Returns {material, albedo, normal_depth, center, radius, aabb, frames}.
static func bake_parts(parts: Array, p_dir: String, p_frames: int = -1, p_frame_px: int = -1) -> Dictionary:
	if parts.is_empty():
		return {}
	var nf: int = p_frames if p_frames > 0 else int(setting(SETTING_FRAMES, 8))
	var px: int = p_frame_px if p_frame_px > 0 else int(setting(SETTING_FRAME_SIZE, 256))
	var bd := bounds(parts)
	var center: Vector3 = bd[0]
	var radius: float = bd[1]

	var vp := SubViewport.new()
	vp.size = Vector2i(px, px)
	vp.transparent_bg = true
	vp.own_world_3d = true
	vp.msaa_3d = Viewport.MSAA_4X
	vp.screen_space_aa = Viewport.SCREEN_SPACE_AA_DISABLED
	vp.use_taa = false
	vp.use_debanding = false
	vp.scaling_3d_scale = 1.0
	vp.positional_shadow_atlas_size = 0
	vp.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	var env := Environment.new()
	env.background_mode = Environment.BG_CLEAR_COLOR
	env.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var we := WorldEnvironment.new()
	we.environment = env
	vp.add_child(we)
	var caps: Array[ShaderMaterial] = []
	for pr in parts:
		var mi := MeshInstance3D.new()
		mi.mesh = pr[0]
		mi.transform = pr[1]
		mi.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		var mats: Array = pr[2]
		for si in (pr[0] as Mesh).get_surface_count():
			var cm := _capture_material(mats[si] if si < mats.size() else null)
			cm.set_shader_parameter("bake_center", center)
			cm.set_shader_parameter("bake_radius", radius)
			caps.append(cm)
			mi.set_surface_override_material(si, cm)
		vp.add_child(mi)
	var cam := Camera3D.new()
	cam.projection = Camera3D.PROJECTION_ORTHOGONAL
	cam.size = radius * 2.0
	cam.near = 0.01
	cam.far = radius * 4.0
	vp.add_child(cam)
	var host: Node = Engine.get_main_loop().root
	if Engine.is_editor_hint():
		host = EditorInterface.get_base_control()
	host.add_child(vp)
	cam.current = true
	# the editor only redraws on demand: keep it drawing while capturing
	var low := OS.low_processor_usage_mode
	OS.low_processor_usage_mode = false

	var atl := [Image.create(px * nf, px * nf, false, Image.FORMAT_RGBA8), Image.create(px * nf, px * nf, false, Image.FORMAT_RGBA8)]
	# Silhouette strips: per view, the left / right edge of the covered pixels in each of STRIPS rows
	# (x = view index, y = row from the top; R = left, G = right, in 0..1 of the card width).
	var strips := Image.create(nf * nf, STRIPS, false, Image.FORMAT_RGF)
	for j in nf:
		for i in nf:
			var e := Vector2(i, j) / float(nf - 1) * 2.0 - Vector2.ONE
			var d := _hemi_decode(e)
			var up := Vector3(0, 0, -1) if absf(d.y) > 0.999 else Vector3.UP
			var r := up.cross(d).normalized()
			var u := d.cross(r)
			cam.global_transform = Transform3D(Basis(r, u, d), center + d * radius * 2.0)
			for mode in 2:
				for cm in caps:
					cm.set_shader_parameter("mode", mode)
					cm.set_shader_parameter("view_dir", d)
				await RenderingServer.frame_post_draw
				await RenderingServer.frame_post_draw
				var img := vp.get_texture().get_image()
				img.convert(Image.FORMAT_RGBA8)
				(atl[mode] as Image).blit_rect(img, Rect2i(0, 0, px, px), Vector2i(i * px, j * px))
				if mode == 0:
					_strip_edges(img, px, strips, j * nf + i)
	vp.queue_free()
	OS.low_processor_usage_mode = low

	var texs := []
	for mode in 2:
		var img: Image = atl[mode]
		img.generate_mipmaps()
		img.compress(Image.COMPRESS_S3TC, Image.COMPRESS_SOURCE_SRGB if mode == 0 else Image.COMPRESS_SOURCE_GENERIC)
		texs.append(ImageTexture.create_from_image(img))
	var res := {"albedo": texs[0], "normal_depth": texs[1], "strips": ImageTexture.create_from_image(strips), "center": center, "radius": radius, "aabb": bd[2], "frames": nf}
	if p_dir != "":
		DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(p_dir))
		ResourceSaver.save(texs[0], p_dir.path_join("albedo.res"))
		ResourceSaver.save(texs[1], p_dir.path_join("normal_depth.res"))
		ResourceSaver.save(res.strips, p_dir.path_join("strips.res"))
		res.albedo = ResourceLoader.load(p_dir.path_join("albedo.res"), "", ResourceLoader.CACHE_MODE_REPLACE)
		res.normal_depth = ResourceLoader.load(p_dir.path_join("normal_depth.res"), "", ResourceLoader.CACHE_MODE_REPLACE)
		res.strips = ResourceLoader.load(p_dir.path_join("strips.res"), "", ResourceLoader.CACHE_MODE_REPLACE)
	var mat := material(res)
	if p_dir != "":
		var mp := p_dir.path_join("material.tres")
		ResourceSaver.save(mat, mp)
		mat = ResourceLoader.load(mp, "", ResourceLoader.CACHE_MODE_REPLACE)
	res.material = mat
	return res


## Silhouette strips (impostor.gdshader): the card is STRIPS horizontal strips cut to the outline of
## the views, so the transparent surroundings are never shaded (about half the pixels of a full card).
const STRIPS := 8
const STRIP_STEPS := 32.0 # edges snap outward to 1/32 of the card width, plus one step of margin


## Row edges of one captured view (alpha > ~2 %), into strips at column p_index.
static func _strip_edges(img: Image, px: int, strips: Image, p_index: int) -> void:
	var data := img.get_data() # RGBA8
	var rows_per := px / STRIPS
	for k in STRIPS:
		var lo := px
		var hi := -1
		for y in range(k * rows_per, (k + 1) * rows_per, 2):
			var row := y * px * 4
			var x := 0
			while x < lo: # leftmost covered pixel
				if data[row + x * 4 + 3] > 5:
					lo = x
					break
				x += 1
			x = px - 1
			while x > hi: # rightmost
				if data[row + x * 4 + 3] > 5:
					hi = x
					break
				x -= 1
		var l := 1.0
		var r := 0.0
		if hi >= lo:
			l = clampf((floorf(float(lo) / px * STRIP_STEPS) - 1.0) / STRIP_STEPS, 0.0, 1.0)
			r = clampf((ceilf(float(hi + 1) / px * STRIP_STEPS) + 1.0) / STRIP_STEPS, 0.0, 1.0)
		strips.set_pixel(p_index, k, Color(l, r, 0.0))


## The strip card: STRIPS strips of 4 vertices. UV = (side 0/1, card v 0 top..1 bottom), UV2.x = strip
## (the shader places every vertex; the positions only give the mesh a size).
static func strip_mesh() -> ArrayMesh:
	var pos := PackedVector3Array()
	var uv := PackedVector2Array()
	var uv2 := PackedVector2Array()
	var idx := PackedInt32Array()
	for k in STRIPS:
		var first := pos.size()
		for corner in [[0, 0], [1, 0], [0, 1], [1, 1]]:
			var v := float(k + corner[1]) / STRIPS
			pos.append(Vector3(corner[0] - 0.5, 0.5 - v, 0.0))
			uv.append(Vector2(corner[0], v))
			uv2.append(Vector2(k, 0))
		idx.append_array([first, first + 1, first + 2, first + 1, first + 3, first + 2])
	var arr := []
	arr.resize(Mesh.ARRAY_MAX)
	arr[Mesh.ARRAY_VERTEX] = pos
	arr[Mesh.ARRAY_TEX_UV] = uv
	arr[Mesh.ARRAY_TEX_UV2] = uv2
	arr[Mesh.ARRAY_INDEX] = idx
	var m := ArrayMesh.new()
	m.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arr)
	return m


static func _hemi_decode(e: Vector2) -> Vector3:
	var p := Vector2(e.x + e.y, e.x - e.y) * 0.5
	return Vector3(p.x, 1.0 - absf(p.x) - absf(p.y), p.y).normalized()


static func material(r: Dictionary) -> ShaderMaterial:
	var m := ShaderMaterial.new()
	m.shader = IMPOSTOR_SHADER
	m.set_shader_parameter("albedo_atlas", r.albedo)
	m.set_shader_parameter("normal_depth_atlas", r.normal_depth)
	m.set_shader_parameter("frames", r.frames)
	m.set_shader_parameter("center_local", r.center)
	m.set_shader_parameter("radius_local", r.radius)
	if r.get("strips") != null:
		m.set_shader_parameter("strip_edges", r.strips)
		m.set_shader_parameter("use_strips", true)
	return m


## Distance (m) at which the object is switched to its impostor: where its bounding sphere is
## switch_screen_height of the screen height at a 70 degree vertical FOV.
static func switch_distance(radius: float) -> float:
	var frac: float = setting(SETTING_SWITCH, 0.1)
	return 2.0 * radius / (2.0 * tan(deg_to_rad(35.0)) * maxf(frac, 0.01))


## Where a node's impostor files go: next to its instanced scene / mesh file, else next to the edited scene.
static func output_dir(p_node: Node3D) -> String:
	var base := ""
	if p_node.scene_file_path != "":
		base = p_node.scene_file_path.get_basename()
	else:
		var mesh: Mesh = null
		if p_node is MeshInstance3D:
			mesh = (p_node as MeshInstance3D).mesh
		elif p_node is MultiMeshInstance3D and (p_node as MultiMeshInstance3D).multimesh:
			mesh = (p_node as MultiMeshInstance3D).multimesh.mesh
		if mesh and mesh.resource_path != "" and not mesh.resource_path.contains("::"):
			base = mesh.resource_path.get_basename()
		else:
			var owner_path := ""
			if p_node.owner:
				owner_path = p_node.owner.scene_file_path
			elif Engine.is_editor_hint() and EditorInterface.get_edited_scene_root():
				owner_path = EditorInterface.get_edited_scene_root().scene_file_path
			var dir := owner_path.get_base_dir() if owner_path != "" else "res://"
			base = dir.path_join("impostors").path_join(String(p_node.name).validate_filename())
	return base + "_impostor"


## Existing impostor node made for p_node (its child, or for a MultiMeshInstance3D its sibling), or null.
static func find_impostor(p_node: Node3D) -> GeometryInstance3D:
	var where: Node = p_node.get_parent() if p_node is MultiMeshInstance3D else p_node
	if where == null:
		return null
	for c in where.get_children():
		if c is GeometryInstance3D and c.has_meta("goghot_impostor") and String(c.get_meta("goghot_impostor")) == String(p_node.name):
			return c
	return null


## The impostor node for p_node (not added to the tree yet).
static func make_impostor_node(p_node: Node3D, r: Dictionary) -> GeometryInstance3D:
	var quad: Mesh = strip_mesh() if r.get("strips") != null else QuadMesh.new()
	var gi: GeometryInstance3D
	if p_node is MultiMeshInstance3D:
		var src := (p_node as MultiMeshInstance3D).multimesh
		var mm := MultiMesh.new()
		mm.transform_format = MultiMesh.TRANSFORM_3D
		mm.mesh = quad
		mm.instance_count = src.instance_count
		var a := AABB()
		for i in src.instance_count:
			var xf := src.get_instance_transform(i)
			mm.set_instance_transform(i, xf)
			var b: AABB = xf * (r.aabb as AABB)
			a = b if i == 0 else a.merge(b)
		var mmi := MultiMeshInstance3D.new()
		mmi.multimesh = mm
		mmi.transform = p_node.transform
		# the vertices are placed in the shader: cull with the real objects' box
		mmi.custom_aabb = a
		mmi.visibility_range_end = (p_node as GeometryInstance3D).visibility_range_end
		gi = mmi
	else:
		var mi := MeshInstance3D.new()
		mi.mesh = quad
		mi.custom_aabb = r.aabb
		gi = mi
	gi.name = String(p_node.name) + "Impostor"
	gi.set_meta("goghot_impostor", String(p_node.name))
	gi.material_override = r.material
	gi.visibility_range_begin = switch_distance(r.radius)
	# Not in Goghot GI: the tracer would see the 1 m quad at the origin. The full mesh stays in GI
	# (a visibility range does not remove it from the tracer).
	gi.gi_mode = GeometryInstance3D.GI_MODE_DISABLED
	return gi


## Rebake: give an existing impostor node the card mesh that matches r (strip card when it has strips).
static func set_card_mesh(gi: GeometryInstance3D, r: Dictionary) -> void:
	var m: Mesh = strip_mesh() if r.get("strips") != null else QuadMesh.new()
	if gi is MultiMeshInstance3D and (gi as MultiMeshInstance3D).multimesh:
		(gi as MultiMeshInstance3D).multimesh.mesh = m
	elif gi is MeshInstance3D:
		(gi as MeshInstance3D).mesh = m


## Geometry the impostor replaces (gets visibility_range_end = switch distance). No fade margin:
## a visibility fade moves alpha-tested foliage to the transparent pass, which is far slower.
static func replaced_geometry(p_node: Node3D) -> Array[GeometryInstance3D]:
	var out: Array[GeometryInstance3D] = []
	var stack: Array[Node] = [p_node]
	while not stack.is_empty():
		var n: Node = stack.pop_back()
		if n.has_meta("goghot_impostor"):
			continue
		if n is MeshInstance3D or n is MultiMeshInstance3D:
			out.append(n)
		if not (p_node is MultiMeshInstance3D):
			stack.append_array(n.get_children())
	return out


## For scripts (no undo): bake p_node, add or update its impostor, set the switch distance.
## (Coroutine: await it.)
static func apply(p_node: Node3D, p_dir: String = "") -> Dictionary:
	var r: Dictionary = await bake_parts(collect_parts(p_node), p_dir if p_dir != "" else output_dir(p_node))
	if r.is_empty():
		return r
	var d := switch_distance(r.radius)
	var old := find_impostor(p_node)
	if old:
		old.material_override = r.material
		set_card_mesh(old, r)
		old.visibility_range_begin = d
	else:
		var gi := make_impostor_node(p_node, r)
		var parent: Node = p_node.get_parent() if p_node is MultiMeshInstance3D else p_node
		parent.add_child(gi)
		gi.owner = p_node.owner if p_node.owner else p_node
	for g in replaced_geometry(p_node):
		g.visibility_range_end = d
	r.distance = d
	return r
