# Renders one test-bench scene along its fixed camera path and writes PNG frames + timings.
#
# Usage (normally called by tools/run.py):
#   godot --path goghot/testbench --rendering-driver vulkan --resolution 960x540 \
#         --script res://capture.gd -- <scene.json> <out_dir>
#         [gi_mode] [exposure]
# gi_mode: baseline (flat ambient, default) | inject_identity | inject_red (engine patch 1 checks) | screen_probe (phase 2) | rt (phase 3) | node (phase 6: PotatoEaterGI node)
#          | godot_ssil (SSIL + SSAO) | godot_sdfgi (SDFGI) | godot_voxelgi (VoxelGI baked at load; dynamic objects not baked)
#          native Godot GI, default settings, for comparison
# exposure: fixed (default, exposure 1, comparable to Cycles) | auto (histogram auto exposure, GDScript proto) | auto_cpp (GDExtension)
#
# Scene JSON is shared with tools/blender_ref.py so Godot and Cycles build the same scene.
# Light units (non-physical Godot mode):
#   sun.energy E   -> Godot DirectionalLight3D.light_energy = E   (Cycles sun strength = pi * E)
#   point.energy E -> Godot OmniLight3D energy E, inverse-square   (Cycles point power = 4 * pi^2 * E)
#   emission c * s -> radiance c * s in both
#   sky color L    -> background radiance L in both
extends SceneTree

# Physical light units (run.py --units physical writes override.cfg): same rendered result as the
# default mode, expressed in photometric units. Camera: CameraAttributesPractical (ISO 100, exposure
# normalization N = 100 / 3072007); sun lux = pi / N, omni lumens = 4 pi^2 / N, spot lumens = pi^2 / N,
# emission nits = 1 / N, background intensity = 1 / N (energies / multipliers as in the default mode).
var soak_seconds := 0.0 # > 0: soak test instead of a capture (see _soak)
var physical := false
var anim_nodes := [] # [node, object spec] of objects with keys
const PHYS_N := 100.0 / 3072007.0

const WARMUP_FRAMES := 90 # long enough for GI history + multi-bounce feedback to converge (flicker = steady state)

var spec: Dictionary
var camera: Camera3D
var env: Environment
var light_nodes := [] # [Light3D, spec dict]
var skinned := [] # [Skeleton3D, object spec, mesh spec]
var gi_mode := "baseline"
var exposure_mode := "fixed"
var inject_effect: CompositorEffect
var exposure_effect: CompositorEffect
var gi_effect: CompositorEffect
var gi_params := {} # property overrides for the GI effect (bench experiments only); "exposure.<name>": exposure effect


func _v3(a: Array) -> Vector3:
	return Vector3(a[0], a[1], a[2])


# Spec colors are linear (like Cycles). Godot Color properties are sRGB-encoded, so convert.
func _col(a: Array) -> Color:
	return Color(a[0], a[1], a[2]).linear_to_srgb()


# glTF object: {"type": "gltf", "path": <under assets/>, "center", "rot_y"}. Materials are made pure
# diffuse like the other scenes and blender_ref.py: Lambert, metallic 0, specular 0 (albedo texture,
# normal map, alpha mask and double sidedness kept).
func _load_gltf(o: Dictionary) -> Node3D:
	var path := ProjectSettings.globalize_path("res://assets/" + str(o.path))
	var doc := GLTFDocument.new()
	var state := GLTFState.new()
	var err := doc.append_from_file(path, state)
	if err != OK:
		push_error("glTF load failed: " + path)
		return Node3D.new()
	var scn: Node3D = doc.generate_scene(state)
	scn.position = _v3(o.get("center", [0, 0, 0]))
	scn.rotation_degrees.y = o.get("rot_y", 0.0)
	for mi: MeshInstance3D in scn.find_children("*", "MeshInstance3D", true, false):
		for i in mi.mesh.get_surface_count():
			var m := mi.mesh.surface_get_material(i) as BaseMaterial3D
			if m == null:
				continue
			m.diffuse_mode = BaseMaterial3D.DIFFUSE_LAMBERT
			m.metallic = 0.0
			m.metallic_texture = null
			m.metallic_specular = 0.0
	return scn


# multimesh: boxes of one size, "instances": [[x, y, z, rot_y], ...]
# csg: box "size" at "center" minus box "holes": [{"center", "size"}] (CSGBox3D subtraction)
# gridmap: box "item_size" in cells "cells": [[i, j, k], ...] of "cell_size" (centered), node at "center"
func _build_special(o: Dictionary, mat: Material) -> Node3D:
	match o.type:
		"multimesh":
			var bm := BoxMesh.new()
			bm.size = _v3(o.size)
			var mm := MultiMesh.new()
			mm.transform_format = MultiMesh.TRANSFORM_3D
			mm.mesh = bm
			mm.instance_count = o.instances.size()
			for i in o.instances.size():
				var t: Array = o.instances[i]
				mm.set_instance_transform(i, Transform3D(Basis(Vector3.UP, deg_to_rad(t[3])), Vector3(t[0], t[1], t[2])))
			var mmi := MultiMeshInstance3D.new()
			mmi.multimesh = mm
			mmi.material_override = mat
			return mmi
		"csg":
			var c := CSGBox3D.new()
			c.size = _v3(o.size)
			c.position = _v3(o.center)
			c.material = mat
			for hole: Dictionary in o.get("holes", []):
				var h := CSGBox3D.new()
				h.size = _v3(hole.size)
				h.position = _v3(hole.center) - _v3(o.center)
				h.operation = CSGShape3D.OPERATION_SUBTRACTION
				c.add_child(h)
			return c
		"gridmap":
			var lib := MeshLibrary.new()
			var bm2 := BoxMesh.new()
			bm2.size = _v3(o.item_size)
			bm2.material = mat
			lib.create_item(0)
			lib.set_item_mesh(0, bm2)
			var gm := GridMap.new()
			gm.mesh_library = lib
			gm.cell_size = _v3(o.cell_size)
			gm.position = _v3(o.get("center", [0, 0, 0]))
			for c2: Array in o.cells:
				gm.set_cell_item(Vector3i(int(c2[0]), int(c2[1]), int(c2[2])), 0)
			return gm
	return Node3D.new()


func _local_to_root(n: Node3D, root: Node3D) -> Transform3D:
	var t := n.transform
	var p := n.get_parent()
	while p != null and p != root:
		if p is Node3D:
			t = p.transform * t
		p = p.get_parent()
	return t


func _build(root: Node3D) -> void:
	var mats := {}
	for name in spec.materials:
		var m: Dictionary = spec.materials[name]
		var mat := StandardMaterial3D.new()
		mat.albedo_color = _col(m.get("albedo", [0.8, 0.8, 0.8]))
		if m.has("alpha"): # alpha blended (glass): Cycles uses the same alpha (transparent shadows: see cast_shadow)
			mat.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
			mat.albedo_color.a = m.alpha
		mat.roughness = m.get("roughness", 1.0)
		mat.metallic = m.get("metallic", 0.0)
		mat.metallic_specular = 0.0 if m.get("specular", 0.0) == 0.0 else 0.5
		mat.diffuse_mode = BaseMaterial3D.DIFFUSE_LAMBERT # Cycles Principled diffuse is Lambertian (Godot default is Burley)
		if m.has("albedo_texture"):
			var img := Image.load_from_file(ProjectSettings.globalize_path("res://assets/" + str(m.albedo_texture)))
			mat.albedo_texture = ImageTexture.create_from_image(img)
			mat.texture_filter = BaseMaterial3D.TEXTURE_FILTER_LINEAR # no mipmaps: Cycles does not mip either
		if m.has("alpha_scissor"):
			mat.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
			mat.alpha_scissor_threshold = m.alpha_scissor
		if m.get("double_sided", false):
			mat.cull_mode = BaseMaterial3D.CULL_DISABLED
		if m.has("emission"):
			mat.emission_enabled = true
			mat.emission = _col(m.emission)
			mat.emission_energy_multiplier = m.get("emission_strength", 1.0)
		if m.has("emission_texture"): # emission = (emission + texture) * strength (Godot's add operator)
			mat.emission_enabled = true
			if not m.has("emission"):
				mat.emission = Color(0, 0, 0)
			mat.emission_energy_multiplier = m.get("emission_strength", 1.0)
			var eimg := Image.load_from_file(ProjectSettings.globalize_path("res://assets/" + str(m.emission_texture)))
			mat.emission_texture = ImageTexture.create_from_image(eimg)
			mat.texture_filter = BaseMaterial3D.TEXTURE_FILTER_LINEAR
		if physical and mat.emission_enabled:
			mat.emission_intensity = 1.0 / PHYS_N
		mats[name] = mat

	for o: Dictionary in spec.objects:
		if o.type == "gltf":
			root.add_child(_load_gltf(o))
			continue
		if o.type == "multimesh" or o.type == "csg" or o.type == "gridmap":
			root.add_child(_build_special(o, mats[o.material]))
			continue
		var mi := MeshInstance3D.new()
		match o.type:
			"box":
				var bm := BoxMesh.new()
				bm.size = _v3(o.size)
				mi.mesh = bm
			"sphere": # size = diameter
				var sm := SphereMesh.new()
				sm.radius = float(o.size) * 0.5
				sm.height = float(o.size)
				mi.mesh = sm
			"cylinder": # size = [diameter, height]
				var cm := CylinderMesh.new()
				cm.top_radius = float(o.size[0]) * 0.5
				cm.bottom_radius = cm.top_radius
				cm.height = float(o.size[1])
				mi.mesh = cm
			"skinned":
				_build_skinned(mi, o)
			"quad":
				# QuadMesh faces local +Z; spec gives the world normal and up (right = up x normal).
				var qm := QuadMesh.new()
				qm.size = Vector2(o.size[0], o.size[1])
				mi.mesh = qm
			_:
				push_error("unknown object type " + str(o.type))
				continue
		mi.material_override = mats[o.material]
		mi.position = _v3(o.center)
		if o.type == "quad":
			var nrm := _v3(o.normal).normalized()
			var right := _v3(o.up).cross(nrm).normalized()
			mi.basis = Basis(right, nrm.cross(right), nrm)
		else:
			mi.rotation_degrees.y = o.get("rot_y", 0.0)
		root.add_child(mi)
		if o.has("keys"):
			anim_nodes.append([mi, o])
		if not o.get("cast_shadow", true):
			mi.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF

	for l: Dictionary in spec.lights:
		var node: Light3D
		match l.type:
			"sun":
				var d := DirectionalLight3D.new()
				d.light_angular_distance = 0.5
				node = d
			"point":
				var p := OmniLight3D.new()
				p.omni_attenuation = 2.0 # inverse-square, to match Cycles
				p.omni_range = 100.0
				node = p
			"spot":
				# Cone half angle "angle"; edge falloff 1 - rim^(1 / spot_attenuation), nearly hard with the
				# default 0.05 (Cycles: spot blend "blend", default 0.05).
				var sp := SpotLight3D.new()
				sp.spot_attenuation = 2.0 # inverse-square distance falloff
				sp.spot_range = 100.0
				sp.spot_angle = l.angle
				sp.spot_angle_attenuation = l.get("cone_attenuation", 0.05)
				node = sp
			"area":
				# Rectangle "size" [w, h] (local X / Y), emitting along "direction" (-Z), "up" orients
				# the width; energy normalized by the area (Godot default); inverse-square window.
				var ar := AreaLight3D.new()
				ar.area_size = Vector2(l.size[0], l.size[1])
				ar.area_normalize_energy = true
				ar.set_param(Light3D.PARAM_ATTENUATION, 2.0)
				ar.set_param(Light3D.PARAM_RANGE, 100.0)
				node = ar
			_:
				push_error("unknown light type " + str(l.type))
				continue
		node.shadow_enabled = true
		if physical:
			if node is DirectionalLight3D:
				node.light_intensity_lux = PI / PHYS_N
			elif node is SpotLight3D:
				node.light_intensity_lumens = PI * PI / PHYS_N
			elif node is AreaLight3D:
				node.light_intensity_lumens = 2.0 * PI * PI / PHYS_N
			else:
				node.light_intensity_lumens = 4.0 * PI * PI / PHYS_N
		root.add_child(node)
		light_nodes.append([node, l])

	env = Environment.new()
	env.background_mode = Environment.BG_COLOR
	# Baseline "no GI": flat, unoccluded ambient equal to the sky radiance. GI work replaces this.
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_energy = 1.0
	env.ambient_light_sky_contribution = 0.0 # no Sky resource: otherwise fog ambient would read a black sky
	env.reflected_light_source = Environment.REFLECTION_SOURCE_DISABLED
	env.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	env.tonemap_exposure = 1.0
	if physical:
		env.background_intensity = 1.0 / PHYS_N # ambient light color is used unscaled by Godot: unchanged
	if spec.sky.has("panorama"):
		# Directional sky: "panorama" (equirectangular, sRGB PNG under assets/), times "energy"; "color" is its
		# average radiance (used by the rt mode's uniform sky). Ambient (baseline) comes from the sky.
		var pano := PanoramaSkyMaterial.new()
		pano.panorama = ImageTexture.create_from_image(Image.load_from_file(ProjectSettings.globalize_path("res://assets/" + str(spec.sky.panorama))))
		pano.energy_multiplier = spec.sky.get("energy", 1.0)
		var sky := Sky.new()
		sky.sky_material = pano
		env.background_mode = Environment.BG_SKY
		env.sky = sky
		env.ambient_light_source = Environment.AMBIENT_SOURCE_SKY
		env.ambient_light_sky_contribution = 1.0
	if spec.has("fog"):
		# Godot: extinction = density, scattering = albedo * density (matches Cycles scatter+absorption).
		var fog: Dictionary = spec.fog
		env.volumetric_fog_enabled = true
		env.volumetric_fog_density = fog.density
		env.volumetric_fog_albedo = _col(fog.get("albedo", [1, 1, 1]))
		env.volumetric_fog_anisotropy = fog.get("anisotropy", 0.0)
		env.volumetric_fog_length = fog.get("length", 150.0)
		env.volumetric_fog_ambient_inject = 1.0
		env.volumetric_fog_sky_affect = 1.0
		env.volumetric_fog_temporal_reprojection_enabled = true
	var we := WorldEnvironment.new()
	we.environment = env
	var effects := []
	if gi_mode.begins_with("inject_"):
		# Engine patch 1 validation (see gi_inject_test.gd).
		inject_effect = load("res://gi_inject_test.gd").new()
		effects.append(inject_effect)
	elif gi_mode == "screen_probe" or gi_mode == "rt":
		# screen_probe: phase 2 (screen trace + sky). rt: phase 3 (+ hardware RT world tracer and
		# radiance cache, scene fed by a GoghotGIScene node).
		gi_effect = ClassDB.instantiate("GoghotScreenProbeGI")
		gi_effect.world_tracing = gi_mode == "rt"
		for k in gi_params:
			if not k.begins_with("exposure."):
				gi_effect.set(k, gi_params[k])
		effects.append(gi_effect)
		effects.append(gi_effect.create_color_capture())
		if gi_mode == "rt":
			var scene_node: Node = ClassDB.instantiate("GoghotGIScene")
			scene_node.gi = gi_effect
			root.add_child(scene_node)
	elif gi_mode == "node":
		# Phase 6: one PotatoEaterGI node does all the wiring (compositor, scene collection, sky).
		var node: Node = ClassDB.instantiate("PotatoEaterGI")
		var node_props := node.get_property_list().map(func(p): return p.name)
		for k in gi_params: # node properties (quality, tracer, ...), else properties of its GoghotScreenProbeGI
			if k.begins_with("exposure."):
				continue
			if k in node_props:
				node.set(k, gi_params[k])
			else:
				node.get_effect().set(k, gi_params[k])
		root.add_child(node)
	elif gi_mode == "godot_ssil":
		env.ssil_enabled = true
		env.ssao_enabled = true
	elif gi_mode == "godot_sdfgi":
		env.sdfgi_enabled = true
	elif gi_mode == "godot_voxelgi" or gi_mode == "godot_voxelgi_interior":
		var vgi := VoxelGI.new()
		var box := AABB()
		var first := true
		for c: VisualInstance3D in root.find_children("*", "VisualInstance3D", true, false):
			if c is GeometryInstance3D:
				var a: AABB = _local_to_root(c, root) * c.get_aabb()
				box = a if first else box.merge(a)
				first = false
		for gmap: GridMap in root.find_children("*", "GridMap", true, false):
			for cell: Vector3i in gmap.get_used_cells():
				var a2 := AABB(gmap.position + gmap.map_to_local(cell) - gmap.cell_size * 0.5, gmap.cell_size)
				box = a2 if first else box.merge(a2)
				first = false
		box = box.grow(0.5)
		vgi.position = box.get_center()
		vgi.size = box.size
		root.add_child(vgi)
		if gi_mode == "godot_voxelgi_interior": # VoxelGIData.interior: no sky light through the probe
			var data := VoxelGIData.new()
			data.interior = true
			vgi.data = data # bake() reuses existing data and keeps its settings
		vgi.bake.call_deferred() # needs the scene in the tree
	elif gi_mode != "baseline":
		push_error("unknown gi mode " + gi_mode)
	if exposure_mode == "auto" or exposure_mode == "auto_cpp":
		if exposure_mode == "auto_cpp":
			exposure_effect = ClassDB.instantiate("GoghotHistogramExposure") # GDExtension (addons/goghot)
		else:
			exposure_effect = load("res://proto/histogram_exposure.gd").new() # GDScript prototype
		exposure_effect.fixed_dt = 1.0 / 60.0 # deterministic adaptation per captured frame
		for k in gi_params:
			if k.begins_with("exposure."):
				exposure_effect.set(k.substr(9), gi_params[k])
		effects.append(exposure_effect)
	elif exposure_mode != "fixed":
		push_error("unknown exposure mode " + exposure_mode)
	if not effects.is_empty():
		var comp := Compositor.new()
		comp.compositor_effects = effects
		we.compositor = comp
	root.add_child(we)
	_apply_frame(0)

	camera = Camera3D.new()
	camera.fov = spec.camera.get("fov_y", 50.0)
	camera.near = 0.05
	camera.far = 500.0
	if physical:
		camera.attributes = CameraAttributesPractical.new() # exposure normalization PHYS_N
	root.add_child(camera)
	camera.current = true


# Skinned prism ("skinned_meshes" arrays + bone chain along +Y, bone k rest at k * bone_step).
func _build_skinned(mi: MeshInstance3D, o: Dictionary) -> void:
	var m: Dictionary = spec.skinned_meshes[o.mesh]
	var arr := []
	arr.resize(Mesh.ARRAY_MAX)
	var v := PackedVector3Array()
	var n := PackedVector3Array()
	for p in m.vertices:
		v.push_back(Vector3(p[0], p[1], p[2]))
	for p in m.normals:
		n.push_back(Vector3(p[0], p[1], p[2]))
	var b := PackedInt32Array()
	var w := PackedFloat32Array()
	for i in m.bones.size():
		for k in 4:
			b.push_back(int(m.bones[i][k]))
			w.push_back(float(m.weights[i][k]))
	arr[Mesh.ARRAY_VERTEX] = v
	arr[Mesh.ARRAY_NORMAL] = n
	arr[Mesh.ARRAY_BONES] = b
	arr[Mesh.ARRAY_WEIGHTS] = w
	arr[Mesh.ARRAY_INDEX] = PackedInt32Array(m.indices)
	var am := ArrayMesh.new()
	am.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arr)
	mi.mesh = am
	var sk := Skeleton3D.new()
	var skin := Skin.new()
	for k in int(m.bone_count):
		sk.add_bone("b%d" % k)
		if k > 0:
			sk.set_bone_parent(k, k - 1)
			sk.set_bone_rest(k, Transform3D(Basis(), Vector3(0, m.bone_step, 0)))
		skin.add_bind(k, Transform3D(Basis(), Vector3(0, -k * m.bone_step, 0))) # inverse rest global
	sk.reset_bone_poses()
	mi.add_child(sk)
	mi.skin = skin
	mi.skeleton = NodePath(sk.name)
	skinned.append([sk, o, m])


func _apply_skinned(f: int) -> void:
	var hold: int = spec.camera.get("hold_frames", 0)
	for s in skinned:
		var sk: Skeleton3D = s[0]
		var a: Dictionary = s[1].anim
		for k in int(s[2].bone_count):
			var ang := deg_to_rad(a.amplitude) * sin(a.speed * max(f - hold, 0) + a.phase + 0.6 * k) if f >= hold else deg_to_rad(a.amplitude) * sin(a.phase + 0.6 * k)
			sk.set_bone_pose_rotation(k, Quaternion(Vector3(0, 0, 1), ang))


# Value of `field` at frame f. Objects may carry "keys": [{"frame": F, <field>: value}, ...]
# (linear interpolation, clamped). Must match tools/blender_ref.py keyed().
func _keyed(o: Dictionary, field: String, f: int) -> Variant:
	var keys: Array = o.get("keys", []).filter(func(k): return k.has(field))
	if keys.is_empty():
		return o[field]
	if f <= keys[0].frame:
		return keys[0][field]
	for i in range(1, keys.size()):
		if f <= keys[i].frame:
			var t := float(f - keys[i - 1].frame) / float(keys[i].frame - keys[i - 1].frame)
			var a = keys[i - 1][field]
			var b = keys[i][field]
			if a is Array:
				return range(a.size()).map(func(k): return lerpf(a[k], b[k], t))
			return lerpf(a, b, t)
	return keys[-1][field]


func _apply_frame(f: int) -> void:
	_apply_skinned(f)
	for pair in anim_nodes: # objects with "keys": keyed "center" and / or "visible" (0 / 1)
		var nd: Node3D = pair[0]
		var od: Dictionary = pair[1]
		if od.has("center"):
			nd.position = _v3(_keyed(od, "center", f))
		if od.has("visible") or od.get("keys", []).any(func(k): return k.has("visible")):
			nd.visible = float(_keyed(od, "visible", f)) > 0.5
	for pair in light_nodes:
		var node: Light3D = pair[0]
		var l: Dictionary = pair[1]
		node.light_color = _col(_keyed(l, "color", f))
		if physical: # Godot tints lights by their color temperature (6500 K default): divide it out
			var cc: Color = node.get_correlated_color().srgb_to_linear()
			var lc: Color = node.light_color.srgb_to_linear()
			node.light_color = Color(lc.r / cc.r, lc.g / cc.g, lc.b / cc.b).linear_to_srgb()
		node.light_energy = _keyed(l, "energy", f)
		if node is DirectionalLight3D:
			var dir := _v3(_keyed(l, "direction", f)).normalized()
			node.look_at_from_position(Vector3.ZERO, dir, Vector3.UP if absf(dir.y) < 0.99 else Vector3.FORWARD)
		else:
			node.position = _v3(_keyed(l, "position", f))
			if node is SpotLight3D or node is AreaLight3D:
				var sdir := _v3(_keyed(l, "direction", f)).normalized()
				var up := _v3(l.get("up", [0, 1, 0])) if absf(sdir.y) < 0.99 or l.has("up") else Vector3.FORWARD
				node.look_at_from_position(node.position, node.position + sdir, up)
	var sky_col := _col(_keyed(spec.sky, "color", f)) # (panorama skies: unused by Godot, average for rt mode)
	env.background_color = sky_col
	env.ambient_light_color = sky_col
	if gi_effect:
		var sky_lin: Array = _keyed(spec.sky, "color", f)
		gi_effect.sky_color = Color(sky_lin[0], sky_lin[1], sky_lin[2]) # linear radiance for missed rays
	if inject_effect:
		var lin: Array = _keyed(spec.sky, "color", f)
		inject_effect.ambient = Color(lin[0], lin[1], lin[2]) if gi_mode == "inject_identity" else Color(1.0, 0.0, 0.0)


# Returns [position, target] for frame index f.
func _camera_at(f: int) -> Array:
	var path: Array = spec.camera.path
	var hold: int = spec.camera.get("hold_frames", 0)
	if f < hold or path.size() == 1:
		return [_v3(path[0].position), _v3(path[0].target)]
	f -= hold
	for i in range(1, path.size()):
		var n: int = path[i].frames
		if f <= n:
			var t := float(f) / n
			t = t * t * (3.0 - 2.0 * t)
			return [_v3(path[i - 1].position).lerp(_v3(path[i].position), t), _v3(path[i - 1].target).lerp(_v3(path[i].target), t)]
		f -= n
	return [_v3(path[-1].position), _v3(path[-1].target)]


# GPU ms between "goghot_<pass>_begin" / "_end" timestamp pairs of the last measured frame.
func _goghot_timings() -> Dictionary:
	var rd := RenderingServer.get_rendering_device()
	var begins := {}
	var out := {}
	for i in rd.get_captured_timestamps_count():
		var name := rd.get_captured_timestamp_name(i)
		if not name.begins_with("goghot_"):
			continue
		if name.ends_with("_begin"):
			begins[name.trim_suffix("_begin")] = rd.get_captured_timestamp_gpu_time(i)
		elif name.ends_with("_end"):
			var key := name.trim_suffix("_end")
			if begins.has(key):
				out[key.trim_prefix("goghot_")] = (rd.get_captured_timestamp_gpu_time(i) - begins[key]) / 1e6
	return out


# Frames that get a converged reference: mid-motion and last (when there is motion after the hold).
func _conv_frames(n: int) -> Array:
	var hold: int = spec.camera.get("hold_frames", 0)
	if n - hold < 2:
		return []
	return [hold + (n - hold) / 2, n - 1]


func _total_frames() -> int:
	var n: int = spec.camera.get("hold_frames", 0)
	for i in range(1, spec.camera.path.size()):
		n += int(spec.camera.path[i].frames)
	return max(n, 1)


func _initialize() -> void:
	var args := OS.get_cmdline_user_args()
	if args.size() < 2:
		printerr("usage: -- <scene.json> <out_dir>")
		quit(2)
		return
	spec = JSON.parse_string(FileAccess.get_file_as_string(args[0]))
	if spec == null:
		printerr("cannot parse ", args[0])
		quit(2)
		return
	var out_dir: String = args[1]
	if args.size() > 2:
		gi_mode = args[2]
	if args.size() > 3:
		exposure_mode = args[3]
	physical = bool(ProjectSettings.get_setting("rendering/lights_and_shadows/use_physical_light_units", false))
	if args.size() > 4 and not args[4].is_empty():
		gi_params = JSON.parse_string(args[4])
	if args.size() > 5 and not args[5].is_empty():
		soak_seconds = float(args[5])
	DirAccess.make_dir_recursive_absolute(out_dir)

	var root := Node3D.new()
	get_root().add_child(root)
	_build(root)
	_run.call_deferred(out_dir)


# Soak test: loops the scene's camera path and animation for soak_seconds; every ~10 s logs video
# memory (RenderingServer total / texture / buffer bytes) and GPU time. Every 60 s it switches the
# PotatoEaterGI quality preset (Low <-> High, reallocating GI resources) when a PotatoEaterGI node is present.
func _soak(out_dir: String) -> void:
	var vp_rid := get_root().get_viewport_rid()
	RenderingServer.viewport_set_measure_render_time(vp_rid, true)
	var n := _total_frames()
	var gi_node: Node = null
	for c in get_root().find_children("*", "PotatoEaterGI", true, false):
		gi_node = c
	var t0 := Time.get_ticks_msec()
	var samples := []
	var f := 0
	var next_log := 0.0
	var next_switch := 60.0
	while true:
		var t := (Time.get_ticks_msec() - t0) / 1000.0
		if t >= soak_seconds:
			break
		var fi := f % n
		var pt := _camera_at(fi)
		camera.look_at_from_position(pt[0], pt[1], Vector3.UP)
		_apply_frame(fi)
		await RenderingServer.frame_post_draw
		f += 1
		if t >= next_log:
			next_log += 10.0
			samples.append({
				"t": t, "frame": f,
				"vram_total": RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VIDEO_MEM_USED),
				"vram_texture": RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED),
				"vram_buffer": RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_BUFFER_MEM_USED),
				"gpu_ms": RenderingServer.viewport_get_measured_render_time_gpu(vp_rid),
			})
		if gi_node and t >= next_switch:
			next_switch += 60.0
			gi_node.quality = 0 if gi_node.quality != 0 else 2
	var fa := FileAccess.open(out_dir.path_join("soak.json"), FileAccess.WRITE)
	fa.store_string(JSON.stringify({"seconds": soak_seconds, "frames": f, "samples": samples, "device": RenderingServer.get_video_adapter_name(), "gi_mode": gi_mode}, "	"))
	fa.close()
	print("SOAK: %d frames, %d samples" % [f, samples.size()])
	quit(0)


func _run(out_dir: String) -> void:
	if soak_seconds > 0.0:
		await _soak(out_dir)
		return
	var vp_rid := get_root().get_viewport_rid()
	RenderingServer.viewport_set_measure_render_time(vp_rid, true)

	var n := _total_frames()
	var gpu_ms := []
	var pass_ms := {} # goghot pass name -> per-frame GPU ms (from RD timestamps)
	for f in range(-WARMUP_FRAMES, n):
		var pt := _camera_at(max(f, 0))
		camera.look_at_from_position(pt[0], pt[1], Vector3.UP)
		_apply_frame(max(f, 0))
		if f == -1 and exposure_effect:
			exposure_effect.snap = true # warmup done (fog/TAA converged): start the capture adapted
		await RenderingServer.frame_post_draw
		if f < 0:
			continue
		gpu_ms.append(RenderingServer.viewport_get_measured_render_time_gpu(vp_rid))
		var marks := _goghot_timings()
		for k in marks:
			if not pass_ms.has(k):
				pass_ms[k] = []
			pass_ms[k].append(marks[k])
		var img := get_root().get_texture().get_image()
		img.save_png(out_dir.path_join("frame_%04d.png" % f))

	# Motion lag reference: the same pose (camera, lights, objects of frame f) rendered converged, held
	# for WARMUP_FRAMES; run.py compares it with the in-motion frame f (ghosting / temporal lag).
	var conv := _conv_frames(n)
	for f in conv:
		var pt2 := _camera_at(f)
		for k in WARMUP_FRAMES:
			camera.look_at_from_position(pt2[0], pt2[1], Vector3.UP)
			_apply_frame(f)
			await RenderingServer.frame_post_draw
		get_root().get_texture().get_image().save_png(out_dir.path_join("conv_%04d.png" % f))

	var meta := {
		"frames": n,
		"hold_frames": spec.camera.get("hold_frames", 0),
		"resolution": [get_root().size.x, get_root().size.y],
		"gpu_ms": gpu_ms,
		"pass_ms": pass_ms,
		"device": RenderingServer.get_video_adapter_name(),
		"gi_mode": gi_mode,
		"exposure": exposure_mode,
		"gi_params": gi_params,
		"conv_frames": conv,
	}
	var fa := FileAccess.open(out_dir.path_join("capture.json"), FileAccess.WRITE)
	fa.store_string(JSON.stringify(meta, "\t"))
	fa.close()
	print("CAPTURE: wrote %d frames to %s" % [n, out_dir])
	quit(0)
