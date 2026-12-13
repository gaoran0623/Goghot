#include "gi_scene.h"
#include <godot_cpp/core/object.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/light3d.hpp>

#include <algorithm>

#include "screen_probe_gi.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/skin.hpp>
#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/camera_attributes.hpp>
#include <godot_cpp/classes/camera_attributes_physical.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/math.hpp>
#include <godot_cpp/classes/environment.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/classes/world3d.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/directional_light3d.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/geometry_instance3d.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/multi_mesh.hpp>
#include <godot_cpp/classes/multi_mesh_instance3d.hpp>
#include <godot_cpp/classes/csg_shape3d.hpp>
#include <godot_cpp/classes/grid_map.hpp>
#include <godot_cpp/classes/spot_light3d.hpp>
#include <godot_cpp/classes/area_light3d.hpp>
#include <godot_cpp/classes/omni_light3d.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>

using namespace godot;

static constexpr double Math_PI_CONST = 3.14159265358979323846;
static constexpr uint64_t MM_REFRESH_FRAMES = 60;
static constexpr uint64_t NODE_REFRESH_FRAMES = 30; // per node attribute refresh period (staggered)
static constexpr uint32_t NODE_SLICE_FRAMES = 16; // static nodes re-read every 16 frames (staggered)
static constexpr uint32_t FEED_SLICE_FRAMES = 240; // with the engine feed: safety re-read of unchanged nodes
// Ray tracing fallback mesh: largest LOD error allowed, relative to the mesh's longest axis (_get_mesh).
static constexpr float FALLBACK_ERROR = 0.02f; // GOGHOT_FALLBACK_ERROR overrides (0 = full meshes)
static constexpr int MM_AGGREGATE_MIN = 32; // MultiMeshes with at least this many instances are merged
static constexpr uint64_t MM_AGGREGATE_MAX_TRIS = 8000000; // ... unless the merged mesh would exceed this

namespace goghot {

// Stagger key for the per-node refresh / slice periods. The raw instance id must not be used
// directly: instancing the same scene many times allocates a fixed number of objects per copy,
// so ids of e.g. every grass chunk's ground mesh can share one residue mod 16 and all their
// re-reads land in the same frame (517 meshes -> a ~20 ms hitch every 16 frames). Mix the id
// first (splitmix64 finalizer) so the residues are uniform.
static inline uint64_t _stagger_key(uint64_t p_id) {
	uint64_t z = p_id + 0x9E3779B97F4A7C15ull;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31);
}

std::shared_ptr<const GIMeshCPU> GoghotGIScene::_get_mesh(const Ref<Resource> &p_res) {
	Ref<Mesh> mesh = p_res;
	if (mesh.is_null()) {
		return nullptr;
	}
	const uint64_t id = mesh->get_rid().get_id();
	auto it = mesh_cache.find(id);
	if (it != mesh_cache.end()) {
		return it->second;
	}
	new_meshes++;
	static const float fallback_error = []() {
		const String e = OS::get_singleton()->get_environment("GOGHOT_FALLBACK_ERROR");
		return e.is_empty() ? FALLBACK_ERROR : float(e.to_float());
	}();
	auto m = std::make_shared<GIMeshCPU>();
	m->id = id;
	for (int s = 0; s < mesh->get_surface_count(); s++) {
		Array arrays = mesh->surface_get_arrays(s);
		PackedVector3Array pos = arrays[Mesh::ARRAY_VERTEX];
		PackedVector3Array nrm = arrays[Mesh::ARRAY_NORMAL];
		PackedInt32Array idx = arrays[Mesh::ARRAY_INDEX];
		PackedVector2Array uv = arrays[Mesh::ARRAY_TEX_UV];
		GIMeshCPU::Surface surf;
		surf.source_surface = s;
		surf.has_normal = !nrm.is_empty();
		surf.has_tangent = !PackedFloat32Array(arrays[Mesh::ARRAY_TANGENT]).is_empty();
		surf.vertex_base = uint32_t(m->positions.size() / 3);
		surf.vertex_count = uint32_t(pos.size());
		surf.index_base = uint32_t(m->indices.size());
		// Surfaces with a cluster LOD DAG (MeshClusterLOD) that nothing deforms: trace the DAG cut whose error
		// stays within FALLBACK_ERROR of the mesh size, with only the vertices it uses (the full vertex array of
		// a scanned mesh is most of its memory). Deformed meshes keep the full vertex array: their BLAS reads
		// the engine's skinned vertex buffer with these indices.
		const bool deformable = !PackedInt32Array(arrays[Mesh::ARRAY_BONES]).is_empty() || RenderingServer::get_singleton()->mesh_get_blend_shape_count(mesh->get_rid()) > 0;
		if (!idx.is_empty() && fallback_error > 0.0f && !deformable) {
			const Dictionary sd = RenderingServer::get_singleton()->mesh_get_surface(mesh->get_rid(), s);
			const Array cluster_lod = sd.get("cluster_lod", Array());
			if (cluster_lod.size() == 3) {
				const PackedInt32Array c_indices = cluster_lod[0];
				const PackedInt32Array c_info = cluster_lod[1];
				const PackedFloat32Array c_bounds = cluster_lod[2];
				const float max_error = fallback_error * MAX(mesh->get_aabb().get_longest_axis_size(), 1e-4f);
				const int64_t count = MIN(c_info.size() / 4, c_bounds.size() / 16);
				std::vector<int32_t> remap(pos.size(), -1);
				std::vector<uint32_t> cut;
				bool valid = count > 0;
				for (int64_t c = 0; c < count && valid; c++) {
					if (c_bounds[c * 16 + 4] <= max_error && c_bounds[c * 16 + 9] > max_error) {
						const int64_t from = c_info[c * 4 + 0];
						const int64_t n = c_info[c * 4 + 1];
						valid = from >= 0 && from + n <= c_indices.size();
						for (int64_t k = 0; k < n && valid; k++) {
							const int32_t v = c_indices[from + k];
							valid = v >= 0 && v < pos.size();
							if (valid) {
								if (remap[v] < 0) {
									remap[v] = int32_t(m->positions.size() / 3) - int32_t(surf.vertex_base);
									m->positions.insert(m->positions.end(), { pos[v].x, pos[v].y, pos[v].z });
									const Vector3 nv = v < nrm.size() ? nrm[v] : Vector3(0, 1, 0);
									m->normals.insert(m->normals.end(), { nv.x, nv.y, nv.z, 0.0f });
									const Vector2 t = v < uv.size() ? uv[v] : Vector2();
									m->uvs.insert(m->uvs.end(), { t.x, t.y });
								}
								cut.push_back(uint32_t(remap[v]));
							}
						}
					}
				}
				if (valid && cut.size() >= 3) {
					surf.vertex_count = uint32_t(m->positions.size() / 3) - surf.vertex_base;
					for (size_t i = 0; i + 2 < cut.size(); i += 3) {
						m->indices.insert(m->indices.end(), { cut[i], cut[i + 1], cut[i + 2] });
					}
					surf.index_count = uint32_t(m->indices.size()) - surf.index_base;
					m->surfaces.push_back(surf);
					continue;
				}
				// Not usable: undo and trace as below.
				m->positions.resize(size_t(surf.vertex_base) * 3);
				m->normals.resize(size_t(surf.vertex_base) * 4);
				m->uvs.resize(size_t(surf.vertex_base) * 2);
			}
		}
		for (int i = 0; i < pos.size(); i++) {
			m->positions.insert(m->positions.end(), { pos[i].x, pos[i].y, pos[i].z });
			Vector3 n = i < nrm.size() ? nrm[i] : Vector3(0, 1, 0);
			m->normals.insert(m->normals.end(), { n.x, n.y, n.z, 0.0f });
			Vector2 t = i < uv.size() ? uv[i] : Vector2();
			m->uvs.insert(m->uvs.end(), { t.x, t.y });
		}
		// Godot front faces are clockwise; the tracer culls nothing and decides facing by normal,
		// so winding does not matter here.
		// Ray tracing fallback (like Nanite's fallback mesh): rays only need the rough shape, so the
		// coarsest LOD Godot generated on import whose error stays within FALLBACK_ERROR of the mesh size
		// is traced instead of the full mesh. Same vertices (LOD index buffers index the full vertex
		// array), so UVs, normals and skinned vertex buffers still match.
		if (!idx.is_empty() && fallback_error > 0.0f) {
			const Dictionary sd = RenderingServer::get_singleton()->mesh_get_surface(mesh->get_rid(), s);
			const Array lods = sd.get("lods", Array());
			const float extent = MAX(mesh->get_aabb().get_longest_axis_size(), 1e-4f);
			int best = -1;
			for (int l = 0; l < lods.size(); l++) {
				const Dictionary ld = lods[l];
				if (float(ld.get("edge_length", 1e30f)) <= fallback_error * extent) {
					best = l; // lods are sorted by error (and fewer triangles)
				}
			}
			if (best >= 0) {
				const PackedByteArray ib = Dictionary(lods[best])["index_data"];
				const bool i16 = pos.size() <= 65536;
				const int64_t count = ib.size() / (i16 ? 2 : 4);
				if (count >= 3) {
					PackedInt32Array lidx;
					lidx.resize(count);
					for (int64_t i = 0; i < count; i++) {
						lidx.set(i, i16 ? int32_t(reinterpret_cast<const uint16_t *>(ib.ptr())[i]) : int32_t(reinterpret_cast<const uint32_t *>(ib.ptr())[i]));
					}
					idx = lidx;
				}
			}
		}
		if (idx.is_empty()) {
			for (int i = 0; i + 2 < pos.size(); i += 3) {
				m->indices.insert(m->indices.end(), { uint32_t(i), uint32_t(i + 1), uint32_t(i + 2) });
			}
		} else {
			for (int i = 0; i + 2 < idx.size(); i += 3) {
				m->indices.insert(m->indices.end(), { uint32_t(idx[i]), uint32_t(idx[i + 1]), uint32_t(idx[i + 2]) });
			}
		}
		surf.index_count = uint32_t(m->indices.size()) - surf.index_base;
		if (surf.index_count > 0) {
			m->surfaces.push_back(surf);
		}
	}
	mesh_cache[id] = m;
	return m;
}

GoghotGIScene::TextureStats GoghotGIScene::_texture_stats(const Ref<Texture2D> &p_tex) {
	const uint64_t id = p_tex->get_rid().get_id();
	auto it = texture_stats.find(id);
	if (it != texture_stats.end()) {
		return it->second;
	}
	// Average color (linear, alpha weighted) and alpha-test coverage, from a downsampled CPU copy.
	TextureStats st = { Color(1, 1, 1), 1.0f };
	Ref<Image> img = p_tex->get_image();
	if (img.is_valid() && !img->is_empty()) {
		img = img->duplicate();
		if (img->is_compressed()) {
			img->decompress();
		}
		img->convert(Image::FORMAT_RGBA8);
		{
			Ref<Image> am = img->duplicate();
			am->resize(MIN(am->get_width(), 128), MIN(am->get_height(), 128), Image::INTERPOLATE_BILINEAR);
			auto a = std::make_shared<std::vector<uint8_t>>(size_t(am->get_width()) * am->get_height());
			const PackedByteArray d = am->get_data();
			for (size_t k = 0; k < a->size() && int64_t(k * 4 + 3) < d.size(); k++) {
				(*a)[k] = d[int64_t(k * 4 + 3)];
			}
			alpha_masks[id] = { a, Vector2i(am->get_width(), am->get_height()) };
		}
		img->resize(MIN(img->get_width(), 64), MIN(img->get_height(), 64), Image::INTERPOLATE_BILINEAR);
		double r = 0, g = 0, b = 0, wsum = 0, cov = 0;
		const int n = img->get_width() * img->get_height();
		for (int y = 0; y < img->get_height(); y++) {
			for (int x = 0; x < img->get_width(); x++) {
				Color px = img->get_pixel(x, y);
				Color l = Color(px.r, px.g, px.b).srgb_to_linear();
				r += l.r * px.a;
				g += l.g * px.a;
				b += l.b * px.a;
				wsum += px.a;
				cov += px.a >= 0.5f ? 1.0 : 0.0;
			}
		}
		if (wsum > 0) {
			st.average = Color(r / wsum, g / wsum, b / wsum);
		}
		st.coverage_at_half = n > 0 ? float(cov / n) : 1.0f;
	}
	texture_stats.emplace(id, st);
	return st;
}

// Ray opacity of ShaderMaterials that read the screen texture (see _material_of).
static constexpr float SCREEN_TEXTURE_OPACITY = 0.2f;

GIMaterial GoghotGIScene::_material_of(const Ref<Material> &p_mat) {
	GIMaterial out;
	out.albedo = Color(0.5f, 0.5f, 0.5f);
	out.emission = Color(0, 0, 0);
	Ref<BaseMaterial3D> bm = p_mat;
	if (bm.is_valid()) {
		// Hit points are shaded as diffuse. Metals have no diffuse, but treating them as black makes them
		// vanish from GI and reflections; their specular reflectance (= base color) is used as a diffuse
		// stand-in instead, which is close for rough metals and too dull for mirrors.
		Color a = bm->get_albedo().srgb_to_linear();
		out.albedo = Color(a.r, a.g, a.b);
		Ref<Texture2D> tex = bm->get_texture(BaseMaterial3D::TEXTURE_ALBEDO);
		if (tex.is_valid()) {
			out.albedo_texture = tex->get_rid();
			const TextureStats st = _texture_stats(tex);
			out.texture_average = st.average;
			out.coverage = st.coverage_at_half;
		}
		const BaseMaterial3D::Transparency tr = bm->get_transparency();
		if (tr == BaseMaterial3D::TRANSPARENCY_ALPHA || tr == BaseMaterial3D::TRANSPARENCY_ALPHA_DEPTH_PRE_PASS) {
			out.opacity = CLAMP(a.a, 0.0f, 1.0f);
		}
		if (tr == BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR) {
			out.alpha_scissor = bm->get_alpha_scissor_threshold();
		} else if (tr == BaseMaterial3D::TRANSPARENCY_ALPHA_HASH) {
			out.alpha_scissor = 0.5f; // stochastic in the raster, a fixed test for the tracer
		}
		out.double_sided = bm->get_cull_mode() == BaseMaterial3D::CULL_DISABLED;
		if (out.alpha_scissor < 0.0f) {
			out.coverage = 1.0f; // opaque: the texture alpha does not cut holes
		}
		if (bm->get_feature(BaseMaterial3D::FEATURE_EMISSION)) {
			// As Godot shades it: add: (color + texture) * energy, multiply: color * texture * energy;
			// energy = multiplier (* intensity in nits with physical units) * exposure normalization.
			out.emission_energy = bm->get_emission_energy_multiplier() * (physical_units ? bm->get_emission_intensity() : 1.0f) * exposure_scale;
			out.emission = bm->get_emission().srgb_to_linear() * out.emission_energy;
			Ref<Texture2D> etex = bm->get_texture(BaseMaterial3D::TEXTURE_EMISSION);
			if (etex.is_valid()) {
				out.emission_texture = etex->get_rid();
				out.emission_multiply = bm->get_emission_operator() == BaseMaterial3D::EMISSION_OP_MULTIPLY;
				out.emission_texture_average = _texture_stats(etex).average;
			}
		}
	} else if (Ref<ShaderMaterial> sm = p_mat; sm.is_valid()) {
		// ShaderMaterials that keep BaseMaterial3D's uniform names (a StandardMaterial3D converted to a
		// shader, e.g. to add wind to its vertex()) are read like one: albedo, texture_albedo, alpha scissor.
		// Anything else keeps the grey default (a real hit-material path would need a surface cache).
		// Without this, foliage with a wind shader was traced as solid grey quads: every canopy a closed
		// blob, black inside and under it.
		const Ref<Shader> sh = sm->get_shader();
		const String code = sh.is_valid() ? sh->get_code() : String();
		// A uniform left at its shader default is not stored on the material: read the shader's default.
		auto param = [&](const StringName &p_name) -> Variant {
			Variant v = sm->get_shader_parameter(p_name);
			if (v.get_type() == Variant::NIL && sh.is_valid()) {
				v = RenderingServer::get_singleton()->shader_get_parameter_default(sh->get_rid(), p_name);
			}
			return v;
		};
		const Variant av = param("albedo");
		if (av.get_type() == Variant::COLOR) {
			const Color a = Color(av).srgb_to_linear();
			out.albedo = Color(a.r, a.g, a.b);
		}
		Ref<Texture2D> tex = param("texture_albedo");
		if (av.get_type() != Variant::COLOR && tex.is_null()) {
			// Nothing readable: the albedo comes from a render of the material (material capture).
			out.capture = true;
			auto cit = captured.find(p_mat->get_rid().get_id());
			if (cit != captured.end()) {
				out.albedo = cit->second;
			}
		}
		if (tex.is_valid()) {
			out.albedo_texture = tex->get_rid();
			const TextureStats st = _texture_stats(tex);
			out.texture_average = st.average;
			out.coverage = st.coverage_at_half;
		}
		// Alpha test only where the shader does one (its code, or a define selecting it in an include,
		// names ALPHA_SCISSOR); the opaque variants of the same shader share the uniform but not the test.
		const Variant sc = param("alpha_scissor_threshold");
		if (sc.get_type() == Variant::FLOAT && code.contains("ALPHA_SCISSOR")) {
			out.alpha_scissor = float(sc);
		}
		out.double_sided = code.contains("cull_disabled");
		if (out.alpha_scissor < 0.0f) {
			out.coverage = 1.0f;
		}
		// A shader that draws what is behind it (screen texture: water, refractive glass) is see-through
		// whatever its ALPHA: most rays pass (stochastically, like alpha blended materials), so the bed of
		// a stream or a room behind glass keeps its light.
		if (code.contains("hint_screen_texture")) {
			out.opacity = MIN(out.opacity, SCREEN_TEXTURE_OPACITY);
		}
	}
	return out;
}

const GIMaterial &GoghotGIScene::_material_cached(const Ref<Material> &p_mat) {
	const uint64_t id = p_mat.is_valid() ? p_mat->get_rid().get_id() : 0;
	auto it = frame_materials.find(id);
	if (it != frame_materials.end()) {
		return it->second;
	}
	return frame_materials.emplace(id, _material_of(p_mat)).first->second;
}

std::shared_ptr<const std::vector<GIMaterial>> GoghotGIScene::_materials_of(const Ref<Mesh> &p_mesh, const GIMeshCPU &p_cpu, const Ref<Material> &p_override,
		const GeometryInstance3D *p_geo) {
	auto v = std::make_shared<std::vector<GIMaterial>>();
	v->reserve(p_cpu.surfaces.size());
	for (const GIMeshCPU::Surface &surf : p_cpu.surfaces) {
		Ref<Material> m = p_override;
		const MeshInstance3D *mi = Object::cast_to<MeshInstance3D>(p_geo);
		if (m.is_null() && mi) {
			m = mi->get_material_override();
			// The override list follows the mesh's surfaces through its change signal, which can come later
			// (e.g. deferred from a loading thread): read it once it has caught up; records refresh anyway.
			if (m.is_null() && int(surf.source_surface) < mi->get_surface_override_material_count()) {
				m = mi->get_surface_override_material(surf.source_surface);
			}
		}
		if (m.is_null() && int(surf.source_surface) < p_mesh->get_surface_count()) {
			m = p_mesh->surface_get_material(surf.source_surface);
		}
		v->push_back(_material_cached(m));
		if (v->back().capture && m.is_valid() && !captured.count(m->get_rid().get_id())) {
			_capture_request(m, p_mesh);
		}
	}
	// Intern by content: an unchanged material set keeps the same shared vector across refreshes, so the
	// world tracer's instance structure signature (which uses the pointer) stays stable.
	uint64_t h = 1469598103934665603ull ^ v->size();
	for (const GIMaterial &g : *v) {
		const float f[] = { g.albedo.r, g.albedo.g, g.albedo.b, g.emission.r, g.emission.g, g.emission.b, g.alpha_scissor, g.opacity, g.coverage, g.emission_energy,
			g.texture_average.r, g.texture_average.g, g.texture_average.b, g.emission_texture_average.r, g.emission_texture_average.g, g.emission_texture_average.b };
		const uint32_t *bits = reinterpret_cast<const uint32_t *>(f);
		for (size_t k = 0; k < sizeof(f) / 4; k++) {
			h = (h ^ bits[k]) * 1099511628211ull;
		}
		h = (h ^ g.albedo_texture.get_id()) * 1099511628211ull;
		h = (h ^ g.emission_texture.get_id()) * 1099511628211ull;
		h = (h ^ uint64_t((g.double_sided ? 1 : 0) | (g.emission_multiply ? 2 : 0))) * 1099511628211ull;
	}
	auto it = material_sets.find(h);
	if (it != material_sets.end()) {
		if (auto shared = it->second.lock()) {
			return shared;
		}
	}
	if (material_sets.size() > 16384) {
		material_sets.clear();
	}
	material_sets[h] = v;
	return v;
}

bool GoghotGIScene::_culled(const AABB &p_world, const GIMeshCPU &p_cpu, const std::vector<GIMaterial> &p_mats) const {
	if (!cull_valid || trace_min_size <= 0.0f) {
		return false;
	}
	for (const GIMaterial &m : p_mats) {
		if (m.emission.r + m.emission.g + m.emission.b > 0.0f || m.emission_texture.is_valid()) {
			return false; // small emitters still light the scene
		}
	}
	const float d = MAX(p_world.get_center().distance_to(cull_origin) - 0.5f * p_world.size.length(), 0.0f);
	return p_world.get_longest_axis_size() < trace_min_size * d;
}

// Foliage thinning. Alpha tested geometry has to run the any-hit shader for every candidate triangle a
// ray passes (the hardware cannot skip it), which made foliage cost about half of the world trace in a
// forest. For GI only the amount of light a canopy blocks matters, not the shape of each leaf, so alpha
// tested surfaces with many triangles (leaf cards, grass) are traced as opaque geometry that keeps each
// triangle with probability = its alpha coverage (measured on a downsampled copy of the texture): the
// average occlusion stays the same, the any-hit shader no longer runs. Few-triangle surfaces (a fence, a
// grate) keep the exact per-pixel alpha test, where dropping whole triangles would be visible.
static constexpr uint32_t THIN_MIN_TRIS = 256;

void GoghotGIScene::_thinned(std::shared_ptr<const GIMeshCPU> &io_mesh, std::shared_ptr<const std::vector<GIMaterial>> &io_mats) {
	static const bool off = OS::get_singleton()->get_environment("GOGHOT_NO_THIN") == "1";
	if (off || !io_mesh || !io_mats) {
		return;
	}
	// Consecutive calls for the same mesh and material set (the instances of one MultiMesh): last result.
	if (io_mesh == thin_last_src && io_mats == thin_last_src_mats) {
		if (thin_last.mesh) {
			io_mesh = thin_last.mesh;
			io_mats = thin_last.mats;
		}
		return;
	}
	thin_last_src = io_mesh;
	thin_last_src_mats = io_mats;
	thin_last = ThinEntry();
	const GIMeshCPU &src = *io_mesh;
	const std::vector<GIMaterial> &mats = *io_mats;
	auto qualifies = [&](size_t p_s) {
		if (p_s >= mats.size()) {
			return false;
		}
		const GIMaterial &m = mats[p_s];
		return m.alpha_scissor >= 0.0f && m.albedo_texture.is_valid() && m.opacity >= 1.0f && !m.front_only &&
				src.surfaces[p_s].index_count / 3 >= THIN_MIN_TRIS && alpha_masks.count(m.albedo_texture.get_id());
	};
	bool any = false;
	for (size_t s = 0; s < src.surfaces.size() && !any; s++) {
		any = qualifies(s);
	}
	const uint64_t key = (src.id * 0x9E3779B97F4A7C15ull) ^ uint64_t(uintptr_t(io_mats.get()));
	auto it = thin_cache.find(key);
	if (it != thin_cache.end() && it->second.src_mats == io_mats && it->second.mesh) {
		thin_last = it->second;
		io_mesh = it->second.mesh;
		io_mats = it->second.mats;
		return;
	}
	auto out = std::make_shared<GIMeshCPU>();
	out->id = 0x2000000000000000ull | (_stagger_key(key) & 0x1FFFFFFFFFFFFFFFull);
	out->positions = src.positions;
	out->normals = src.normals;
	out->uvs = src.uvs;
	auto omats = std::make_shared<std::vector<GIMaterial>>(mats);
	for (size_t s = 0; s < src.surfaces.size(); s++) {
		GIMeshCPU::Surface surf = src.surfaces[s];
		const uint32_t ib = surf.index_base;
		surf.index_base = uint32_t(out->indices.size());
		if (!qualifies(s)) {
			out->indices.insert(out->indices.end(), src.indices.begin() + ib, src.indices.begin() + ib + surf.index_count);
		} else {
			GIMaterial &m = (*omats)[s];
			const auto &mask = alpha_masks[m.albedo_texture.get_id()];
			const std::vector<uint8_t> &a = *mask.first;
			const int w = mask.second.x, h = mask.second.y;
			const uint8_t cut = uint8_t(CLAMP(m.alpha_scissor, 0.0f, 1.0f) * 255.0f);
			for (uint32_t t = 0; t + 2 < surf.index_count; t += 3) {
				const uint32_t i0 = src.indices[ib + t], i1 = src.indices[ib + t + 1], i2 = src.indices[ib + t + 2];
				const float *u0 = &src.uvs[(surf.vertex_base + i0) * 2];
				const float *u1 = &src.uvs[(surf.vertex_base + i1) * 2];
				const float *u2 = &src.uvs[(surf.vertex_base + i2) * 2];
				int solid = 0;
				for (int si = 0; si < 4; si++) {
					for (int sj = 0; sj < 4; sj++) {
						float bu = (si + 0.5f) / 4.0f, bv = (sj + 0.5f) / 4.0f;
						if (bu + bv > 1.0f) {
							bu = 1.0f - bu;
							bv = 1.0f - bv;
						}
						const float bw = 1.0f - bu - bv;
						float x = u0[0] * bw + u1[0] * bu + u2[0] * bv;
						float y = u0[1] * bw + u1[1] * bu + u2[1] * bv;
						x -= Math::floor(x);
						y -= Math::floor(y);
						const int px = CLAMP(int(x * w), 0, w - 1), py = CLAMP(int(y * h), 0, h - 1);
						solid += a[size_t(py) * w + px] >= cut ? 1 : 0;
					}
				}
				const float keep = solid / 16.0f;
				const float r = float(_stagger_key(src.id * 2654435761ull + s * 0x100000000ull + t) >> 40) / 16777216.0f;
				if (r < keep) {
					out->indices.insert(out->indices.end(), { i0, i1, i2 });
				}
			}
			if (out->indices.size() == surf.index_base) { // keep the surface valid (a BLAS geometry needs a triangle)
				out->indices.insert(out->indices.end(), src.indices.begin() + ib, src.indices.begin() + ib + 3);
			}
			m.alpha_scissor = -1.0f; // opaque: no any-hit
			m.coverage = 1.0f; // the dropped triangles are the coverage now (voxel tier)
		}
		surf.index_count = uint32_t(out->indices.size()) - surf.index_base;
		out->surfaces.push_back(surf);
	}
	if (thin_cache.size() > 4096) {
		thin_cache.clear();
	}
	thin_cache[key] = { out, io_mats, omats };
	thin_last = thin_cache[key];
	io_mesh = out;
	io_mats = omats;
}

void GoghotGIScene::_add_instance(GISceneSnapshot &r_snap, std::unordered_map<uint64_t, uint32_t> &r_mesh_index, const Ref<Mesh> &p_mesh,
		const Transform3D &p_xform, const Ref<Material> &p_override, uint64_t p_key, bool p_cast_shadow, const std::shared_ptr<const std::vector<GIMaterial>> &p_materials) {
	std::shared_ptr<const GIMeshCPU> m = _get_mesh(p_mesh);
	if (!m || m->surfaces.empty()) {
		return;
	}
	std::shared_ptr<const std::vector<GIMaterial>> mats = p_materials ? p_materials : _materials_of(p_mesh, *m, p_override, nullptr);
	_thinned(m, mats);
	auto it = r_mesh_index.find(m->id);
	uint32_t mesh_index;
	if (it == r_mesh_index.end()) {
		mesh_index = uint32_t(r_snap.meshes.size());
		r_mesh_index[m->id] = mesh_index;
		r_snap.meshes.push_back(m);
	} else {
		mesh_index = it->second;
	}
	GIInstance inst;
	inst.aabb = p_xform.xform(p_mesh->get_aabb());
	inst.materials = mats;
	if (_culled(inst.aabb, *m, *inst.materials)) {
		culled++;
		inst.culled = true;
	}
	inst.mesh = mesh_index;
	inst.xform = p_xform;
	inst.key = p_key;
	inst.cast_shadow = p_cast_shadow;
	r_snap.instances.push_back(std::move(inst));
}

static uint64_t instance_key(const Object *p_node, uint64_t p_index) {
	uint64_t h = (p_node->get_instance_id() ^ (p_index * 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
	return h ^ (h >> 31);
}

void GoghotGIScene::_update_units() {
	physical_units = bool(ProjectSettings::get_singleton()->get_setting("rendering/lights_and_shadows/use_physical_light_units", false));
	Ref<CameraAttributes> ca;
	if (Viewport *vp = get_viewport()) {
		// The camera that renders the view: in the editor that is the editor camera (no attributes of its own,
		// the world's are used), not a camera of the edited scene marked current (e.g. a player camera).
		Camera3D *cam = Engine::get_singleton()->is_editor_hint() ? nullptr : vp->get_camera_3d();
		if (cam != nullptr) {
			ca = cam->get_attributes();
		}
		if (ca.is_null() && vp->find_world_3d().is_valid()) {
			ca = vp->find_world_3d()->get_camera_attributes();
		}
	}
	exposure_scale = 1.0f;
	if (ca.is_valid()) {
		// Same as CameraAttributes::_update_exposure + calculate_exposure_normalization.
		exposure_scale = ca->get_exposure_multiplier();
		if (physical_units) {
			if (Ref<CameraAttributesPhysical> phys = ca; phys.is_valid()) {
				const float e = phys->get_aperture() * phys->get_aperture() * phys->get_shutter_speed() * (100.0f / phys->get_exposure_sensitivity());
				exposure_scale *= 1.0f / (e * 1.2f);
			} else {
				exposure_scale *= ca->get_exposure_sensitivity() / 3072007.0f; // CameraAttributesPractical
			}
		}
	}
}

// Light color as the tracer shades it (diffuse = albedo * this * n.l * attenuation), matching Godot's
// light energy: non-physical: color * energy; physical: color * energy * intensity (lux, or lumens
// converted to candela: / 4 pi omni, / pi spot) / pi; both times the camera exposure normalization.
static Color light_color(const Light3D *p_light, GILight::Type p_type, bool p_physical, float p_exposure) {
	float e = p_light->get_param(Light3D::PARAM_ENERGY) * p_exposure;
	if (p_physical) {
		e *= p_light->get_param(Light3D::PARAM_INTENSITY) / float(Math_PI_CONST);
		if (p_type == GILight::OMNI) {
			e /= 4.0f * float(Math_PI_CONST);
		} else if (p_type == GILight::SPOT) {
			e /= float(Math_PI_CONST);
		} else if (p_type == GILight::AREA) {
			e /= 2.0f * float(Math_PI_CONST);
		}
	}
	Color c = p_light->get_color().srgb_to_linear();
	if (p_physical) {
		c *= p_light->get_correlated_color().srgb_to_linear(); // color temperature, as Light3D::set_color
	}
	return c * e;
}

void GoghotGIScene::_collect(Node *p_node, GISceneSnapshot &r_snap, std::unordered_map<uint64_t, uint32_t> &r_mesh_index) {
	nodes_visited++;
	if (_collect_node(p_node, r_snap, r_mesh_index)) {
		if (relevant_set.insert(p_node->get_instance_id()).second) {
			relevant_nodes.push_back(p_node->get_instance_id());
		}
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_collect(p_node->get_child(i), r_snap, r_mesh_index);
	}
}

bool GoghotGIScene::_is_relevant(Node *p_node) {
	return Object::cast_to<GeometryInstance3D>(p_node) != nullptr || Object::cast_to<GridMap>(p_node) != nullptr || Object::cast_to<Light3D>(p_node) != nullptr ||
			p_node->is_class("Terrain3D");
}

bool GoghotGIScene::_refresh_due(uint64_t p_id) const {
	return (update_frame + _stagger_key(p_id)) % NODE_REFRESH_FRAMES == 0;
}

void GoghotGIScene::_on_node_removed(Node *p_node) {
	const uint64_t id = p_node->get_instance_id();
	if (relevant_set.count(id)) {
		removed_ids.insert(id);
	}
}

void GoghotGIScene::_on_tree_changed(Node *p_node) {
	// node_added fires for every node of an added subtree: relevant ones are appended directly; removed
	// nodes are dropped lazily when found outside the tree (no re-walk of the whole tree).
	if (!_is_relevant(p_node)) {
		return;
	}
	const uint64_t id = p_node->get_instance_id();
	node_records.erase(id); // a re-added node is re-read
	node_out.erase(id);
	removed_ids.erase(id);
	if (relevant_set.insert(id).second) {
		relevant_nodes.push_back(id);
	}
}

void GoghotGIScene::_notification(int p_what) {
	if (p_what == NOTIFICATION_ENTER_TREE) {
		tree_dirty = true;
		SceneTree *tree = get_tree();
		const Callable cb = callable_mp(this, &GoghotGIScene::_on_tree_changed);
		if (!tree->is_connected("node_added", cb)) {
			tree->connect("node_added", cb);
			tree->connect("node_removed", callable_mp(this, &GoghotGIScene::_on_node_removed));
		}
	} else if (p_what == NOTIFICATION_EXIT_TREE) {
		SceneTree *tree = get_tree();
		const Callable cb = callable_mp(this, &GoghotGIScene::_on_tree_changed);
		if (tree && tree->is_connected("node_added", cb)) {
			tree->disconnect("node_added", cb);
			tree->disconnect("node_removed", callable_mp(this, &GoghotGIScene::_on_node_removed));
		}
		removed_ids.clear();
		relevant_nodes.clear();
		relevant_set.clear();
		node_records.clear();
		_capture_free();
		terrain_tiles.clear();
		thin_cache.clear();
		thin_last_src.reset();
		thin_last_src_mats.reset();
		thin_last = ThinEntry();
	}
}

// Collects one node (no recursion). Returns whether the node is of a kind that contributes (geometry or
// light), whatever its current visibility: such nodes are re-read every update from relevant_nodes.
bool GoghotGIScene::_collect_node(Node *p_node, GISceneSnapshot &r_snap, std::unordered_map<uint64_t, uint32_t> &r_mesh_index) {
	if (!_is_relevant(p_node)) {
		return false;
	}
	if (collect_scenario.is_valid()) {
		if (Node3D *n3 = Object::cast_to<Node3D>(p_node)) {
			const Ref<World3D> w = n3->get_world_3d();
			if (w.is_null() || w->get_scenario() != collect_scenario) {
				return true; // still tracked (it may move into this world), contributes nothing
			}
		}
	}
	const uint64_t nid = p_node->get_instance_id();
	GeometryInstance3D *geo = Object::cast_to<GeometryInstance3D>(p_node);
	if (MeshInstance3D *mi = Object::cast_to<MeshInstance3D>(p_node)) {
		NodeRecord &rec = node_records[nid];
		if (!rec.valid || _refresh_due(nid)) {
			rec = NodeRecord();
			rec.valid = true;
			Ref<Mesh> mesh = mi->get_mesh();
			std::shared_ptr<const GIMeshCPU> m = mesh.is_valid() ? _get_mesh(mesh) : nullptr;
			rec.off = !m || m->surfaces.empty() || mi->get_gi_mode() == GeometryInstance3D::GI_MODE_DISABLED;
			if (!rec.off) {
				rec.mesh = m;
				rec.mesh_res = mesh;
				Ref<ArrayMesh> am = mesh;
				rec.deformed = (mi->get_skin().is_valid() && !mi->get_skeleton_path().is_empty()) || (am.is_valid() && am->get_blend_shape_count() > 0);
				rec.rs_instance = mi->get_instance();
				rec.cast_shadow = mi->get_cast_shadows_setting() != GeometryInstance3D::SHADOW_CASTING_SETTING_OFF;
				rec.local_aabb = mi->get_aabb();
				rec.materials = _materials_of(mesh, *m, Ref<Material>(), mi);
				if (!rec.deformed) {
					_thinned(rec.mesh, rec.materials);
				}
			}
		}
		if (!rec.off && mi->is_visible_in_tree()) {
			auto it = r_mesh_index.find(rec.mesh->id);
			uint32_t mesh_index;
			if (it == r_mesh_index.end()) {
				mesh_index = uint32_t(r_snap.meshes.size());
				r_mesh_index[rec.mesh->id] = mesh_index;
				r_snap.meshes.push_back(rec.mesh);
			} else {
				mesh_index = it->second;
			}
			GIInstance inst;
			inst.mesh = mesh_index;
			inst.xform = mi->get_global_transform();
			inst.deformed = rec.deformed;
			inst.rs_instance = rec.rs_instance;
			inst.key = instance_key(mi, 0);
			inst.cast_shadow = rec.cast_shadow;
			inst.aabb = inst.xform.xform(rec.local_aabb);
			if (inst.deformed) {
				// Animated poses can leave the rest pose bounds: grow them (tier B dirty regions).
				inst.aabb = inst.aabb.grow(0.25f + 0.5f * inst.aabb.get_longest_axis_size());
			}
			inst.materials = rec.materials;
			if (!inst.deformed && _culled(inst.aabb, *rec.mesh, *inst.materials)) {
				culled++;
				inst.culled = true;
			}
			r_snap.instances.push_back(std::move(inst));
		}
		return true;
	}
	const bool geo_on = geo != nullptr && geo->is_visible_in_tree() && geo->get_gi_mode() != GeometryInstance3D::GI_MODE_DISABLED;
	if (false) {
	} else if (MultiMeshInstance3D *mmi = Object::cast_to<MultiMeshInstance3D>(p_node)) {
		Ref<MultiMesh> mm = mmi->get_multimesh();
		if (geo_on && mm.is_valid() && mm->get_mesh().is_valid() && mm->get_transform_format() == MultiMesh::TRANSFORM_3D) {
			// Every instance becomes a world tracer instance (transforms read back from the
			// RenderingServer buffer: 12 floats per instance, then optional color / custom data).
			const int count = mm->get_visible_instance_count() < 0 ? mm->get_instance_count() : mm->get_visible_instance_count();
			MMCache &mc = mm_cache[mm->get_rid().get_id()];
			const bool periodic = !mc.stalls && update_frame - mc.frame >= MM_REFRESH_FRAMES;
			if (!mc.read || mc.count != count || periodic || collect_force_mm_refresh) {
				if ((!mc.read || mc.count != count) && mm->get_instance_count() > 0) {
					// A MultiMesh filled with set_buffer (e.g. loaded from a scene) keeps its data only on
					// the GPU, so get_buffer() is a GPU readback that waits for all queued GPU work: the
					// main thread then stalls for about a whole GPU frame on every read. Reading one
					// instance makes the engine keep a CPU copy (_multimesh_make_local, one readback for
					// the MultiMesh's lifetime, later set_buffer calls update it too); every later
					// get_buffer() then copies from it. Without this, a forest of a few thousand
					// MultiMeshes re-read every MM_REFRESH_FRAMES stalled ~every frame (25 ms -> 3 ms).
					(void)RenderingServer::get_singleton()->multimesh_instance_get_transform(mm->get_rid(), 0);
				}
				const uint64_t bt0 = Time::get_singleton()->get_ticks_usec();
				mc.buffer = mm->get_buffer();
				mc.stalls = Time::get_singleton()->get_ticks_usec() - bt0 > 1000; // > 1 ms: a GPU readback
				mc.count = count;
				mc.frame = update_frame;
				mc.read = true;
			}
			const PackedFloat32Array &buf = mc.buffer;
			const int stride = 12 + (mm->is_using_colors() ? 4 : 0) + (mm->is_using_custom_data() ? 4 : 0);
			const Transform3D base = mmi->get_global_transform();
			const Ref<Material> over = mmi->get_material_override();
			std::shared_ptr<const GIMeshCPU> mcpu = _get_mesh(mm->get_mesh());
			const int valid = MIN(count, stride > 0 ? int(buf.size() / stride) : 0);
			const uint64_t src_tris = mcpu ? mcpu->indices.size() / 3 : 0;
			if (mcpu && !mcpu->surfaces.empty() && valid >= MM_AGGREGATE_MIN && src_tris * uint64_t(valid) <= MM_AGGREGATE_MAX_TRIS) {
				auto mats = _materials_of(mm->get_mesh(), *mcpu, over, nullptr);
				_thinned(mcpu, mats);
				MMAggregate &ag = mm_aggregates[mm->get_rid().get_id()];
				if (mc.frame == update_frame || !ag.mesh || ag.src_mesh != mcpu->id) { // buffer (re)read this frame: re-merge if it changed
					uint64_t h = 1469598103934665603ull ^ uint64_t(valid);
					const uint32_t *bits = reinterpret_cast<const uint32_t *>(buf.ptr());
					for (int64_t k = 0; k < int64_t(valid) * stride; k++) {
						h = (h ^ bits[k]) * 1099511628211ull;
					}
					if (!ag.mesh || ag.src_mesh != mcpu->id || ag.hash != h) {
						auto out = std::make_shared<GIMeshCPU>();
						out->id = 0x8000000000000000ull | ((mm->get_rid().get_id() * 1315423911ull + ++ag.version) & 0x7FFFFFFFFFFFFFFFull);
						AABB box;
						bool first = true;
						for (const GIMeshCPU::Surface &src : mcpu->surfaces) {
							GIMeshCPU::Surface surf = src;
							surf.vertex_base = uint32_t(out->positions.size() / 3);
							surf.vertex_count = src.vertex_count * uint32_t(valid);
							surf.index_base = uint32_t(out->indices.size());
							for (int i = 0; i < valid; i++) {
								const float *f = buf.ptr() + i * stride;
								const Transform3D t(Basis(f[0], f[1], f[2], f[4], f[5], f[6], f[8], f[9], f[10]), Vector3(f[3], f[7], f[11]));
								const uint32_t vb = uint32_t(out->positions.size() / 3) - surf.vertex_base;
								for (uint32_t v = 0; v < src.vertex_count; v++) {
									const uint32_t sv = src.vertex_base + v;
									const Vector3 p = t.xform(Vector3(mcpu->positions[sv * 3], mcpu->positions[sv * 3 + 1], mcpu->positions[sv * 3 + 2]));
									const Vector3 n = t.basis.xform(Vector3(mcpu->normals[sv * 4], mcpu->normals[sv * 4 + 1], mcpu->normals[sv * 4 + 2])).normalized();
									out->positions.insert(out->positions.end(), { p.x, p.y, p.z });
									out->normals.insert(out->normals.end(), { n.x, n.y, n.z, 0.0f });
									out->uvs.insert(out->uvs.end(), { mcpu->uvs[sv * 2], mcpu->uvs[sv * 2 + 1] });
									if (first) {
										box = AABB(p, Vector3());
										first = false;
									} else {
										box.expand_to(p);
									}
								}
								for (uint32_t k = 0; k < src.index_count; k++) {
									out->indices.push_back(mcpu->indices[src.index_base + k] + vb);
								}
							}
							surf.index_count = src.index_count * uint32_t(valid);
							out->surfaces.push_back(surf);
						}
						ag.mesh = out;
						ag.src_mesh = mcpu->id;
						ag.hash = h;
						ag.local_aabb = box;
					}
				}
				GIInstance inst;
				auto it = r_mesh_index.find(ag.mesh->id);
				if (it == r_mesh_index.end()) {
					inst.mesh = uint32_t(r_snap.meshes.size());
					r_mesh_index[ag.mesh->id] = inst.mesh;
					r_snap.meshes.push_back(ag.mesh);
				} else {
					inst.mesh = it->second;
				}
				inst.xform = base;
				inst.aabb = base.xform(ag.local_aabb);
				inst.key = instance_key(mmi, 0xFFFFFFFFull);
				inst.cast_shadow = mmi->get_cast_shadows_setting() != GeometryInstance3D::SHADOW_CASTING_SETTING_OFF;
				inst.materials = mats;
				r_snap.instances.push_back(std::move(inst));
			} else if (mcpu && !mcpu->surfaces.empty()) {
				const auto mats = _materials_of(mm->get_mesh(), *mcpu, over, nullptr);
				const bool cast = mmi->get_cast_shadows_setting() != GeometryInstance3D::SHADOW_CASTING_SETTING_OFF;
				for (int i = 0; i < count && (i + 1) * stride <= buf.size(); i++) {
					const float *f = buf.ptr() + i * stride;
					const Transform3D t(Basis(f[0], f[1], f[2], f[4], f[5], f[6], f[8], f[9], f[10]), Vector3(f[3], f[7], f[11]));
					_add_instance(r_snap, r_mesh_index, mm->get_mesh(), base * t, over, instance_key(mmi, uint64_t(i)), cast, mats);
				}
			}
		}
	} else if (CSGShape3D *csg = Object::cast_to<CSGShape3D>(p_node)) {
		NodeRecord &rec = node_records[nid];
		if (!rec.valid || _refresh_due(nid)) {
			rec = NodeRecord();
			rec.valid = true;
			rec.off = !csg->is_root_shape();
			if (!rec.off) {
				rec.meshes = csg->get_meshes(); // [local transform, baked mesh]
				rec.override_mat = csg->get_material_override();
				rec.cast_shadow = csg->get_cast_shadows_setting() != GeometryInstance3D::SHADOW_CASTING_SETTING_OFF;
			}
		}
		if (geo_on && !rec.off && rec.meshes.size() >= 2) {
			_add_instance(r_snap, r_mesh_index, rec.meshes[1], csg->get_global_transform() * Transform3D(rec.meshes[0]), rec.override_mat, instance_key(csg, 0), rec.cast_shadow);
		}
	} else if (GridMap *gm = Object::cast_to<GridMap>(p_node)) {
		NodeRecord &rec = node_records[nid];
		if (!rec.valid || _refresh_due(nid)) {
			rec = NodeRecord();
			rec.valid = true;
			rec.off = false;
			rec.meshes = gm->get_meshes(); // [local transform, mesh] per non-empty cell
		}
		if (gm->is_visible_in_tree()) {
			const Array &arr = rec.meshes;
			const Transform3D base = gm->get_global_transform();
			for (int i = 0; i + 1 < arr.size(); i += 2) {
				_add_instance(r_snap, r_mesh_index, arr[i + 1], base * Transform3D(arr[i]), Ref<Material>(), instance_key(gm, uint64_t(i / 2)));
			}
		}
	} else if (p_node->is_class("Terrain3D")) {
		_collect_terrain(p_node, r_snap, r_mesh_index);
	} else if (DirectionalLight3D *dl = Object::cast_to<DirectionalLight3D>(p_node)) {
		if (dl->is_visible_in_tree()) {
			GILight l;
			l.type = GILight::DIRECTIONAL;
			l.vec = -dl->get_global_transform().basis.get_column(2).normalized();
			l.color = light_color(dl, GILight::DIRECTIONAL, physical_units, exposure_scale);
			l.shadow = dl->has_shadow();
			r_snap.lights.push_back(l);
		}
	} else if (OmniLight3D *ol = Object::cast_to<OmniLight3D>(p_node)) {
		if (ol->is_visible_in_tree()) {
			GILight l;
			l.type = GILight::OMNI;
			l.vec = ol->get_global_position();
			l.color = light_color(ol, GILight::OMNI, physical_units, exposure_scale);
			l.range = ol->get_param(Light3D::PARAM_RANGE);
			l.attenuation = ol->get_param(Light3D::PARAM_ATTENUATION);
			l.shadow = ol->has_shadow();
			r_snap.lights.push_back(l);
		}
	} else if (AreaLight3D *al = Object::cast_to<AreaLight3D>(p_node)) {
		const Vector2 sz = al->get_area_size();
		if (al->is_visible_in_tree() && sz.x > 0.0f && sz.y > 0.0f) {
			// Godot: a one-sided rectangle (local X width, Y height) of uniform radiance emitting along
			// -Z, radiance = color * energy (/ area with area_normalize_energy), LTC integrated; the
			// distance window is Godot's omni attenuation at the closest point of the rectangle times d^2.
			const Basis b = al->get_global_transform().basis;
			GILight l;
			l.type = GILight::AREA;
			l.vec = al->get_global_position();
			l.spot_dir = -b.get_column(2).normalized();
			l.area_a = b.get_column(0).normalized() * (0.5f * sz.x);
			l.area_b = b.get_column(1).normalized() * (0.5f * sz.y);
			l.color = light_color(al, GILight::AREA, physical_units, exposure_scale) / (al->is_area_normalizing_energy() ? sz.x * sz.y : 1.0f);
			l.range = al->get_param(Light3D::PARAM_RANGE);
			l.attenuation = al->get_param(Light3D::PARAM_ATTENUATION);
			l.shadow = al->has_shadow();
			r_snap.lights.push_back(l);
		}
	} else if (SpotLight3D *sl = Object::cast_to<SpotLight3D>(p_node)) {
		if (sl->is_visible_in_tree()) {
			// Godot: omni distance attenuation * (1 - rim ^ (1 / spot_attenuation)),
			// rim = (1 - cos) / (1 - cos(spot_angle)).
			GILight l;
			l.type = GILight::SPOT;
			l.vec = sl->get_global_position();
			l.spot_dir = -sl->get_global_transform().basis.get_column(2).normalized();
			l.color = light_color(sl, GILight::SPOT, physical_units, exposure_scale);
			l.range = sl->get_param(Light3D::PARAM_RANGE);
			l.attenuation = sl->get_param(Light3D::PARAM_ATTENUATION);
			l.spot_cos = Math::cos(Math::deg_to_rad(sl->get_param(Light3D::PARAM_SPOT_ANGLE)));
			l.spot_exp = 1.0f / MAX(sl->get_param(Light3D::PARAM_SPOT_ATTENUATION), 1e-4f);
			l.shadow = sl->has_shadow();
			r_snap.lights.push_back(l);
		}
	}
	return true;
}

void GoghotGIScene::_poll_feed(Node *p_root) {
	feed_dirty.clear();
	feed_moves.clear();
	feed_records = 0;
	Viewport *vp = Object::cast_to<Viewport>(p_root);
	if (vp == nullptr) {
		vp = p_root->get_viewport();
	}
	Ref<World3D> world = vp ? vp->find_world_3d() : Ref<World3D>();
	const RID scenario = world.is_valid() ? world->get_scenario() : RID();
	if (!scenario.is_valid()) {
		feed_active = false;
		return;
	}
	if (scenario != feed_scenario) {
		feed_scenario = scenario;
		feed_prev.clear(); // the first poll of a scenario reports all of its instances
		node_out.clear();
	}
	const PackedByteArray fb = RenderingServer::get_singleton()->scenario_goghot_feed_poll(scenario);
	if (fb.size() < 8) {
		feed_active = false;
		return;
	}
	feed_active = true;
	const uint8_t *p = fb.ptr();
	const uint8_t *end = p + fb.size();
	auto get32 = [&]() { uint32_t v; memcpy(&v, p, 4); p += 4; return v; };
	auto get64 = [&]() { uint64_t v; memcpy(&v, p, 8); p += 8; return v; };
	const uint32_t freed = get32();
	const uint32_t records = get32();
	feed_records = records;
	for (uint32_t i = 0; i < freed && p + 8 <= end; i++) {
		auto it = feed_prev.find(get64());
		if (it != feed_prev.end()) {
			feed_dirty.insert(it->second.object);
			feed_prev.erase(it);
		}
	}
	for (uint32_t i = 0; i < records && p + 104 <= end; i++) {
		const uint64_t inst = get64();
		const uint64_t object = get64();
		const uint64_t base = get64();
		const uint32_t base_type = get32();
		const uint32_t flags = get32();
		const uint32_t layers = get32();
		const uint32_t n_mat = get32();
		float f[12];
		memcpy(f, p, 48);
		p += 48;
		uint64_t attrs = (1469598103934665603ull ^ base_type ^ (uint64_t(flags) << 8) ^ (uint64_t(layers) << 16)) * 1099511628211ull;
		for (uint32_t k = 0; k < 2 + n_mat && p + 8 <= end; k++) {
			attrs = (attrs ^ get64()) * 1099511628211ull;
		}
		if (object == 0) {
			continue; // not owned by a node (direct RenderingServer use): not collected
		}
		FeedPrev &prev = feed_prev[inst];
		const bool known = prev.object == object;
		if (!known || prev.base != base || prev.attrs != attrs) {
			if (known || prev.object != 0) {
				feed_dirty.insert(prev.object);
			}
			feed_dirty.insert(object);
		} else {
			FeedMove &m = feed_moves[object];
			if (m.rs_instance != 0 && m.rs_instance != inst) {
				feed_dirty.insert(object); // several instances of one node moved: read the node
			}
			m.rs_instance = inst;
			m.xform = Transform3D(f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
		}
		prev.object = object;
		prev.base = base;
		prev.attrs = attrs;
	}
}

static bool _same_light(const GILight &a, const GILight &b) {
	return a.type == b.type && a.vec == b.vec && a.spot_dir == b.spot_dir && a.area_a == b.area_a && a.area_b == b.area_b && a.spot_cos == b.spot_cos &&
			a.spot_exp == b.spot_exp && a.color == b.color && a.range == b.range && a.attenuation == b.attenuation && a.shadow == b.shadow;
}

// How a node's freshly read output differs from its previous one: OUTPUT_MOVED = only transforms, bounds or
// light parameters (patched into a copy of the last snapshot), OUTPUT_CHANGED = anything else.
GoghotGIScene::OutputChange GoghotGIScene::_compare_output(const NodeOut &p_old, const GISceneSnapshot &p_new) {
	if (!p_old.valid || p_old.meshes != p_new.meshes || p_old.instances.size() != p_new.instances.size() || p_old.lights.size() != p_new.lights.size()) {
		return OUTPUT_CHANGED;
	}
	OutputChange r = OUTPUT_SAME;
	for (size_t k = 0; k < p_new.instances.size(); k++) {
		const GIInstance &a = p_old.instances[k].second;
		const GIInstance &b = p_new.instances[k];
		if (p_old.instances[k].first != p_new.meshes[b.mesh] || a.materials != b.materials || a.deformed != b.deformed || a.rs_instance != b.rs_instance ||
				a.key != b.key || a.cast_shadow != b.cast_shadow || a.culled != b.culled) {
			return OUTPUT_CHANGED;
		}
		if (a.xform != b.xform || a.aabb != b.aabb) {
			r = OUTPUT_MOVED;
		}
	}
	for (size_t k = 0; k < p_new.lights.size(); k++) {
		if (!_same_light(p_old.lights[k], p_new.lights[k])) {
			r = OUTPUT_MOVED;
		}
	}
	return r;
}

void GoghotGIScene::update_now() {
	if (gi.is_null() || !is_inside_tree()) {
		return;
	}
	const uint64_t t0 = Time::get_singleton()->get_ticks_usec();
	nodes_visited = 0;
	fast_reads = 0;
	new_meshes = 0;
	culled = 0;
	update_frame++;
	_capture_step();
	frame_materials.clear();
	cull_valid = false;
	if (Viewport *vp = get_viewport()) {
		if (Camera3D *cam = vp->get_camera_3d()) {
			cull_origin = cam->get_global_position();
			cull_valid = true;
		}
	}
	_update_units();
	auto snap = std::make_shared<GISceneSnapshot>();
	std::unordered_map<uint64_t, uint32_t> mesh_index;
	Node *root = _scene_root();
	if (root == nullptr) {
		return;
	}
	// Full tree walk only when 3D nodes were added / removed (or the root changed); otherwise only the
	// geometry / light nodes found by the last walk are read (12k-node scenes: the walk itself cost ms).
	{
		Viewport *rvp = Object::cast_to<Viewport>(root);
		if (rvp == nullptr) {
			rvp = root->get_viewport();
		}
		const Ref<World3D> w = rvp ? rvp->find_world_3d() : Ref<World3D>();
		collect_scenario = w.is_valid() ? w->get_scenario() : RID();
	}
	_poll_feed(root);
	const bool full_walk = tree_dirty || relevant_root != root->get_instance_id();
	bool structural = full_walk || !last_snap || last_snap_gi != gi.ptr();
	std::vector<uint64_t> patched; // nodes whose transforms / lights changed, nothing else
	if (full_walk) {
		relevant_nodes.clear();
		relevant_set.clear();
		node_out.clear();
		relevant_root = root->get_instance_id();
		tree_dirty = false;
		_collect(root, *snap, mesh_index);
	} else {
		const bool check_ancestor = root != get_tree()->get_root(); // editor: only the edited scene
		for (size_t i = 0; i < relevant_nodes.size();) {
			const uint64_t id = relevant_nodes[i];
			auto drop = [&]() { // removed (or outside the collected root); re-added nodes come back via node_added
				relevant_set.erase(id);
				node_records.erase(id);
				node_out.erase(id);
				removed_ids.erase(id);
				relevant_nodes[i] = relevant_nodes.back();
				relevant_nodes.pop_back();
				structural = true;
			};
			if (!removed_ids.empty() && removed_ids.count(id)) {
				drop();
				continue;
			}
			NodeOut &o = node_out[id];
			const bool slice_due = (update_frame + _stagger_key(id)) % (feed_active ? FEED_SLICE_FRAMES : NODE_SLICE_FRAMES) == 0;
			bool read = !o.valid || o.always || o.hot > 0 || slice_due;
			const FeedMove *move = nullptr;
			if (feed_active && o.valid) {
				// Only what the engine reported as changed (lights always: their parameters are not instance state).
				read = slice_due || o.always || feed_dirty.count(id);
				auto mv = feed_moves.find(id);
				if (!read && mv != feed_moves.end()) {
					if (o.instances.size() == 1 && o.lights.empty() && o.instances[0].second.rs_instance.get_id() == mv->second.rs_instance) {
						move = &mv->second;
					} else {
						read = true;
					}
				}
			}
			Node *n = nullptr;
			if (read) { // the node itself is touched only when read (node_removed tells about the others)
				n = Object::cast_to<Node>(ObjectDB::get_instance(id));
				if (n == nullptr || !n->is_inside_tree() || (check_ancestor && n != root && !root->is_ancestor_of(n))) {
					drop();
					continue;
				}
			}
			if (move != nullptr) {
				// Engine feed: the node's instance moved; nothing else changed.
				auto rit = node_records.find(id);
				if (rit != node_records.end()) {
					GIInstance &inst = o.instances[0].second;
					if (inst.xform != move->xform) {
						patched.push_back(id);
					}
					inst.xform = move->xform;
					inst.aabb = move->xform.xform(rit->second.local_aabb);
					if (inst.deformed) {
						inst.aabb = inst.aabb.grow(0.25f + 0.5f * inst.aabb.get_longest_axis_size());
					}
					o.xform = move->xform;
					fast_reads++;
				}
			} else if (!feed_active && o.valid && !slice_due && (o.always || o.hot > 0) && o.lights.empty() && o.instances.size() == 1) {
				// Fast path (moving / deformed single-mesh node between full reads): only the transform.
				if (Node3D *n3 = Object::cast_to<Node3D>(n)) {
					const Transform3D x = n3->get_global_transform();
					auto rit = node_records.find(id);
					if (rit != node_records.end()) {
						GIInstance &inst = o.instances[0].second;
						if (inst.xform != x) {
							patched.push_back(id);
						}
						inst.xform = x;
						inst.aabb = x.xform(rit->second.local_aabb);
						if (inst.deformed) {
							inst.aabb = inst.aabb.grow(0.25f + 0.5f * inst.aabb.get_longest_axis_size());
						}
						if (x != o.xform) {
							o.hot = NODE_SLICE_FRAMES * 2;
						} else if (o.hot > 0) {
							o.hot--;
						}
						o.xform = x;
						fast_reads++;
					}
				}
			} else if (read) {
				nodes_visited++;
				GISceneSnapshot &tmp = scratch_snap; // reused: no allocation per node read
				tmp.meshes.clear();
				tmp.instances.clear();
				tmp.lights.clear();
				scratch_index.clear();
				collect_force_mm_refresh = feed_active && feed_dirty.count(id) > 0;
				_collect_node(n, tmp, scratch_index);
				collect_force_mm_refresh = false;
				switch (_compare_output(o, tmp)) {
					case OUTPUT_SAME:
						break;
					case OUTPUT_MOVED:
						patched.push_back(id);
						break;
					default:
						structural = true;
				}
				o.instances.clear();
				o.meshes = tmp.meshes;
				o.always = !tmp.lights.empty();
				for (const GIInstance &inst : tmp.instances) {
					o.instances.emplace_back(tmp.meshes[inst.mesh], inst);
					o.always = o.always || inst.deformed;
				}
				o.lights = tmp.lights;
				if (feed_active) {
					o.always = !o.lights.empty(); // deformed geometry is on the GPU; moves come from the feed
				}
				const Transform3D x = o.instances.empty() ? Transform3D() : o.instances[0].second.xform;
				if (o.valid && x != o.xform) {
					o.hot = NODE_SLICE_FRAMES * 2; // moving: read every frame for a while
				} else if (o.hot > 0) {
					o.hot--;
				}
				o.xform = x;
				o.valid = true;
			}
			i++;
		}
	}
	bool send = true;
	if (!full_walk) {
		if (structural) {
			for (const uint64_t id : relevant_nodes) {
				NodeOut &o = node_out[id];
				o.snap_instance = uint32_t(snap->instances.size());
				o.snap_light = uint32_t(snap->lights.size());
				for (const auto &m : o.meshes) {
					if (mesh_index.find(m->id) == mesh_index.end()) {
						mesh_index[m->id] = uint32_t(snap->meshes.size());
						snap->meshes.push_back(m);
					}
				}
				for (const auto &pi : o.instances) {
					snap->instances.push_back(pi.second);
					snap->instances.back().mesh = mesh_index[pi.first->id];
				}
				snap->lights.insert(snap->lights.end(), o.lights.begin(), o.lights.end());
			}
		} else if (!patched.empty()) {
			// Same structure as last_snap (same instances in the same order): copy it, patch the changed nodes.
			snap = std::make_shared<GISceneSnapshot>(*last_snap);
			for (const uint64_t id : patched) {
				const NodeOut &o = node_out[id];
				for (size_t k = 0; k < o.instances.size(); k++) {
					GIInstance &dst = snap->instances[o.snap_instance + k];
					const uint32_t mesh = dst.mesh; // canonical index, set when last_snap was built
					dst = o.instances[k].second;
					dst.mesh = mesh;
				}
				std::copy(o.lights.begin(), o.lights.end(), snap->lights.begin() + o.snap_light);
			}
		} else {
			snap = last_snap;
			send = false;
		}
	}
	const uint64_t ph_nodes = Time::get_singleton()->get_ticks_usec();
	nodes_ms = double(ph_nodes - t0) / 1000.0;
	// Canonical mesh order (by id): the same set of meshes always gives the same order and hash, so the
	// world tracer does not rebuild all geometry when only the scene tree order changed.
	if (structural) {
		std::vector<uint32_t> order(snap->meshes.size());
		for (uint32_t i = 0; i < order.size(); i++) {
			order[i] = i;
		}
		std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return snap->meshes[a]->id < snap->meshes[b]->id; });
		std::vector<uint32_t> remap(order.size());
		std::vector<std::shared_ptr<const GIMeshCPU>> sorted(order.size());
		for (uint32_t i = 0; i < order.size(); i++) {
			sorted[i] = snap->meshes[order[i]];
			remap[order[i]] = i;
		}
		snap->meshes = std::move(sorted);
		for (GIInstance &inst : snap->instances) {
			inst.mesh = remap[inst.mesh];
		}
	}
	if (structural) {
		std::vector<uint64_t> deformed_ids;
		for (const GIInstance &inst : snap->instances) {
			if (inst.deformed) {
				deformed_ids.push_back(inst.rs_instance.get_id());
			}
		}
		std::sort(deformed_ids.begin(), deformed_ids.end());
		uint64_t h = 1469598103934665603ull;
		for (const auto &m : snap->meshes) {
			h = (h ^ m->id) * 1099511628211ull;
		}
		for (const uint64_t id : deformed_ids) {
			h = (h ^ (id * 31 + 7)) * 1099511628211ull;
		}
		snap->mesh_set_hash = h;
	}
	Ref<Environment> env;
	if (Viewport *vp = get_viewport()) {
		if (Camera3D *cam = vp->get_camera_3d()) {
			env = cam->get_environment();
		}
		if (env.is_null() && vp->find_world_3d().is_valid()) {
			env = vp->find_world_3d()->get_environment();
		}
	}
	const bool fog = env.is_valid() && env->is_volumetric_fog_enabled();
	const float fog_length = fog ? float(env->get_volumetric_fog_length()) : 0.0f;
	if (snap->fog_enabled != fog || snap->fog_length != fog_length) {
		if (snap == last_snap) {
			snap = std::make_shared<GISceneSnapshot>(*last_snap);
		}
		snap->fog_enabled = fog;
		snap->fog_length = fog_length;
		send = true;
	}
	if (send) {
		gi->set_scene_snapshot(snap);
	}
	last_snap = snap;
	last_snap_gi = gi.ptr();
	collect_ms = double(Time::get_singleton()->get_ticks_usec() - t0) / 1000.0;
}

Dictionary GoghotGIScene::get_collect_stats() const {
	Dictionary d;
	d["collect_ms"] = collect_ms;
	d["nodes_visited"] = int64_t(nodes_visited);
	d["new_meshes"] = int64_t(new_meshes);
	d["mesh_cache"] = int64_t(mesh_cache.size());
	d["culled"] = int64_t(culled);
	d["nodes_ms"] = nodes_ms;
	d["fast_reads"] = int64_t(fast_reads);
	d["feed_active"] = feed_active;
	d["feed_records"] = int64_t(feed_records);
	// Material capture: material RID id -> captured linear albedo
	Dictionary cap;
	for (const auto &kv : captured) {
		cap[int64_t(kv.first)] = kv.second;
	}
	d["captured"] = cap;
	d["capture_pending"] = int64_t(capture_pending.size());
	return d;
}

Node *GoghotGIScene::_scene_root() const {
	if (Engine::get_singleton()->is_editor_hint()) {
		return get_tree()->get_edited_scene_root(); // not the editor's own UI
	}
	return get_tree()->get_root();
}

void GoghotGIScene::set_editor_preview(bool p_enable) {
	editor_preview = p_enable;
}

bool GoghotGIScene::get_editor_preview() const {
	return editor_preview;
}

void GoghotGIScene::_process(double p_delta) {
	if (Engine::get_singleton()->is_editor_hint() && !editor_preview) {
		return;
	}
	update_now();
}

void GoghotGIScene::set_gi(const Ref<GoghotScreenProbeGI> &p_gi) {
	gi = p_gi;
	set_process(gi.is_valid());
}

Ref<GoghotScreenProbeGI> GoghotGIScene::get_gi() const {
	return gi;
}

// Terrain3D (addons/terrain_3d): a plain Node3D that draws its clipmap through the RenderingServer, so
// the generic collection never sees it. Its height data is turned into one GI mesh per region (every
// TERRAIN_STEP vertex spacings) with a small baked colour texture (the ground textures' average colours
// blended like the terrain shader blends them, times the colour map). Built once per terrain node
// (edits made while running are not picked up until the node re-enters the tree).
static constexpr int TERRAIN_STEP = 1;

Color GoghotGIScene::_terrain_texture_color(Object *p_assets, int p_id) {
	auto it = terrain_tex_colors.find(p_id);
	if (it != terrain_tex_colors.end()) {
		return it->second;
	}
	Color c(0.5f, 0.5f, 0.5f);
	Object *ta = p_assets ? Object::cast_to<Object>(p_assets->call("get_texture_asset", p_id)) : nullptr;
	if (ta != nullptr) {
		Color tint = Color(ta->get("albedo_color")).srgb_to_linear();
		Color avg(1, 1, 1);
		Ref<Texture2D> tex = ta->get("albedo_texture");
		if (tex.is_valid()) {
			Ref<Image> img = tex->get_image();
			if (img.is_valid() && !img->is_empty()) {
				img = img->duplicate();
				if (img->is_compressed()) {
					img->decompress();
				}
				img->convert(Image::FORMAT_RGBA8);
				img->resize(16, 16, Image::INTERPOLATE_BILINEAR);
				double r = 0, g = 0, b = 0;
				for (int y = 0; y < 16; y++) {
					for (int x = 0; x < 16; x++) {
						// alpha of a Terrain3D albedo texture is height, not coverage
						const Color px = img->get_pixel(x, y);
						const Color l = Color(px.r, px.g, px.b).srgb_to_linear();
						r += l.r;
						g += l.g;
						b += l.b;
					}
				}
				avg = Color(float(r / 256.0), float(g / 256.0), float(b / 256.0));
			}
		}
		c = Color(avg.r * tint.r, avg.g * tint.g, avg.b * tint.b);
	}
	terrain_tex_colors[p_id] = c;
	return c;
}

void GoghotGIScene::_collect_terrain(Node *p_node, GISceneSnapshot &r_snap, std::unordered_map<uint64_t, uint32_t> &r_mesh_index) {
	const uint64_t nid = p_node->get_instance_id();
	Node3D *n3 = Object::cast_to<Node3D>(p_node);
	if (n3 == nullptr || !n3->is_visible_in_tree()) {
		return;
	}
	auto it = terrain_tiles.find(nid);
	if (it == terrain_tiles.end()) {
		Object *data = Object::cast_to<Object>(p_node->get("data"));
		Object *assets = Object::cast_to<Object>(p_node->get("assets"));
		if (data == nullptr) {
			return;
		}
		const Array locs = data->call("get_region_locations");
		if (locs.is_empty()) {
			return; // not loaded yet: try again next read
		}
		const int region_size = int(p_node->get("region_size"));
		const float spacing = float(p_node->get("vertex_spacing"));
		const int n = region_size / TERRAIN_STEP + 1; // samples per side
		const float step = spacing * TERRAIN_STEP;
		std::vector<TerrainTile> tiles;
		for (int ri = 0; ri < locs.size(); ri++) {
			const Vector2i loc = locs[ri];
			const Vector3 origin(loc.x * region_size * spacing, 0.0f, loc.y * region_size * spacing);
			auto mesh = std::make_shared<GIMeshCPU>();
			mesh->id = 0x4000000000000000ull | ((nid * 1315423911ull + uint64_t(ri)) & 0x3FFFFFFFFFFFFFFFull);
			std::vector<uint8_t> valid(size_t(n) * n, 0);
			PackedByteArray texels;
			texels.resize(int64_t(n) * n * 3);
			AABB box;
			bool first = true;
			double ar = 0, ag = 0, ab = 0;
			int64_t an = 0;
			for (int z = 0; z < n; z++) {
				for (int x = 0; x < n; x++) {
					const Vector3 p = origin + Vector3(x * step, 0.0f, z * step);
					const float h = float(data->call("get_height", p));
					const bool ok = !Math::is_nan(h) && !bool(data->call("get_control_hole", p));
					valid[size_t(z) * n + x] = ok ? 1 : 0;
					const Vector3 v(p.x, ok ? h : 0.0f, p.z);
					Vector3 nrm = data->call("get_normal", p);
					if (Math::is_nan(nrm.x) || nrm.length_squared() < 0.5f) {
						nrm = Vector3(0, 1, 0);
					}
					mesh->positions.insert(mesh->positions.end(), { v.x, v.y, v.z });
					mesh->normals.insert(mesh->normals.end(), { nrm.x, nrm.y, nrm.z, 0.0f });
					mesh->uvs.insert(mesh->uvs.end(), { (x + 0.5f) / n, (z + 0.5f) / n });
					// Ground colour: base / overlay texture blend (Vector3(base id, overlay id, blend)) times the colour map.
					const Vector3 tid = data->call("get_texture_id", p);
					Color c = _terrain_texture_color(assets, int(tid.x));
					if (tid.z > 0.0f) {
						c = c.lerp(_terrain_texture_color(assets, int(tid.y)), CLAMP(tid.z, 0.0f, 1.0f));
					}
					const Color cm = Color(data->call("get_color", p)).srgb_to_linear();
					c = Color(c.r * cm.r, c.g * cm.g, c.b * cm.b);
					const Color s = c.linear_to_srgb();
					const int64_t o = (int64_t(z) * n + x) * 3;
					texels.set(o, uint8_t(CLAMP(s.r, 0.0f, 1.0f) * 255.0f + 0.5f));
					texels.set(o + 1, uint8_t(CLAMP(s.g, 0.0f, 1.0f) * 255.0f + 0.5f));
					texels.set(o + 2, uint8_t(CLAMP(s.b, 0.0f, 1.0f) * 255.0f + 0.5f));
					if (ok) {
						ar += c.r;
						ag += c.g;
						ab += c.b;
						an++;
						if (first) {
							box = AABB(v, Vector3());
							first = false;
						} else {
							box.expand_to(v);
						}
					}
				}
			}
			for (int z = 0; z + 1 < n; z++) {
				for (int x = 0; x + 1 < n; x++) {
					const uint32_t i00 = uint32_t(z * n + x), i10 = i00 + 1, i01 = i00 + uint32_t(n), i11 = i01 + 1;
					if (!valid[i00] || !valid[i10] || !valid[i01] || !valid[i11]) {
						continue;
					}
					mesh->indices.insert(mesh->indices.end(), { i00, i10, i11, i00, i11, i01 });
				}
			}
			if (mesh->indices.empty()) {
				continue;
			}
			GIMeshCPU::Surface surf;
			surf.vertex_base = 0;
			surf.vertex_count = uint32_t(n) * n;
			surf.index_base = 0;
			surf.index_count = uint32_t(mesh->indices.size());
			surf.source_surface = 0;
			surf.has_normal = true;
			surf.has_tangent = false;
			mesh->surfaces.push_back(surf);
			TerrainTile tile;
			tile.mesh = mesh;
			tile.aabb = box.grow(0.1f);
			tile.texture = ImageTexture::create_from_image(Image::create_from_data(n, n, false, Image::FORMAT_RGB8, texels));
			GIMaterial mat;
			mat.albedo = Color(1, 1, 1);
			mat.emission = Color(0, 0, 0);
			mat.albedo_texture = tile.texture->get_rid();
			// Terrain3D draws distant ground with coarser LOD triangles, up to tens of cm below the height
			// data: probes on the drawn ground can sit under this mesh. Its back faces are not hit.
			mat.front_only = true;
			mat.texture_average = an > 0 ? Color(float(ar / an), float(ag / an), float(ab / an)) : Color(0.5f, 0.5f, 0.5f);
			tile.materials = std::make_shared<std::vector<GIMaterial>>(std::vector<GIMaterial>{ mat });
			tiles.push_back(tile);
		}
		it = terrain_tiles.emplace(nid, std::move(tiles)).first;
	}
	for (size_t t = 0; t < it->second.size(); t++) {
		const TerrainTile &tile = it->second[t];
		auto mi = r_mesh_index.find(tile.mesh->id);
		GIInstance inst;
		if (mi == r_mesh_index.end()) {
			inst.mesh = uint32_t(r_snap.meshes.size());
			r_mesh_index[tile.mesh->id] = inst.mesh;
			r_snap.meshes.push_back(tile.mesh);
		} else {
			inst.mesh = mi->second;
		}
		inst.xform = Transform3D(); // heights are world positions (Terrain3D ignores its node transform)
		inst.aabb = tile.aabb;
		inst.key = instance_key(p_node, uint64_t(t));
		inst.cast_shadow = true;
		inst.materials = tile.materials;
		r_snap.instances.push_back(std::move(inst));
	}
}

void GoghotGIScene::_capture_request(const Ref<Material> &p_mat, const Ref<Mesh> &p_mesh) {
	const uint64_t id = p_mat->get_rid().get_id();
	if (p_mesh.is_null() || capture_pending.count(id)) {
		return;
	}
	capture_pending.insert(id);
	CaptureJob j;
	j.mat_id = id;
	j.mat = p_mat;
	j.mesh = p_mesh;
	capture_queue.push_back(j);
}

void GoghotGIScene::_capture_step() {
	RenderingServer *rs = RenderingServer::get_singleton();
	for (size_t i = 0; i < capture_active.size();) {
		CaptureJob &j = capture_active[i];
		if (++j.wait < 3) { // rendered on the next frame draw; read after it
			i++;
			continue;
		}
		Color avg(0.5f, 0.5f, 0.5f);
		Ref<Image> img = rs->texture_2d_get(rs->viewport_get_texture(j.vp));
		if (img.is_valid() && !img->is_empty()) {
			if (img->is_compressed()) {
				img->decompress();
			}
			img->convert(Image::FORMAT_RGBA8);
			const PackedByteArray d = img->get_data();
			double r = 0, g = 0, b = 0;
			int64_t n = 0;
			for (int64_t k = 0; k + 3 < d.size(); k += 4) {
				if (d[k + 3] < 128) {
					continue; // background / cut out
				}
				const Color l = Color(d[k] / 255.0f, d[k + 1] / 255.0f, d[k + 2] / 255.0f).srgb_to_linear();
				r += l.r;
				g += l.g;
				b += l.b;
				n++;
			}
			if (n > 0) {
				avg = Color(float(r / n), float(g / n), float(b / n));
			}
		}
		captured[j.mat_id] = avg;
		capture_pending.erase(j.mat_id);
		rs->free_rid(j.inst);
		rs->free_rid(j.vp);
		rs->free_rid(j.cam);
		capture_active.erase(capture_active.begin() + i);
		capture_invalidate = true;
	}
	while (capture_active.size() < 4 && !capture_queue.empty()) {
		CaptureJob j = capture_queue.back();
		capture_queue.pop_back();
		if (!capture_scenario.is_valid()) {
			capture_scenario = rs->scenario_create();
			capture_env = rs->environment_create();
			rs->environment_set_background(capture_env, RenderingServer::ENV_BG_CLEAR_COLOR);
			rs->environment_set_tonemap(capture_env, RenderingServer::ENV_TONE_MAPPER_LINEAR, 1.0f, 1.0f);
			rs->scenario_set_environment(capture_scenario, capture_env);
		}
		const AABB a = j.mesh->get_aabb();
		const float size = MAX(a.get_longest_axis_size(), 0.01f) * 1.2f;
		const Vector3 c = a.get_center();
		// One view from above at an angle: sees tops (grass, ground cover) and sides.
		const Vector3 dir = Vector3(0.5f, 0.75f, 0.45f).normalized();
		j.vp = rs->viewport_create();
		rs->viewport_set_size(j.vp, 64, 64);
		rs->viewport_set_transparent_background(j.vp, true);
		rs->viewport_set_debug_draw(j.vp, RenderingServer::VIEWPORT_DEBUG_DRAW_UNSHADED);
		rs->viewport_set_scenario(j.vp, capture_scenario);
		j.cam = rs->camera_create();
		rs->camera_set_orthogonal(j.cam, size, 0.01f, size * 4.0f);
		rs->camera_set_transform(j.cam, Transform3D(Basis(), c + dir * size * 2.0f).looking_at(c, Vector3(0, 1, 0)));
		rs->viewport_attach_camera(j.vp, j.cam);
		j.inst = rs->instance_create2(j.mesh->get_rid(), capture_scenario);
		rs->instance_geometry_set_material_override(j.inst, j.mat->get_rid());
		rs->instance_geometry_set_cast_shadows_setting(j.inst, RenderingServer::SHADOW_CASTING_SETTING_OFF);
		rs->viewport_set_active(j.vp, true);
		rs->viewport_set_update_mode(j.vp, RenderingServer::VIEWPORT_UPDATE_ONCE);
		capture_active.push_back(j);
	}
	if (capture_invalidate && capture_active.empty() && capture_queue.empty()) {
		// Re-read every node once: their material sets now carry the captured albedos.
		capture_invalidate = false;
		for (auto &kv : node_records) {
			kv.second.valid = false;
		}
		for (auto &kv : node_out) {
			kv.second.valid = false;
		}
	}
}

void GoghotGIScene::_capture_free() {
	RenderingServer *rs = RenderingServer::get_singleton();
	for (CaptureJob &j : capture_active) {
		rs->free_rid(j.inst);
		rs->free_rid(j.vp);
		rs->free_rid(j.cam);
	}
	capture_active.clear();
	capture_queue.clear();
	capture_pending.clear();
	if (capture_scenario.is_valid()) {
		rs->free_rid(capture_scenario);
		rs->free_rid(capture_env);
		capture_scenario = RID();
		capture_env = RID();
	}
}

void GoghotGIScene::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_gi", "gi"), &GoghotGIScene::set_gi);
	ClassDB::bind_method(D_METHOD("get_gi"), &GoghotGIScene::get_gi);
	ClassDB::bind_method(D_METHOD("update_now"), &GoghotGIScene::update_now);
	ClassDB::bind_method(D_METHOD("get_collect_stats"), &GoghotGIScene::get_collect_stats);
	ClassDB::bind_method(D_METHOD("set_trace_min_size", "size"), &GoghotGIScene::set_trace_min_size);
	ClassDB::bind_method(D_METHOD("get_trace_min_size"), &GoghotGIScene::get_trace_min_size);
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "trace_min_size", PROPERTY_HINT_RANGE, "0,0.1,0.001"), "set_trace_min_size", "get_trace_min_size");
	ClassDB::bind_method(D_METHOD("set_editor_preview", "enable"), &GoghotGIScene::set_editor_preview);
	ClassDB::bind_method(D_METHOD("get_editor_preview"), &GoghotGIScene::get_editor_preview);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "editor_preview"), "set_editor_preview", "get_editor_preview");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "gi", PROPERTY_HINT_RESOURCE_TYPE, "GoghotScreenProbeGI"), "set_gi", "get_gi");
}

} // namespace goghot
