#include "hair.h"

#include <algorithm>

#include "gi/gi_node.h"

#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/capsule_shape3d.hpp>
#include <godot_cpp/classes/collision_shape3d.hpp>
#include <godot_cpp/classes/sphere_shape3d.hpp>
#include <godot_cpp/classes/camera_attributes.hpp>
#include <godot_cpp/classes/camera_attributes_physical.hpp>
#include <godot_cpp/classes/compositor.hpp>
#include <godot_cpp/classes/area_light3d.hpp>
#include <godot_cpp/classes/directional_light3d.hpp>
#include <godot_cpp/classes/omni_light3d.hpp>
#include <godot_cpp/classes/spot_light3d.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/environment.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_pipeline_color_blend_state.hpp>
#include <godot_cpp/classes/rd_pipeline_color_blend_state_attachment.hpp>
#include <godot_cpp/classes/rd_pipeline_depth_stencil_state.hpp>
#include <godot_cpp/classes/rd_pipeline_multisample_state.hpp>
#include <godot_cpp/classes/rd_pipeline_rasterization_state.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rd_sampler_state.hpp>
#include <godot_cpp/classes/rd_shader_source.hpp>
#include <godot_cpp/classes/rd_shader_spirv.hpp>
#include <godot_cpp/classes/rd_uniform.hpp>
#include <godot_cpp/classes/render_data.hpp>
#include <godot_cpp/classes/render_scene_buffers_rd.hpp>
#include <godot_cpp/classes/render_scene_data.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/skeleton3d.hpp>
#include <godot_cpp/classes/skin.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/uniform_set_cache_rd.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/classes/window.hpp>
#include <godot_cpp/classes/world3d.hpp>
#include <godot_cpp/classes/world_environment.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/vector3i.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include "hair/hair_bin.glsl.gen.h"
#include "hair/hair_common.glsl.gen.h"
#include "hair/hair_draw_frag.glsl.gen.h"
#include "hair/hair_draw_vert.glsl.gen.h"
#include "hair/hair_interp.glsl.gen.h"
#include "hair/hair_shadow.glsl.gen.h"
#include "hair/hair_sun_rays.glsl.gen.h"
#include "hair/hair_probe_rays.glsl.gen.h"
#include "hair/hair_probe_sh.glsl.gen.h"
#include "hair/hair_scalp.glsl.gen.h"
#include "hair/hair_shadow_mesh.glsl.gen.h"
#include "hair/hair_sim.glsl.gen.h"
#include "hair/hair_light.glsl.gen.h"
#include "hair/hair_prep.glsl.gen.h"
#include "hair/hair_raster.glsl.gen.h"
#include "hair/hair_scan.glsl.gen.h"
#include "hair/hair_xform.glsl.gen.h"

using namespace godot;
using RD = RenderingDevice;

namespace goghot {

static constexpr double Math_PI_CONST = 3.14159265358979323846;
static constexpr int VOX = 64; // hair_common.glsl
static constexpr int MAX_HAIR_LIGHTS = 4; // hair_common.glsl
static constexpr int TILE = 8;

// Layouts of hair_common.glsl (std430).
struct HairParamsGPU {
	float xform[16];
	float vox_origin[4];
	float base_color[4];
	float sun_dir[4];
	float sun_color[4];
	float shape[4];
	float lod[4];
	uint32_t info[4];
	float sh[9][4];
	float scalp_xform[16];
	float sim0[4];
	float sim1[4];
	float lights[MAX_HAIR_LIGHTS * 4][4];
};
static_assert(sizeof(HairParamsGPU) == 416 + MAX_HAIR_LIGHTS * 64, "HairParams layout");

struct FrameGPU {
	float view_proj[16];
	float view[16];
	float inv_proj[16];
	float vp_nojitter[16];
	float prev_vp_nojitter[16];
	float depth_params[4];
	float cam_pos[4];
	int32_t size[4];
	uint32_t caps[4];
};
static_assert(sizeof(FrameGPU) == 384, "Frame layout");

static void store_m(const Projection &p_m, float *r_out) {
	for (int c = 0; c < 4; c++) {
		for (int r = 0; r < 4; r++) {
			r_out[c * 4 + r] = p_m.columns[c][r];
		}
	}
}

static Ref<RDUniform> make_u(RD::UniformType p_type, int p_binding, const RID &p_a, const RID &p_b = RID()) {
	Ref<RDUniform> u;
	u.instantiate();
	u->set_uniform_type(p_type);
	u->set_binding(p_binding);
	u->add_id(p_a);
	if (p_b.is_valid()) {
		u->add_id(p_b);
	}
	return u;
}

std::mutex GoghotHairEffect::states_mutex;
std::vector<HairFrameState> GoghotHairEffect::states;
std::unordered_map<uint64_t, ShadowProxy> GoghotHairEffect::shadow_proxies;
static uint64_t shadow_serial_counter = 0;
static constexpr uint32_t SHADOW_TEX_WIDTH = 4096; // as in hair_common.glsl
static constexpr uint32_t PROBES = 4 * 4 * 4; // PROBE_RES^3, hair_common.glsl
static constexpr uint32_t PROBE_RAYS = 64;
static constexpr uint32_t MAX_COLLIDERS = 32; // per hair (hair_sim.glsl)

bool GoghotHairEffect::get_shadow_proxy(uint64_t p_node_id, ShadowProxy &r_proxy) {
	std::lock_guard<std::mutex> lock(states_mutex);
	auto it = shadow_proxies.find(p_node_id);
	if (it == shadow_proxies.end()) {
		return false;
	}
	r_proxy = it->second;
	return true;
}
static Ref<GoghotHairEffect> shared_effect;

void GoghotHairEffect::publish(const HairFrameState &p_state) {
	std::lock_guard<std::mutex> lock(states_mutex);
	for (HairFrameState &s : states) {
		if (s.node_id == p_state.node_id) {
			s = p_state;
			return;
		}
	}
	states.push_back(p_state);
}

void GoghotHairEffect::remove(uint64_t p_node_id) {
	std::lock_guard<std::mutex> lock(states_mutex);
	for (size_t i = 0; i < states.size(); i++) {
		if (states[i].node_id == p_node_id) {
			states.erase(states.begin() + i);
			return;
		}
	}
}

Ref<GoghotHairEffect> GoghotHairEffect::get_shared() {
	if (shared_effect.is_null()) {
		shared_effect.instantiate();
	}
	return shared_effect;
}

void GoghotHairEffect::free_shared() {
	shared_effect.unref();
	std::lock_guard<std::mutex> lock(states_mutex);
	states.clear();
}

void GoghotHairEffect::_create_resources() {
	rd = RenderingServer::get_singleton()->get_rendering_device();
	if (rd == nullptr) {
		return;
	}
	const char *bodies[PASS_MAX] = { HAIR_XFORM_GLSL, HAIR_INTERP_GLSL, HAIR_LIGHT_GLSL, HAIR_PREP_GLSL, HAIR_SCAN_GLSL, HAIR_BIN_GLSL, HAIR_RASTER_GLSL, HAIR_SHADOW_GLSL, HAIR_SUN_RAYS_GLSL, HAIR_PROBE_RAYS_GLSL, HAIR_PROBE_SH_GLSL, HAIR_SCALP_GLSL, HAIR_SIM_GLSL };
	for (int i = 0; i < PASS_MAX; i++) {
		Ref<RDShaderSource> src;
		src.instantiate();
		src->set_stage_source(RD::SHADER_STAGE_COMPUTE, String(HAIR_COMMON_GLSL) + String(bodies[i]));
		Ref<RDShaderSPIRV> spirv = rd->shader_compile_spirv_from_source(src);
		String err = spirv->get_stage_compile_error(RD::SHADER_STAGE_COMPUTE);
		if (!err.is_empty()) {
			UtilityFunctions::push_error("Goghot hair shader ", i, ": ", err);
			_free_resources();
			return;
		}
		shaders[i] = rd->shader_create_from_spirv(spirv);
		pipelines[i] = rd->compute_pipeline_create(shaders[i]);
	}
	Ref<RDSamplerState> ss;
	ss.instantiate();
	nearest_sampler = rd->sampler_create(ss);
	frame_buf = rd->storage_buffer_create(sizeof(FrameGPU));
	const char *draw_defines[DRAW_MAX] = { "MODE_DEPTH", "MODE_DEPTH_VELOCITY", "MODE_COMPOSITE" };
	for (int i = 0; i < DRAW_MAX; i++) {
		Ref<RDShaderSource> src;
		src.instantiate();
		src->set_stage_source(RD::SHADER_STAGE_VERTEX, String(HAIR_DRAW_VERT_GLSL));
		src->set_stage_source(RD::SHADER_STAGE_FRAGMENT, String("#version 450\n#define ") + draw_defines[i] + "\n" + String(HAIR_DRAW_FRAG_GLSL));
		Ref<RDShaderSPIRV> spirv = rd->shader_compile_spirv_from_source(src);
		String err = spirv->get_stage_compile_error(RD::SHADER_STAGE_VERTEX) + spirv->get_stage_compile_error(RD::SHADER_STAGE_FRAGMENT);
		if (!err.is_empty()) {
			UtilityFunctions::push_error("Goghot hair draw shader ", i, ": ", err);
			_free_resources();
			return;
		}
		draw_shaders[i] = rd->shader_create_from_spirv(spirv);
	}
	{
		Ref<RDTextureFormat> tf;
		tf.instantiate();
		tf->set_format(RD::DATA_FORMAT_R16G16_SFLOAT);
		tf->set_width(1);
		tf->set_height(1);
		tf->set_usage_bits(RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT);
		Ref<RDTextureView> tv;
		tv.instantiate();
		dummy_velocity = rd->texture_create(tf, tv);
	}
	ready = true;
}

void GoghotHairEffect::_free_gpu_hair(GPUHair &p_h) {
	for (RID *r : { &p_h.local_pts, &p_h.pinfo, &p_h.seg_point, &p_h.world_pts, &p_h.world_prev, &p_h.vis_rays, &p_h.probe_rays, &p_h.probe_sh, &p_h.strand_of, &p_h.strand_tris, &p_h.strand_frames, &p_h.scalp_rest, &p_h.sim_target, &p_h.sim_prev, &p_h.sim_colliders, &p_h.lit, &p_h.density, &p_h.guide_strands, &p_h.children, &p_h.child_of }) {
		if (r->is_valid()) {
			rd->free_rid(*r);
		}
		*r = RID();
	}
	if (p_h.shadow_pts.is_valid()) {
		retired.push_back({ p_h.shadow_pts, 4 }); // proxy materials may sample it until their node catches up
	}
	p_h.shadow_pts = RID();
	p_h.shadow_segments = PackedInt32Array();
	p_h.version = 0;
	p_h.has_prev = false;
	p_h.sim_valid = false;
	p_h.sim_frame = UINT64_MAX;
	p_h.probes_valid = false;
	p_h.scalp_surface = -1;
}

void GoghotHairEffect::_free_resources() {
	if (rd == nullptr) {
		return;
	}
	for (auto &kv : gpu) {
		_free_gpu_hair(kv.second);
	}
	gpu.clear();
	for (const Retired &r : retired) {
		rd->free_rid(r.rid);
	}
	retired.clear();
	for (int i = 0; i < PASS_MAX; i++) {
		if (shaders[i].is_valid()) {
			rd->free_rid(shaders[i]);
		}
		shaders[i] = RID();
		pipelines[i] = RID();
	}
	for (auto &kv : draw_framebuffers) {
		if (rd->framebuffer_is_valid(kv.second)) {
			rd->free_rid(kv.second);
		}
	}
	draw_framebuffers.clear();
	draw_pipelines.clear(); // freed with the shaders
	for (int i = 0; i < DRAW_MAX; i++) {
		if (draw_shaders[i].is_valid()) {
			rd->free_rid(draw_shaders[i]);
		}
		draw_shaders[i] = RID();
	}
	prev_vp.clear();
	for (RID *r : { &nearest_sampler, &params_buf, &frame_buf, &segs_buf, &tile_count, &tile_offset, &tile_cursor, &entries, &hair_depth, &hair_color, &hair_velocity, &dummy_velocity }) {
		if (r->is_valid()) {
			rd->free_rid(*r);
		}
		*r = RID();
	}
	params_cap = segs_cap = tiles_cap = entries_cap = 0;
	ready = false;
	rd = nullptr;
}

void GoghotHairEffect::_ensure(RID &p_buf, uint32_t &p_cap, uint32_t p_need, uint32_t p_stride) {
	if (p_buf.is_valid() && p_cap >= p_need) {
		return;
	}
	if (p_buf.is_valid()) {
		rd->free_rid(p_buf);
	}
	p_cap = MAX(p_need + p_need / 4, 64u);
	p_buf = rd->storage_buffer_create(p_cap * p_stride);
}

// Children of each guide: two nearest guides by root position (uniform grid search), random barycentric
// weights in the triangle of the three roots; children whose guides diverge follow their own guide instead.
struct ChildGPU {
	uint32_t guides[4];
	float weights[4];
	float offset[4];
};
static_assert(sizeof(ChildGPU) == 48, "Child layout");

static void nearest_two(const std::vector<Vector3> &p_roots, std::vector<int> &r_nn) {
	const int n = int(p_roots.size());
	r_nn.assign(size_t(n) * 2, -1);
	if (n < 3) {
		return;
	}
	AABB box(p_roots[0], Vector3());
	for (const Vector3 &r : p_roots) {
		box.expand_to(r);
	}
	const float vol = MAX(box.size.x, 1e-4f) * MAX(box.size.y, 1e-4f) * MAX(box.size.z, 1e-4f);
	const float cell = MAX(Math::pow(vol / float(n), 1.0f / 3.0f) * 2.0f, 1e-4f);
	Vector3i dims = Vector3i(int(box.size.x / cell) + 1, int(box.size.y / cell) + 1, int(box.size.z / cell) + 1);
	dims = Vector3i(MIN(dims.x, 256), MIN(dims.y, 256), MIN(dims.z, 256));
	auto cell_of = [&](const Vector3 &p) {
		Vector3 f = (p - box.position) / cell;
		return Vector3i(CLAMP(int(f.x), 0, dims.x - 1), CLAMP(int(f.y), 0, dims.y - 1), CLAMP(int(f.z), 0, dims.z - 1));
	};
	std::vector<int> start(size_t(dims.x) * dims.y * dims.z + 1, 0);
	std::vector<int> cell_idx(n);
	for (int i = 0; i < n; i++) {
		const Vector3i c = cell_of(p_roots[i]);
		cell_idx[i] = c.x + dims.x * (c.y + dims.y * c.z);
		start[cell_idx[i] + 1]++;
	}
	for (size_t i = 1; i < start.size(); i++) {
		start[i] += start[i - 1];
	}
	std::vector<int> fill(start.begin(), start.end() - 1);
	std::vector<int> sorted(n);
	for (int i = 0; i < n; i++) {
		sorted[fill[cell_idx[i]]++] = i;
	}
	for (int i = 0; i < n; i++) {
		const Vector3i c = cell_of(p_roots[i]);
		float best[2] = { 1e30f, 1e30f };
		int bi[2] = { -1, -1 };
		for (int radius = 1; radius <= 4 && bi[1] < 0; radius++) {
			for (int z = MAX(c.z - radius, 0); z <= MIN(c.z + radius, dims.z - 1); z++) {
				for (int y = MAX(c.y - radius, 0); y <= MIN(c.y + radius, dims.y - 1); y++) {
					for (int x = MAX(c.x - radius, 0); x <= MIN(c.x + radius, dims.x - 1); x++) {
						const int ci = x + dims.x * (y + dims.y * z);
						for (int k = start[ci]; k < start[ci + 1]; k++) {
							const int j = sorted[k];
							if (j == i) {
								continue;
							}
							const float d = p_roots[i].distance_squared_to(p_roots[j]);
							if (d < best[0]) {
								best[1] = best[0];
								bi[1] = bi[0];
								best[0] = d;
								bi[0] = j;
							} else if (d < best[1] && j != bi[0]) {
								best[1] = d;
								bi[1] = j;
							}
						}
					}
				}
			}
		}
		r_nn[size_t(i) * 2 + 0] = bi[0];
		r_nn[size_t(i) * 2 + 1] = bi[1];
	}
}

bool GoghotHairEffect::_upload(GPUHair &p_h, const Ref<GoghotHairData> &p_data, int p_children, const ScalpBinding *p_scalp) {
	_free_gpu_hair(p_h);
	if (p_data.is_null() || !p_data->is_valid()) {
		return false;
	}
	const PackedVector3Array pts = p_data->get_points();
	const PackedInt32Array offs = p_data->get_strand_offsets();
	const PackedFloat32Array widths = p_data->get_widths();
	const int strands = p_data->get_strand_count();
	const uint32_t guide_points = uint32_t(pts.size());
	const int per = CLAMP(p_children, 0, 16);

	// Children (generated in local space, positions computed on the GPU every frame).
	std::vector<ChildGPU> children;
	std::vector<uint32_t> child_counts; // points per child
	if (per > 0 && strands >= 3) {
		std::vector<Vector3> roots(strands);
		for (int s = 0; s < strands; s++) {
			roots[s] = pts[offs[s]];
		}
		std::vector<int> nn;
		nearest_two(roots, nn);
		auto sample = [&](int g, float t) {
			const int a = offs[g], n = offs[g + 1] - a;
			const float f = t * float(n - 1);
			const int i0 = MIN(int(f), n - 2);
			return pts[a + i0].lerp(pts[a + i0 + 1], f - float(i0));
		};
		uint32_t next_point = guide_points;
		uint64_t rng = 0x9E3779B97F4A7C15ull;
		auto rnd = [&]() {
			rng ^= rng << 13;
			rng ^= rng >> 7;
			rng ^= rng << 17;
			return float(rng >> 40) / float(1 << 24);
		};
		children.reserve(size_t(strands) * per);
		for (int g = 0; g < strands; g++) {
			const int g1 = nn[size_t(g) * 2], g2 = nn[size_t(g) * 2 + 1];
			if (g1 < 0 || g2 < 0) {
				continue;
			}
			// Do the three guides stay together? Compare their spread along the strand with the root spread.
			bool together = true;
			for (int j : { g1, g2 }) {
				const float root_d = roots[g].distance_to(roots[j]);
				for (float t : { 0.25f, 0.5f, 0.75f, 1.0f }) {
					if (sample(g, t).distance_to(sample(j, t)) > 3.0f * root_d + 0.005f) {
						together = false;
					}
				}
			}
			const uint32_t n = uint32_t(offs[g + 1] - offs[g]);
			for (int c = 0; c < per; c++) {
				float r1 = rnd(), r2 = rnd();
				if (r1 + r2 > 1.0f) {
					r1 = 1.0f - r1;
					r2 = 1.0f - r2;
				}
				const float w0 = 1.0f - r1 - r2;
				ChildGPU ch = {};
				ch.guides[0] = uint32_t(g);
				ch.guides[1] = uint32_t(g1);
				ch.guides[2] = uint32_t(g2);
				ch.guides[3] = next_point;
				if (together) {
					ch.weights[0] = w0;
					ch.weights[1] = r1;
					ch.weights[2] = r2;
				} else {
					// Follow guide g, rooted inside half of the triangle around it.
					const Vector3 off = ((roots[g1] - roots[g]) * r1 + (roots[g2] - roots[g]) * r2) * 0.5f;
					ch.weights[0] = 1.0f;
					ch.weights[3] = 1.0f;
					ch.offset[0] = off.x;
					ch.offset[1] = off.y;
					ch.offset[2] = off.z;
				}
				children.push_back(ch);
				child_counts.push_back(n);
				next_point += n;
			}
		}
	}
	uint32_t child_points = 0;
	for (uint32_t c : child_counts) {
		child_points += c;
	}
	const uint32_t np = guide_points + child_points;
	const uint32_t ns = np - uint32_t(strands) - uint32_t(children.size());

	PackedFloat32Array local;
	local.resize(int64_t(guide_points) * 4);
	PackedInt32Array pinfo;
	pinfo.resize(np);
	PackedInt32Array seg_point;
	seg_point.resize(ns);
	PackedInt32Array guide_strands;
	guide_strands.resize(int64_t(strands) * 2);
	PackedInt32Array child_of;
	child_of.resize(MAX(child_points, 1u));
	float *lp = local.ptrw();
	int32_t *pi = pinfo.ptrw();
	int32_t *sp = seg_point.ptrw();
	uint32_t seg = 0;
	// Point info + segments of a strand of n points starting at point a.
	auto add_strand = [&](uint32_t a, uint32_t n, uint32_t strand) {
		// Random rank (0..255) per strand: the distance LOD keeps the strands below a threshold.
		uint64_t hsh = (uint64_t(strand) + 1u) * 0x9E3779B97F4A7C15ull;
		hsh = (hsh ^ (hsh >> 31)) * 0xBF58476D1CE4E5B9ull;
		const uint32_t rank = uint32_t(hsh >> 56);
		for (uint32_t i = a; i < a + n; i++) {
			const float t = float(i - a) / float(n - 1);
			uint32_t info = uint32_t(t * 65535.0f + 0.5f) | (rank << 24);
			if (i == a) {
				info |= 0x10000u;
			}
			if (i == a + n - 1) {
				info |= 0x20000u;
			} else {
				const uint32_t flags = (i == a ? 1u : 0u) | (i == a + n - 2 ? 2u : 0u);
				sp[seg++] = int32_t(i | (flags << 30));
			}
			pi[i] = int32_t(info);
		}
	};
	for (int s = 0; s < strands; s++) {
		const int a = offs[s], b = offs[s + 1];
		guide_strands.set(s * 2, a);
		guide_strands.set(s * 2 + 1, b - a);
		for (int i = a; i < b; i++) {
			const float t = float(i - a) / float(b - 1 - a);
			lp[i * 4 + 0] = pts[i].x;
			lp[i * 4 + 1] = pts[i].y;
			lp[i * 4 + 2] = pts[i].z;
			lp[i * 4 + 3] = widths.is_empty() ? Math::lerp(p_data->get_root_width(), p_data->get_tip_width(), t) : widths[i];
		}
		add_strand(uint32_t(a), uint32_t(b - a), uint32_t(s));
	}
	int32_t *co = child_of.ptrw();
	for (size_t c = 0; c < children.size(); c++) {
		add_strand(children[c].guides[3], child_counts[c], uint32_t(strands) + uint32_t(c));
		for (uint32_t k = 0; k < child_counts[c]; k++) {
			co[children[c].guides[3] - guide_points + k] = int32_t(c);
		}
	}
	PackedByteArray child_bytes;
	child_bytes.resize(int64_t(MAX(children.size(), size_t(1))) * sizeof(ChildGPU));
	child_bytes.fill(0);
	if (!children.empty()) {
		memcpy(child_bytes.ptrw(), children.data(), children.size() * sizeof(ChildGPU));
	}

	p_h.points = np;
	p_h.guide_points = guide_points;
	p_h.child_points = child_points;
	p_h.segments = ns;
	p_h.local_pts = rd->storage_buffer_create(guide_points * 16, local.to_byte_array());
	p_h.pinfo = rd->storage_buffer_create(np * 4, pinfo.to_byte_array());
	p_h.seg_point = rd->storage_buffer_create(ns * 4, seg_point.to_byte_array());
	p_h.world_pts = rd->storage_buffer_create(np * 16);
	p_h.world_prev = rd->storage_buffer_create(np * 16);
	p_h.lit = rd->storage_buffer_create(np * 8);
	p_h.vis_rays = rd->storage_buffer_create(np * 32);
	p_h.probe_rays = rd->storage_buffer_create(PROBES * PROBE_RAYS * 32);
	p_h.probe_sh = rd->storage_buffer_create(PROBES * 4 * 16);
	p_h.density = rd->storage_buffer_create(VOX * VOX * VOX * 4);
	p_h.guide_strands = rd->storage_buffer_create(uint32_t(strands) * 8, guide_strands.to_byte_array());
	p_h.children = rd->storage_buffer_create(uint32_t(child_bytes.size()), child_bytes);
	p_h.child_of = rd->storage_buffer_create(uint32_t(child_of.size()) * 4, child_of.to_byte_array());
	{
		// Typical fiber width (median), for the distance LOD.
		std::vector<float> w(guide_points);
		for (uint32_t i = 0; i < guide_points; i++) {
			w[i] = lp[i * 4 + 3];
		}
		std::nth_element(w.begin(), w.begin() + w.size() / 2, w.end());
		p_h.ref_width = w.empty() ? 0.0f : w[w.size() / 2];
	}
	{
		Ref<RDTextureFormat> tf;
		tf.instantiate();
		tf->set_format(RD::DATA_FORMAT_R32G32B32A32_SFLOAT);
		tf->set_width(SHADOW_TEX_WIDTH);
		tf->set_height((np + SHADOW_TEX_WIDTH - 1) / SHADOW_TEX_WIDTH);
		tf->set_usage_bits(RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT);
		Ref<RDTextureView> tv;
		tv.instantiate();
		p_h.shadow_pts = rd->texture_create(tf, tv);
		rd->texture_clear(p_h.shadow_pts, Color(0, 0, 0, 0), 0, 1, 0, 1);
		p_h.shadow_segments.resize(ns);
		int32_t *ss = p_h.shadow_segments.ptrw();
		for (uint32_t k = 0; k < ns; k++) {
			ss[k] = sp[k] & 0x3FFFFFFF;
		}
	}
	// Scalp binding: guide points in their root triangle's frame (replacing the hair local positions).
	const bool bound = p_scalp && p_scalp->local.size() == int64_t(guide_points) * 4 && p_scalp->strand_tris.size() == int64_t(strands) * 3 && !p_scalp->rest_positions.is_empty();
	if (bound) {
		rd->buffer_update(p_h.local_pts, 0, guide_points * 16, p_scalp->local.to_byte_array());
		PackedInt32Array strand_of;
		strand_of.resize(guide_points);
		PackedInt32Array tris;
		tris.resize(int64_t(strands) * 4);
		for (int s = 0; s < strands; s++) {
			for (int i = offs[s]; i < offs[s + 1]; i++) {
				strand_of.set(i, s);
			}
			for (int j = 0; j < 3; j++) {
				tris.set(s * 4 + j, p_scalp->strand_tris[s * 3 + j]);
			}
			tris.set(s * 4 + 3, 0);
		}
		p_h.strand_of = rd->storage_buffer_create(guide_points * 4, strand_of.to_byte_array());
		p_h.strand_tris = rd->storage_buffer_create(uint32_t(strands) * 16, tris.to_byte_array());
		p_h.strand_frames = rd->storage_buffer_create(uint32_t(strands) * 64);
		p_h.scalp_rest = rd->storage_buffer_create(uint32_t(p_scalp->rest_positions.size()) * 4, p_scalp->rest_positions.to_byte_array());
		p_h.scalp_surface = p_scalp->surface;
	}
	p_h.sim_target = rd->storage_buffer_create(guide_points * 16);
	p_h.sim_prev = rd->storage_buffer_create(guide_points * 16);
	p_h.sim_colliders = rd->storage_buffer_create(MAX_COLLIDERS * 32);
	p_h.guide_strands_n = uint32_t(strands);
	p_h.version = _version_key(p_data, per, p_scalp);
	return true;
}

void GoghotHairEffect::_render_callback(int32_t p_effect_callback_type, RenderData *p_render_data) {
	if (p_effect_callback_type != EFFECT_CALLBACK_TYPE_POST_SKY || !ready || p_render_data == nullptr) {
		return;
	}
	RenderSceneBuffersRD *rb = Object::cast_to<RenderSceneBuffersRD>(p_render_data->get_render_scene_buffers().ptr());
	RenderSceneData *sd = p_render_data->get_render_scene_data();
	if (rb == nullptr || sd == nullptr || rb->get_view_count() != 1) {
		return;
	}
	std::vector<HairFrameState> frame_states;
	{
		std::lock_guard<std::mutex> lock(states_mutex);
		frame_states = states;
	}
	for (size_t i = 0; i < retired.size();) {
		if (--retired[i].frames <= 0) {
			rd->free_rid(retired[i].rid);
			retired[i] = retired.back();
			retired.pop_back();
		} else {
			i++;
		}
	}
	// Drop GPU data of hairs that are gone.
	for (auto it = gpu.begin(); it != gpu.end();) {
		bool alive = false;
		for (const HairFrameState &s : frame_states) {
			alive = alive || s.node_id == it->first;
		}
		if (!alive) {
			_free_gpu_hair(it->second);
			{
				std::lock_guard<std::mutex> lock(states_mutex);
				shadow_proxies.erase(it->first);
			}
			it = gpu.erase(it);
		} else {
			++it;
		}
	}
	struct Item {
		const HairFrameState *state;
		GPUHair *g;
		uint32_t seg_base;
		GoghotScreenProbeGI *gi; // traces the hair's GI probes, or null (no hardware ray tracing world)
		bool sun_rays; // and the scene's sun shadow on the hair
		uint32_t sim_flags; // hair_sim.glsl SIM_*
	};
	std::vector<Item> items;
	uint32_t total_segs = 0;
	for (const HairFrameState &s : frame_states) {
		if (s.data.is_null()) {
			continue;
		}
		GPUHair &g = gpu[s.node_id];
		if (g.version != _version_key(s.data, CLAMP(s.children_per_strand, 0, 16), s.scalp.get())) {
			if (!_upload(g, s.data, s.children_per_strand, s.scalp.get())) {
				continue;
			}
			std::lock_guard<std::mutex> lock(states_mutex);
			ShadowProxy &sp = shadow_proxies[s.node_id];
			sp.points = g.shadow_pts;
			sp.segments = g.shadow_segments;
			sp.serial = ++shadow_serial_counter;
		}
		items.push_back({ &s, &g, total_segs, nullptr, false, 0u });
		total_segs += g.segments;
	}
	if (items.empty()) {
		return;
	}

	const Vector2i size = rb->get_internal_size();
	const Vector2i tiles((size.x + TILE - 1) / TILE, (size.y + TILE - 1) / TILE);
	const uint32_t tile_n = uint32_t(tiles.x * tiles.y);
	_ensure(params_buf, params_cap, uint32_t(items.size()), sizeof(HairParamsGPU));
	_ensure(segs_buf, segs_cap, total_segs, 64);
	const uint32_t old_tiles = tiles_cap;
	_ensure(tile_count, tiles_cap, tile_n, 4);
	if (tiles_cap != old_tiles || !tile_offset.is_valid()) {
		uint32_t c = tiles_cap;
		uint32_t dummy = 0;
		if (tile_offset.is_valid()) {
			rd->free_rid(tile_offset);
			rd->free_rid(tile_cursor);
		}
		tile_offset = RID();
		tile_cursor = RID();
		_ensure(tile_offset, dummy, c, 4);
		dummy = 0;
		_ensure(tile_cursor, dummy, c, 4);
	}
	_ensure(entries, entries_cap, MIN(MAX(total_segs * 12u, 1u << 22), 1u << 26), 4);

	// Frame constants.
	const Projection proj = sd->get_cam_projection();
	const Transform3D cam = sd->get_cam_transform();
	const Projection view(cam.affine_inverse());
	FrameGPU f = {};
	store_m(proj * view, f.view_proj);
	store_m(view, f.view);
	store_m(proj.inverse(), f.inv_proj);
	// Motion vectors without the TAA jitter (Godot adds it as a clip space offset: proj[2].xy for a symmetric
	// perspective frustum).
	Projection proj_nj = proj;
	proj_nj.columns[2][0] = 0.0f;
	proj_nj.columns[2][1] = 0.0f;
	const Projection vp_nj = proj_nj * view;
	const uint64_t target_key = rb->get_render_target().get_id();
	auto prev_it = prev_vp.find(target_key);
	const Projection prev_vp_nj = prev_it != prev_vp.end() ? prev_it->second : vp_nj;
	prev_vp[target_key] = vp_nj;
	store_m(vp_nj, f.vp_nojitter);
	store_m(prev_vp_nj, f.prev_vp_nojitter);
	f.depth_params[0] = proj.columns[2][2];
	f.depth_params[1] = proj.columns[3][2];
	f.depth_params[2] = proj.columns[2][3];
	f.depth_params[3] = proj.columns[3][3];
	// Multisampled: the engine resolves color, depth and velocity again after the transparent pass, so the hair is
	// drawn into the multisampled targets instead of written into the resolved ones.
	const bool msaa = rb->get_msaa_3d() != RenderingServer::VIEWPORT_MSAA_DISABLED;
	const bool has_velocity = rb->has_texture("render_buffers", msaa ? "velocity_msaa" : "velocity");
	f.caps[2] = (has_velocity ? 1u : 0u) | (msaa ? 2u : 0u);
	f.cam_pos[0] = cam.origin.x;
	f.cam_pos[1] = cam.origin.y;
	f.cam_pos[2] = cam.origin.z;
	f.size[0] = size.x;
	f.size[1] = size.y;
	f.size[2] = tiles.x;
	f.size[3] = tiles.y;
	f.caps[0] = entries_cap;
	f.caps[1] = total_segs;
	PackedByteArray fb;
	fb.resize(sizeof(f));
	memcpy(fb.ptrw(), &f, sizeof(f));
	rd->buffer_update(frame_buf, 0, sizeof(f), fb);

	// Per hair constants.
	PackedByteArray pb;
	pb.resize(int64_t(items.size()) * sizeof(HairParamsGPU));
	HairParamsGPU *hp = reinterpret_cast<HairParamsGPU *>(pb.ptrw());
	for (size_t k = 0; k < items.size(); k++) {
		const HairFrameState &s = *items[k].state;
		HairParamsGPU &p = hp[k];
		p = {};
		store_m(Projection(s.xform), p.xform);
		// Voxel grid: a cube around the hair bounds (padded so shadow marches start inside).
		const AABB box = s.world_aabb.grow(0.02f);
		const float extent = MAX(box.size.x, MAX(box.size.y, box.size.z));
		const float vs = MAX(extent / float(VOX), 1e-4f);
		const Vector3 org = box.get_center() - Vector3(0.5f, 0.5f, 0.5f) * (vs * VOX);
		p.vox_origin[0] = org.x;
		p.vox_origin[1] = org.y;
		p.vox_origin[2] = org.z;
		p.vox_origin[3] = vs;
		p.base_color[0] = s.base_color.r;
		p.base_color[1] = s.base_color.g;
		p.base_color[2] = s.base_color.b;
		p.base_color[3] = s.roughness;
		p.sun_dir[0] = s.sun_dir.x;
		p.sun_dir[1] = s.sun_dir.y;
		p.sun_dir[2] = s.sun_dir.z;
		p.sun_dir[3] = s.has_sun ? 1.0f : 0.0f;
		p.sun_color[0] = s.sun_color.r;
		p.sun_color[1] = s.sun_color.g;
		p.sun_color[2] = s.sun_color.b;
		const int light_count = MIN(int(s.local_lights.size() / 16), MAX_HAIR_LIGHTS);
		p.sun_color[3] = float(light_count);
		memcpy(p.lights, s.local_lights.ptr(), size_t(light_count) * 16 * sizeof(float));
		p.shape[0] = CLAMP(s.fiber_opacity, 0.0f, 1.0f);
		p.shape[1] = MAX(s.shadow_density, 0.0f);
		p.shape[2] = CLAMP(s.ambient_occlusion, 0.0f, 1.0f);
		p.shape[3] = MAX(s.width_scale, 0.0f);
		// Distance LOD: when fibers get thinner than lod_target_width pixels, keep fewer (random) strands and
		// widen them by the same factor, so the hair's coverage stays the same.
		float keep = 1.0f;
		if (s.lod_enabled && s.lod_target_width > 0.0f) {
			const float dist = MAX(cam.origin.distance_to(s.world_aabb.get_center()) - 0.5f * s.world_aabb.size.length(), 0.05f);
			const float px_per_m = 0.5f * float(size.y) * Math::abs(proj.columns[1][1]) / dist; // Y may be flipped
			const float w_px = items[k].g->ref_width * s.xform.basis.get_column(0).length() * s.width_scale * px_per_m;
			keep = CLAMP(w_px / s.lod_target_width, CLAMP(s.lod_min_fraction, 1.0f / 256.0f, 1.0f), 1.0f);
		}
		p.lod[0] = keep * 256.0f;
		p.lod[1] = 1.0f / keep;
		items[k].g->kept = keep;
		p.info[0] = items[k].g->points;
		p.info[1] = items[k].g->segments;
		p.info[2] = items[k].seg_base;
		GoghotScreenProbeGI *gfx = s.gi_effect_id ? Object::cast_to<GoghotScreenProbeGI>(ObjectDB::get_instance(s.gi_effect_id)) : nullptr;
		items[k].gi = (gfx && gfx->has_world_rays()) ? gfx : nullptr;
		items[k].sun_rays = items[k].gi && s.has_sun;
		p.info[3] = 1u | (items[k].sun_rays ? 2u : 0u) | (items[k].gi ? 4u : 0u) | (items[k].g->scalp_surface >= 0 ? 8u : 0u) | (uint32_t(MAX(s.debug_view, 0)) << 8);
		store_m(Projection(s.scalp_xform), p.scalp_xform);
		p.sim0[0] = s.gravity.x;
		p.sim0[1] = s.gravity.y;
		p.sim0[2] = s.gravity.z;
		p.sim0[3] = s.sim_dt;
		{
			// Steps once per process frame (other viewports of the frame reuse the state). Time corrected Verlet:
			// the last step's displacement is scaled by this step's dt / the last one's.
			GPUHair &g = *items[k].g;
			uint32_t flags = 0;
			if (s.simulate) {
				flags = (g.sim_frame != s.sim_frame ? 1u : 0u) | (g.sim_valid ? 0u : 2u);
				if ((flags & 1u) && !(flags & 2u)) {
					p.sim1[3] = g.sim_dt_prev > 1e-5f ? MIN(s.sim_dt / g.sim_dt_prev, 2.0f) : 1.0f;
				}
				if (flags & 1u) {
					g.sim_dt_prev = s.sim_dt;
				}
				g.sim_frame = s.sim_frame;
				g.sim_valid = true;
			} else {
				g.sim_valid = false;
			}
			items[k].sim_flags = flags;
		}
		p.sim1[0] = CLAMP(s.stiffness_global, 0.0f, 1.0f);
		p.sim1[1] = CLAMP(s.stiffness_local, 0.0f, 1.0f);
		p.sim1[2] = CLAMP(s.damping, 0.0f, 1.0f);
		if (s.simulate && !s.colliders.is_empty()) {
			const int64_t n = MIN(s.colliders.size(), int64_t(MAX_COLLIDERS) * 8);
			rd->buffer_update(items[k].g->sim_colliders, 0, uint32_t(n) * 4, s.colliders.to_byte_array().slice(0, n * 4));
		}
		for (int i = 0; i < 9; i++) {
			const Color c = s.sky_sh.size() == 9 ? s.sky_sh[i] : (i == 0 ? s.ambient * 3.5449077f : Color(0, 0, 0)); // constant: L00 = c * sqrt(4 pi)
			p.sh[i][0] = c.r;
			p.sh[i][1] = c.g;
			p.sh[i][2] = c.b;
		}
	}
	rd->buffer_update(params_buf, 0, pb.size(), pb);
	rd->buffer_clear(tile_count, 0, tile_n * 4);
	for (const Item &it : items) {
		rd->buffer_clear(it.g->density, 0, VOX * VOX * VOX * 4);
	}

	_ensure_targets(size, msaa);
	rd->texture_clear(hair_depth, Color(0, 0, 0, 0), 0, 1, 0, 1);
	if (msaa) {
		rd->texture_clear(hair_color, Color(0, 0, 0, 1), 0, 1, 0, 1);
	}
	const RID color = rb->get_color_layer(0);
	const RID depth = rb->get_depth_layer(0);
	auto buf = [&](int b, const RID &r) { return make_u(RD::UNIFORM_TYPE_STORAGE_BUFFER, b, r); };
	auto push = [&](int64_t cl, uint32_t hair, uint32_t extra = 0) {
		PackedByteArray pc;
		pc.resize(16);
		pc.fill(0);
		pc.encode_u32(0, hair);
		pc.encode_u32(4, extra);
		rd->compute_list_set_push_constant(cl, pc, pc.size());
	};
	auto dispatch = [&](int64_t cl, Pass pass, const TypedArray<RDUniform> &us, uint32_t x, uint32_t y) {
		rd->compute_list_bind_compute_pipeline(cl, pipelines[pass]);
		rd->compute_list_bind_uniform_set(cl, UniformSetCacheRD::get_cache(shaders[pass], 0, us), 0);
	};

	rd->capture_timestamp("goghot_hair_begin");
	int64_t cl = rd->compute_list_begin();
	for (size_t k = 0; k < items.size(); k++) {
		GPUHair &g = *items[k].g;
		const bool bound = g.scalp_surface >= 0;
		const bool sim = items[k].state->simulate;
		if (bound) {
			// This frame's scalp: Godot's deformed vertex buffer when skinned, else the rest positions.
			RID src = RenderingServer::get_singleton()->instance_surface_get_vertex_buffer_rd_rid(items[k].state->scalp_instance, g.scalp_surface);
			const bool deformed = src.is_valid() && items[k].state->scalp_deformed;
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, deformed ? src : g.scalp_rest));
			us.push_back(buf(2, g.strand_tris));
			us.push_back(buf(3, g.strand_frames));
			dispatch(cl, PASS_SCALP, us, 0, 0);
			push(cl, uint32_t(k), g.guide_strands_n);
			rd->compute_list_dispatch(cl, (g.guide_strands_n + 63) / 64, 1, 1);
			rd->compute_list_add_barrier(cl);
		}
		{
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, g.local_pts));
			us.push_back(buf(2, g.pinfo));
			us.push_back(buf(3, sim ? g.sim_target : g.world_pts));
			us.push_back(buf(4, g.density));
			us.push_back(buf(5, bound ? g.strand_of : g.pinfo));
			us.push_back(buf(6, bound ? g.strand_frames : g.world_pts));
			dispatch(cl, PASS_XFORM, us, 0, 0);
			PackedByteArray pc;
			pc.resize(16);
			pc.fill(0);
			pc.encode_u32(0, uint32_t(k));
			pc.encode_u32(4, g.guide_points);
			pc.encode_u32(8, sim ? 1u : 0u);
			rd->compute_list_set_push_constant(cl, pc, pc.size());
			rd->compute_list_dispatch(cl, (g.guide_points + 63) / 64, 1, 1);
			rd->compute_list_add_barrier(cl);
		}
		if (sim) {
			const HairFrameState &st = *items[k].state;
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, g.guide_strands));
			us.push_back(buf(2, g.sim_target));
			us.push_back(buf(3, g.world_pts));
			us.push_back(buf(4, g.sim_prev));
			us.push_back(buf(5, g.sim_colliders));
			dispatch(cl, PASS_SIM, us, 0, 0);
			PackedByteArray pc;
			pc.resize(16);
			pc.encode_u32(0, uint32_t(k));
			pc.encode_u32(4, g.guide_strands_n);
			pc.encode_u32(8, items[k].sim_flags);
			pc.encode_u32(12, uint32_t(MIN(st.colliders.size() / 8, int64_t(MAX_COLLIDERS))));
			rd->compute_list_set_push_constant(cl, pc, pc.size());
			rd->compute_list_dispatch(cl, (g.guide_strands_n + 63) / 64, 1, 1);
			rd->compute_list_add_barrier(cl);
			// Density of the simulated guides (hair_xform.glsl XFORM_SPLAT).
			TypedArray<RDUniform> xs;
			xs.push_back(buf(0, params_buf));
			xs.push_back(buf(1, g.local_pts));
			xs.push_back(buf(2, g.pinfo));
			xs.push_back(buf(3, g.world_pts));
			xs.push_back(buf(4, g.density));
			xs.push_back(buf(5, bound ? g.strand_of : g.pinfo));
			xs.push_back(buf(6, bound ? g.strand_frames : g.sim_target));
			dispatch(cl, PASS_XFORM, xs, 0, 0);
			pc.encode_u32(4, g.guide_points);
			pc.encode_u32(8, 2u);
			pc.encode_u32(12, 0u);
			rd->compute_list_set_push_constant(cl, pc, pc.size());
			rd->compute_list_dispatch(cl, (g.guide_points + 63) / 64, 1, 1);
			rd->compute_list_add_barrier(cl);
		}
		if (g.child_points > 0) {
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, g.guide_strands));
			us.push_back(buf(2, g.children));
			us.push_back(buf(3, g.child_of));
			us.push_back(buf(4, g.world_pts));
			us.push_back(buf(5, g.density));
			us.push_back(buf(6, g.pinfo));
			dispatch(cl, PASS_INTERP, us, 0, 0);
			PackedByteArray pc;
			pc.resize(16);
			pc.fill(0);
			pc.encode_u32(0, uint32_t(k));
			pc.encode_u32(4, g.child_points);
			pc.encode_u32(8, g.guide_points);
			rd->compute_list_set_push_constant(cl, pc, pc.size());
			rd->compute_list_dispatch(cl, (g.child_points + 63) / 64, 1, 1);
			rd->compute_list_add_barrier(cl);
		}
		if (items[k].gi) {
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, g.probe_rays));
			dispatch(cl, PASS_PROBE_RAYS, us, 0, 0);
			push(cl, uint32_t(k), frame_counter);
			rd->compute_list_dispatch(cl, PROBES * PROBE_RAYS / 64, 1, 1);
		}
		if (items[k].sun_rays) {
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, g.pinfo));
			us.push_back(buf(2, g.world_pts));
			us.push_back(buf(3, g.vis_rays));
			dispatch(cl, PASS_SUN_RAYS, us, 0, 0);
			push(cl, uint32_t(k));
			rd->compute_list_dispatch(cl, (g.points + 63) / 64, 1, 1);
		}
		if (items[k].state->cast_shadow) {
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, g.pinfo));
			us.push_back(buf(2, g.world_pts));
			us.push_back(make_u(RD::UNIFORM_TYPE_IMAGE, 3, g.shadow_pts));
			dispatch(cl, PASS_SHADOW, us, 0, 0);
			push(cl, uint32_t(k), g.points);
			rd->compute_list_dispatch(cl, (g.points + 63) / 64, 1, 1);
		}
	}
	rd->compute_list_end();
	for (const Item &it : items) {
		if (it.sun_rays) {
			it.gi->trace_visibility(it.g->vis_rays, it.g->points);
		}
		if (it.gi) {
			it.gi->trace_radiance(it.g->probe_rays, PROBES * PROBE_RAYS);
		}
	}
	frame_counter++;
	cl = rd->compute_list_begin();
	for (size_t k = 0; k < items.size(); k++) {
		GPUHair &g = *items[k].g;
		if (items[k].gi) {
			TypedArray<RDUniform> us;
			us.push_back(buf(0, g.probe_rays));
			us.push_back(buf(1, g.probe_sh));
			dispatch(cl, PASS_PROBE_SH, us, 0, 0);
			push(cl, uint32_t(k), g.probes_valid ? 0u : 1u);
			rd->compute_list_dispatch(cl, PROBES, 1, 1);
			rd->compute_list_add_barrier(cl);
		}
		g.probes_valid = items[k].gi != nullptr;
		TypedArray<RDUniform> us;
		us.push_back(buf(0, params_buf));
		us.push_back(buf(1, frame_buf));
		us.push_back(buf(2, g.pinfo));
		us.push_back(buf(3, g.world_pts));
		us.push_back(buf(4, g.density));
		us.push_back(buf(5, g.lit));
		us.push_back(buf(6, g.vis_rays));
		us.push_back(buf(7, g.probe_sh));
		dispatch(cl, PASS_LIGHT, us, 0, 0);
		push(cl, uint32_t(k));
		rd->compute_list_dispatch(cl, (g.points + 63) / 64, 1, 1);
	}
	rd->compute_list_end();
	rd->capture_timestamp("goghot_hair_prep");
	cl = rd->compute_list_begin();
	for (size_t k = 0; k < items.size(); k++) {
		GPUHair &g = *items[k].g;
		{
			TypedArray<RDUniform> us;
			us.push_back(buf(0, params_buf));
			us.push_back(buf(1, frame_buf));
			us.push_back(buf(2, g.seg_point));
			us.push_back(buf(3, g.world_pts));
			us.push_back(buf(4, g.lit));
			us.push_back(buf(5, segs_buf));
			us.push_back(buf(6, tile_count));
			us.push_back(buf(7, g.pinfo));
			us.push_back(buf(8, g.world_prev));
			dispatch(cl, PASS_PREP, us, 0, 0);
			push(cl, uint32_t(k), g.has_prev ? 1u : 0u);
			rd->compute_list_dispatch(cl, (g.segments + 63) / 64, 1, 1);
		}
	}
	rd->compute_list_end();
	rd->capture_timestamp("goghot_hair_bin");
	cl = rd->compute_list_begin();
	{
		TypedArray<RDUniform> us;
		us.push_back(buf(0, frame_buf));
		us.push_back(buf(1, tile_count));
		us.push_back(buf(2, tile_offset));
		us.push_back(buf(3, tile_cursor));
		dispatch(cl, PASS_SCAN, us, 0, 0);
		rd->compute_list_dispatch(cl, 1, 1, 1);
		rd->compute_list_add_barrier(cl);
	}
	{
		TypedArray<RDUniform> us;
		us.push_back(buf(0, frame_buf));
		us.push_back(buf(1, segs_buf));
		us.push_back(buf(2, tile_cursor));
		us.push_back(buf(3, entries));
		dispatch(cl, PASS_BIN, us, 0, 0);
		rd->compute_list_dispatch(cl, (total_segs + 63) / 64, 1, 1);
	}
	rd->compute_list_end();
	rd->capture_timestamp("goghot_hair_raster");
	cl = rd->compute_list_begin();
	{
		TypedArray<RDUniform> us;
		us.push_back(buf(0, frame_buf));
		us.push_back(buf(1, segs_buf));
		us.push_back(buf(2, tile_count));
		us.push_back(buf(3, tile_offset));
		us.push_back(buf(4, entries));
		us.push_back(make_u(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 5, nearest_sampler, depth));
		us.push_back(make_u(RD::UNIFORM_TYPE_IMAGE, 6, msaa ? hair_color : color));
		us.push_back(make_u(RD::UNIFORM_TYPE_IMAGE, 7, hair_depth));
		us.push_back(make_u(RD::UNIFORM_TYPE_IMAGE, 8, !has_velocity ? dummy_velocity : msaa ? hair_velocity : rb->get_velocity_layer(0)));
		dispatch(cl, PASS_RASTER, us, 0, 0);
		rd->compute_list_dispatch(cl, uint32_t(tiles.x), uint32_t(tiles.y), 1);
	}
	rd->compute_list_end();
	{
		TypedArray<RID> atts;
		TypedArray<RDUniform> us;
		us.push_back(make_u(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, nearest_sampler, hair_depth));
		if (msaa) {
			TypedArray<RID> catts;
			catts.push_back(rb->get_color_layer(0, true));
			TypedArray<RDUniform> cus;
			cus.push_back(make_u(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, nearest_sampler, hair_color));
			_draw(DRAW_COMPOSITE, catts, cus);
			if (has_velocity) {
				atts.push_back(rb->get_velocity_layer(0, true));
				us.push_back(make_u(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, nearest_sampler, hair_velocity));
			}
		}
		atts.push_back(rb->get_depth_layer(0, msaa));
		_draw(atts.size() > 1 ? DRAW_DEPTH_VELOCITY : DRAW_DEPTH, atts, us);
	}
	rd->capture_timestamp("goghot_hair_end");
	// Positions of this frame become the previous ones (motion vectors of the next frame).
	for (const Item &it : items) {
		rd->buffer_copy(it.g->world_pts, it.g->world_prev, 0, 0, it.g->points * 16);
		it.g->has_prev = true;
	}
}

void GoghotHairEffect::_ensure_targets(const Vector2i &p_size, bool p_msaa) {
	auto make = [&](RID &r_tex, RD::DataFormat p_format) {
		if (r_tex.is_valid()) {
			rd->free_rid(r_tex);
		}
		Ref<RDTextureFormat> tf;
		tf.instantiate();
		tf->set_format(p_format);
		tf->set_width(p_size.x);
		tf->set_height(p_size.y);
		tf->set_usage_bits(RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT);
		Ref<RDTextureView> tv;
		tv.instantiate();
		r_tex = rd->texture_create(tf, tv);
	};
	if (!hair_depth.is_valid() || hair_depth_size != p_size) {
		make(hair_depth, RD::DATA_FORMAT_R32_SFLOAT);
		for (RID *r : { &hair_color, &hair_velocity }) {
			if (r->is_valid()) {
				rd->free_rid(*r);
			}
			*r = RID();
		}
		hair_depth_size = p_size;
	}
	if (p_msaa && !hair_color.is_valid()) {
		make(hair_color, RD::DATA_FORMAT_R16G16B16A16_SFLOAT);
		make(hair_velocity, RD::DATA_FORMAT_R16G16_SFLOAT);
	}
}

void GoghotHairEffect::_draw(Draw p_draw, const TypedArray<RID> &p_attachments, const TypedArray<RDUniform> &p_uniforms) {
	uint64_t key = 0xcbf29ce484222325ull;
	for (int i = 0; i < p_attachments.size(); i++) {
		key = (key ^ RID(p_attachments[i]).get_id()) * 0x100000001b3ull;
	}
	RID &fb = draw_framebuffers[key];
	if (!fb.is_valid() || !rd->framebuffer_is_valid(fb)) {
		fb = rd->framebuffer_create(p_attachments);
		if (!fb.is_valid()) {
			return;
		}
	}
	const int64_t fb_format = rd->framebuffer_get_format(fb);
	RID &pipe = draw_pipelines[uint64_t(fb_format) * DRAW_MAX + p_draw];
	if (!pipe.is_valid()) {
		Ref<RDTextureFormat> first = rd->texture_get_format(p_attachments[0]);
		Ref<RDPipelineRasterizationState> raster;
		raster.instantiate();
		Ref<RDPipelineMultisampleState> ms;
		ms.instantiate();
		ms->set_sample_count(first.is_valid() ? first->get_samples() : RD::TEXTURE_SAMPLES_1);
		Ref<RDPipelineDepthStencilState> ds;
		ds.instantiate();
		Ref<RDPipelineColorBlendState> blend;
		blend.instantiate();
		if (p_draw == DRAW_COMPOSITE) {
			// Premultiplied hair over the scene: src * 1 + dst * transmittance, scene alpha kept.
			Ref<RDPipelineColorBlendStateAttachment> a;
			a.instantiate();
			a->set_enable_blend(true);
			a->set_src_color_blend_factor(RD::BLEND_FACTOR_ONE);
			a->set_dst_color_blend_factor(RD::BLEND_FACTOR_SRC_ALPHA);
			a->set_color_blend_op(RD::BLEND_OP_ADD);
			a->set_src_alpha_blend_factor(RD::BLEND_FACTOR_ZERO);
			a->set_dst_alpha_blend_factor(RD::BLEND_FACTOR_ONE);
			a->set_alpha_blend_op(RD::BLEND_OP_ADD);
			TypedArray<RDPipelineColorBlendStateAttachment> as;
			as.push_back(a);
			blend->set_attachments(as);
		} else {
			ds->set_enable_depth_test(true);
			ds->set_enable_depth_write(true);
			ds->set_depth_compare_operator(RD::COMPARE_OP_GREATER_OR_EQUAL); // reverse Z: keep the nearer one
			if (p_draw == DRAW_DEPTH_VELOCITY) {
				Ref<RDPipelineColorBlendStateAttachment> a;
				a.instantiate();
				TypedArray<RDPipelineColorBlendStateAttachment> as;
				as.push_back(a);
				blend->set_attachments(as);
			}
		}
		pipe = rd->render_pipeline_create(draw_shaders[p_draw], fb_format, -1, RD::RENDER_PRIMITIVE_TRIANGLES, raster, ms, ds, blend);
		if (!pipe.is_valid()) {
			return;
		}
	}
	const int64_t dl = rd->draw_list_begin(fb);
	rd->draw_list_bind_render_pipeline(dl, pipe);
	rd->draw_list_bind_uniform_set(dl, UniformSetCacheRD::get_cache(draw_shaders[p_draw], 0, p_uniforms), 0);
	rd->draw_list_draw(dl, false, 1, 3);
	rd->draw_list_end();
}

void GoghotHairEffect::_notification(int p_what) {
	if (p_what == NOTIFICATION_PREDELETE) {
		_free_resources();
	}
}

GoghotHairEffect::GoghotHairEffect() {
	set_effect_callback_type(EFFECT_CALLBACK_TYPE_POST_SKY);
	// Multisampled: the raster tests against the resolved depth, which the engine resolves after the opaque pass
	// only when an effect called there asks for it (the sky does not change depth).
	set_extra_callback_types(1 << EFFECT_CALLBACK_TYPE_POST_OPAQUE);
	set_access_resolved_depth(true);
	_create_resources();
}

GoghotHairEffect::~GoghotHairEffect() {
	_free_resources();
}

// --- GoghotHair ---

static float exposure_scale_of(Viewport *p_vp, bool &r_physical) {
	r_physical = bool(ProjectSettings::get_singleton()->get_setting("rendering/lights_and_shadows/use_physical_light_units", false));
	Ref<CameraAttributes> ca;
	if (Camera3D *cam = p_vp->get_camera_3d()) {
		ca = cam->get_attributes();
	}
	if (ca.is_null() && p_vp->find_world_3d().is_valid()) {
		ca = p_vp->find_world_3d()->get_camera_attributes();
	}
	float scale = 1.0f;
	if (ca.is_valid()) {
		scale = ca->get_exposure_multiplier();
		if (r_physical) {
			if (Ref<CameraAttributesPhysical> phys = ca; phys.is_valid()) {
				const float e = phys->get_aperture() * phys->get_aperture() * phys->get_shutter_speed() * (100.0f / phys->get_exposure_sensitivity());
				scale *= 1.0f / (e * 1.2f);
			} else {
				scale *= ca->get_exposure_sensitivity() / 3072007.0f;
			}
		}
	}
	return scale;
}

// The strongest omni / spot / area lights at the hair (Godot's light energy conventions, light_storage.cpp).
void GoghotHair::_collect_local_lights(HairFrameState &r_state, float p_exposure, bool p_physical) {
	const uint64_t now = Time::get_singleton()->get_ticks_usec();
	if (now >= local_light_search_usec) {
		local_light_search_usec = now + 500000;
		local_light_ids.clear();
		TypedArray<Node> lights = get_tree()->get_root()->find_children("*", "Light3D", true, false);
		for (int i = 0; i < lights.size(); i++) {
			Light3D *l = Object::cast_to<Light3D>(Object::cast_to<Node>(lights[i]));
			if (l && (Object::cast_to<OmniLight3D>(l) || Object::cast_to<SpotLight3D>(l) || Object::cast_to<AreaLight3D>(l))) {
				local_light_ids.push_back(ObjectID(l->get_instance_id()));
			}
		}
	}
	struct Cand {
		float score;
		float v[16];
	};
	std::vector<Cand> cands;
	const AABB box = r_state.world_aabb;
	for (const ObjectID &id : local_light_ids) {
		Light3D *l = Object::cast_to<Light3D>(ObjectDB::get_instance(uint64_t(id)));
		if (l == nullptr || !l->is_inside_tree() || !l->is_visible_in_tree() || l->is_editor_only()) {
			continue;
		}
		const Transform3D t = l->get_global_transform();
		const float range = MAX(l->get_param(Light3D::PARAM_RANGE), 0.001f);
		AreaLight3D *area = Object::cast_to<AreaLight3D>(l);
		SpotLight3D *spot = Object::cast_to<SpotLight3D>(l);
		Vector2 area_size = area ? area->get_area_size() : Vector2();
		// Nearest point of the hair bounds: out of range -> skipped.
		const Vector3 q = t.origin.clamp(box.position, box.get_end());
		const float dist = t.origin.distance_to(q);
		if (dist >= range + 0.5f * area_size.length()) {
			continue;
		}
		float e = l->get_param(Light3D::PARAM_ENERGY) * p_exposure;
		Color c = l->get_color().srgb_to_linear();
		if (p_physical) {
			e *= l->get_param(Light3D::PARAM_INTENSITY);
			e *= area ? 1.0f / (2.0f * float(Math_PI_CONST)) : spot ? 1.0f / float(Math_PI_CONST) : 1.0f / (4.0f * float(Math_PI_CONST));
			c *= l->get_correlated_color().srgb_to_linear();
		} else {
			e *= float(Math_PI_CONST);
		}
		if (area && !area->is_area_normalizing_energy()) {
			e *= area_size.x * area_size.y; // radiance * area: the intensity of the point light it becomes
		}
		if (e <= 0.0f) {
			continue; // negative (subtractive) lights are not supported
		}
		const float decay = l->get_param(Light3D::PARAM_ATTENUATION);
		const Vector3 dir = -t.basis.get_column(2).normalized(); // shining direction
		float nd = dist / range;
		nd = MAX(1.0f - nd * nd * nd * nd, 0.0f);
		Cand cd;
		cd.score = MAX(c.r, MAX(c.g, c.b)) * e * nd * nd * Math::pow(MAX(dist, 0.05f), -decay);
		const float type = area ? 2.0f : spot ? 1.0f : 0.0f;
		const float cos_angle = spot ? Math::cos(Math::deg_to_rad(float(l->get_param(Light3D::PARAM_SPOT_ANGLE)))) : 0.0f;
		const float v[16] = { t.origin.x, t.origin.y, t.origin.z, 1.0f / range, c.r * e, c.g * e, c.b * e, decay, dir.x, dir.y, dir.z, 0.0f,
			MIN(cos_angle, 0.9999f), spot ? float(l->get_param(Light3D::PARAM_SPOT_ATTENUATION)) : 0.0f, type, 0.0f };
		memcpy(cd.v, v, sizeof(v));
		cands.push_back(cd);
	}
	std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) { return a.score > b.score; });
	const int n = MIN(int(cands.size()), MAX_HAIR_LIGHTS);
	r_state.local_lights.resize(n * 16);
	for (int i = 0; i < n; i++) {
		memcpy(r_state.local_lights.ptrw() + i * 16, cands[i].v, sizeof(cands[i].v));
	}
}

void GoghotHair::_attach_effect() {
	Viewport *vp = get_viewport();
	if (vp == nullptr || Engine::get_singleton()->is_editor_hint()) {
		return;
	}
	Camera3D *cam = vp->get_camera_3d();
	if (cam == nullptr) {
		return;
	}
	Ref<Compositor> comp = cam->get_compositor();
	if (comp.is_null()) {
		// The camera's compositor replaces the WorldEnvironment's: use that one when there is one.
		TypedArray<Node> wes = get_tree()->get_root()->find_children("*", "WorldEnvironment", true, false);
		for (int i = 0; i < wes.size() && comp.is_null(); i++) {
			if (WorldEnvironment *we = Object::cast_to<WorldEnvironment>(Object::cast_to<Node>(wes[i]))) {
				comp = we->get_compositor();
			}
		}
		if (comp.is_null()) {
			comp.instantiate();
			cam->set_compositor(comp);
		}
	}
	Ref<GoghotHairEffect> fx = GoghotHairEffect::get_shared();
	TypedArray<CompositorEffect> effects = comp->get_compositor_effects();
	if (!effects.has(fx)) {
		effects.push_back(fx);
		comp->set_compositor_effects(effects);
	}
}

void GoghotHair::_publish() {
	HairFrameState s;
	s.node_id = get_instance_id();
	s.data = data;
	s.xform = get_global_transform();
	if (data.is_valid()) {
		s.world_aabb = s.xform.xform(data->get_aabb());
	}
	s.base_color = base_color.srgb_to_linear();
	s.roughness = roughness;
	s.width_scale = width_scale;
	s.fiber_opacity = fiber_opacity;
	s.shadow_density = shadow_density;
	s.ambient_occlusion = ambient_occlusion;
	s.debug_view = debug_view;
	s.children_per_strand = children_per_strand;
	s.lod_enabled = lod_enabled;
	s.lod_target_width = lod_target_width;
	s.lod_min_fraction = lod_min_fraction;
	s.cast_shadow = cast_shadow;
	MeshInstance3D *scalp = scalp_path.is_empty() ? nullptr : Object::cast_to<MeshInstance3D>(get_node_or_null(scalp_path));
	if (scalp && data.is_valid()) {
		if (!scalp_binding || bound_scalp_path != scalp_path || bound_data_id != ObjectID(data->get_instance_id()) || bound_data_version != data->get_version()) {
			_bind_scalp();
		}
	} else {
		scalp_binding.reset();
	}
	if (scalp && scalp_binding) {
		s.scalp = scalp_binding;
		s.scalp_instance = scalp->get_instance();
		s.scalp_xform = scalp->get_global_transform();
		Ref<ArrayMesh> am = scalp->get_mesh();
		s.scalp_deformed = (!scalp->get_skeleton_path().is_empty() && Object::cast_to<Skeleton3D>(scalp->get_node_or_null(scalp->get_skeleton_path()))) || (am.is_valid() && am->get_blend_shape_count() > 0);
		// The hair as a whole (bounds, child strand offsets) follows the scalp's dominant bone.
		Transform3D f;
		if (_follow_xform(scalp, f)) {
			s.xform = f * bind_follow.affine_inverse() * bind_hair_xform;
			s.world_aabb = s.xform.xform(data->get_aabb());
		}
	}

	if (simulation_enabled && data.is_valid()) {
		s.simulate = true;
		s.sim_frame = Engine::get_singleton()->get_process_frames();
		s.sim_dt = float(CLAMP(get_process_delta_time(), 0.0, 1.0 / 30.0));
		ProjectSettings *ps = ProjectSettings::get_singleton();
		s.gravity = Vector3(ps->get_setting("physics/3d/default_gravity_vector", Vector3(0, -1, 0))) * float(ps->get_setting("physics/3d/default_gravity", 9.8)) * simulation_gravity_scale;
		s.stiffness_global = simulation_global_stiffness;
		s.stiffness_local = simulation_local_stiffness;
		s.damping = simulation_damping;
		for (int i = 0; i < simulation_colliders.size() && s.colliders.size() < int64_t(MAX_COLLIDERS) * 8; i++) {
			CollisionShape3D *cs = Object::cast_to<CollisionShape3D>(get_node_or_null(simulation_colliders[i]));
			if (cs == nullptr || cs->is_disabled() || !cs->is_inside_tree()) {
				continue;
			}
			const Transform3D t = cs->get_global_transform();
			const float sc = MAX(t.basis.get_column(0).length(), MAX(t.basis.get_column(1).length(), t.basis.get_column(2).length()));
			Vector3 a, b;
			float r;
			if (Ref<SphereShape3D> sp = cs->get_shape(); sp.is_valid()) {
				a = b = t.origin;
				r = sp->get_radius() * sc;
			} else if (Ref<CapsuleShape3D> cp = cs->get_shape(); cp.is_valid()) {
				const float half = MAX(0.5f * cp->get_height() - cp->get_radius(), 0.0f);
				a = t.xform(Vector3(0, -half, 0));
				b = t.xform(Vector3(0, half, 0));
				r = cp->get_radius() * sc;
			} else {
				continue;
			}
			for (float v : { a.x, a.y, a.z, r, b.x, b.y, b.z, 0.0f }) {
				s.colliders.push_back(v);
			}
		}
		// The simulated strands swing out of their animated bounds.
		s.world_aabb = s.world_aabb.grow(0.15f * s.world_aabb.get_longest_axis_size());
	}

	Viewport *vp = get_viewport();
	bool physical = false;
	const float exposure = vp ? exposure_scale_of(vp, physical) : 1.0f;
	const uint64_t now = Time::get_singleton()->get_ticks_usec();
	DirectionalLight3D *light = light_id.is_valid() ? Object::cast_to<DirectionalLight3D>(ObjectDB::get_instance(uint64_t(light_id))) : nullptr;
	if ((light == nullptr || !light->is_inside_tree()) && now >= light_search_usec) {
		light_search_usec = now + 250000;
		light = nullptr;
		TypedArray<Node> lights = get_tree()->get_root()->find_children("*", "DirectionalLight3D", true, false);
		for (int i = 0; i < lights.size() && light == nullptr; i++) {
			DirectionalLight3D *dl = Object::cast_to<DirectionalLight3D>(Object::cast_to<Node>(lights[i]));
			if (dl && dl->is_visible_in_tree()) {
				light = dl;
			}
		}
		light_id = light ? ObjectID(light->get_instance_id()) : ObjectID();
	}
	if (light && light->is_visible_in_tree()) {
		s.has_sun = true;
		s.sun_dir = light->get_global_transform().basis.get_column(2).normalized(); // toward the light (it shines along -Z)
		float e = light->get_param(Light3D::PARAM_ENERGY) * exposure;
		Color c = light->get_color().srgb_to_linear();
		if (physical) {
			e *= light->get_param(Light3D::PARAM_INTENSITY) / float(Math_PI_CONST);
			c *= light->get_correlated_color().srgb_to_linear();
		}
		// Godot's directional light: radiance * n.l with this energy; our lobes are per steradian -> * PI.
		s.sun_color = c * (e * float(Math_PI_CONST));
	}
	_collect_local_lights(s, exposure, physical);
	// Ambient: Goghot GI's sky SH when GI runs, otherwise the Environment's ambient color.
	PotatoEaterGI *gi = gi_id.is_valid() ? Object::cast_to<PotatoEaterGI>(ObjectDB::get_instance(uint64_t(gi_id))) : nullptr;
	if (gi == nullptr && now >= gi_search_usec) {
		gi_search_usec = now + 250000;
		TypedArray<Node> gis = get_tree()->get_root()->find_children("*", "PotatoEaterGI", true, false);
		gi = gis.is_empty() ? nullptr : Object::cast_to<PotatoEaterGI>(Object::cast_to<Node>(gis[0]));
		gi_id = gi ? ObjectID(gi->get_instance_id()) : ObjectID();
	}
	s.gi_effect_id = (gi && gi->get_effect().is_valid()) ? uint64_t(gi->get_effect()->get_instance_id()) : 0;
	if (gi && gi->get_effect().is_valid() && gi->get_effect()->get_sky_sh().size() == 9) {
		s.sky_sh = gi->get_effect()->get_sky_sh();
		const float k = gi->get_effect()->get_sky_energy();
		for (int j = 0; j < 9; j++) {
			s.sky_sh.set(j, s.sky_sh[j] * k);
		}
	}
	if (s.sky_sh.is_empty() && vp && vp->find_world_3d().is_valid()) {
		Ref<Environment> env = vp->find_world_3d()->get_environment();
		if (Camera3D *cam = vp->get_camera_3d(); cam && cam->get_environment().is_valid()) {
			env = cam->get_environment();
		}
		if (env.is_valid()) {
			s.ambient = env->get_ambient_light_color().srgb_to_linear() * env->get_ambient_light_energy() * exposure;
		}
	}
	last_state = s;
	GoghotHairEffect::publish(s);
}

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5).
static Vector3 closest_on_triangle(const Vector3 &p, const Vector3 &a, const Vector3 &b, const Vector3 &c) {
	const Vector3 ab = b - a, ac = c - a, ap = p - a;
	const float d1 = ab.dot(ap), d2 = ac.dot(ap);
	if (d1 <= 0.0f && d2 <= 0.0f) {
		return a;
	}
	const Vector3 bp = p - b;
	const float d3 = ab.dot(bp), d4 = ac.dot(bp);
	if (d3 >= 0.0f && d4 <= d3) {
		return b;
	}
	const float vc = d1 * d4 - d3 * d2;
	if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
		return a + ab * (d1 / (d1 - d3));
	}
	const Vector3 cp = p - c;
	const float d5 = ab.dot(cp), d6 = ac.dot(cp);
	if (d6 >= 0.0f && d5 <= d6) {
		return c;
	}
	const float vb = d5 * d2 - d1 * d6;
	if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
		return a + ac * (d2 / (d2 - d6));
	}
	const float va = d3 * d6 - d5 * d4;
	if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
		return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
	}
	const float den = 1.0f / (va + vb + vc);
	return a + ab * (vb * den) + ac * (vc * den);
}

// Root triangle frame (must match hair_scalp.glsl): x along ab, z the face normal, origin the centroid.
static Transform3D triangle_frame(const Vector3 &a, const Vector3 &b, const Vector3 &c) {
	const Vector3 t = (b - a).normalized();
	const Vector3 n = (b - a).cross(c - a).normalized();
	return Transform3D(Basis(t, n.cross(t), n), (a + b + c) / 3.0f);
}

bool GoghotHair::_follow_xform(MeshInstance3D *p_mi, Transform3D &r_xform) const {
	if (follow_bind >= 0) {
		Ref<Skin> skin = p_mi->get_skin();
		Skeleton3D *skel = Object::cast_to<Skeleton3D>(p_mi->get_node_or_null(p_mi->get_skeleton_path()));
		if (skin.is_valid() && skel && follow_bind < skin->get_bind_count()) {
			int bone = skin->get_bind_bone(follow_bind);
			if (bone < 0) {
				bone = skel->find_bone(skin->get_bind_name(follow_bind));
			}
			if (bone >= 0 && bone < skel->get_bone_count()) {
				r_xform = skel->get_global_transform() * skel->get_bone_global_pose(bone) * skin->get_bind_pose(follow_bind);
				return true;
			}
		}
	}
	r_xform = p_mi->get_global_transform();
	return true;
}

bool GoghotHair::_bind_scalp() {
	scalp_binding.reset();
	MeshInstance3D *mi = scalp_path.is_empty() ? nullptr : Object::cast_to<MeshInstance3D>(get_node_or_null(scalp_path));
	Ref<Mesh> mesh = mi ? mi->get_mesh() : Ref<Mesh>();
	if (mesh.is_null() || data.is_null() || !data->is_valid()) {
		return false;
	}
	bound_scalp_path = scalp_path;
	bound_data_id = ObjectID(data->get_instance_id());
	bound_data_version = data->get_version();
	const Transform3D mx = mi->get_global_transform();
	const Transform3D hx = get_global_transform();
	const PackedVector3Array pts = data->get_points();
	const PackedInt32Array offs = data->get_strand_offsets();
	const PackedFloat32Array widths = data->get_widths();
	const int strands = data->get_strand_count();
	std::vector<Vector3> roots(strands);
	for (int s = 0; s < strands; s++) {
		roots[s] = hx.xform(pts[offs[s]]);
	}

	// Per surface: nearest triangle of every root (vertex grid -> nearest vertex -> its triangles).
	struct Result {
		std::vector<int> tri; // per root: first index of the triangle in `idx`
		double dist = 1e30;
		PackedVector3Array verts;
		PackedInt32Array idx;
		Array arrays;
	};
	Result best;
	int best_surface = -1;
	for (int si = 0; si < mesh->get_surface_count(); si++) {
		Ref<ArrayMesh> am = mesh;
		if (am.is_valid() && am->surface_get_primitive_type(si) != Mesh::PRIMITIVE_TRIANGLES) {
			continue;
		}
		Result r;
		r.arrays = mesh->surface_get_arrays(si);
		r.verts = r.arrays[Mesh::ARRAY_VERTEX];
		r.idx = r.arrays[Mesh::ARRAY_INDEX];
		const int nv = int(r.verts.size());
		if (nv < 3) {
			continue;
		}
		if (r.idx.is_empty()) {
			r.idx.resize(nv - nv % 3);
			for (int i = 0; i < int(r.idx.size()); i++) {
				r.idx.set(i, i);
			}
		}
		std::vector<Vector3> wv(nv);
		AABB box(mx.xform(r.verts[0]), Vector3());
		for (int i = 0; i < nv; i++) {
			wv[i] = mx.xform(r.verts[i]);
			box.expand_to(wv[i]);
		}
		std::vector<std::vector<int>> vtris(nv);
		for (int t = 0; t + 2 < int(r.idx.size()); t += 3) {
			const Vector3 &a = wv[r.idx[t]], &b = wv[r.idx[t + 1]], &c = wv[r.idx[t + 2]];
			if ((b - a).cross(c - a).length_squared() < 1e-16f) {
				continue; // degenerate: no frame
			}
			for (int j = 0; j < 3; j++) {
				vtris[r.idx[t + j]].push_back(t);
			}
		}
		const float cell = MAX(box.get_longest_axis_size() / 64.0f, 1e-4f);
		auto cell_of = [&](const Vector3 &p) { return Vector3i(int(Math::floor((p.x - box.position.x) / cell)), int(Math::floor((p.y - box.position.y) / cell)), int(Math::floor((p.z - box.position.z) / cell))); };
		auto key = [](const Vector3i &c) { return (int64_t(c.x + 1048576) << 42) | (int64_t(c.y + 1048576) << 21) | int64_t(c.z + 1048576); };
		std::unordered_map<int64_t, std::vector<int>> grid;
		for (int i = 0; i < nv; i++) {
			if (!vtris[i].empty()) {
				grid[key(cell_of(wv[i]))].push_back(i);
			}
		}
		r.tri.assign(strands, -1);
		r.dist = 0.0;
		for (int s = 0; s < strands; s++) {
			const Vector3 p = roots[s];
			const Vector3i c0 = cell_of(p);
			int nearest = -1;
			float nd = 1e30f;
			for (int ring = 0; ring <= 64; ring++) {
				for (int x = -ring; x <= ring; x++) {
					for (int y = -ring; y <= ring; y++) {
						for (int z = -ring; z <= ring; z++) {
							if (MAX(Math::abs(x), MAX(Math::abs(y), Math::abs(z))) != ring) {
								continue;
							}
							auto it = grid.find(key(c0 + Vector3i(x, y, z)));
							if (it == grid.end()) {
								continue;
							}
							for (int v : it->second) {
								const float d = wv[v].distance_squared_to(p);
								if (d < nd) {
									nd = d;
									nearest = v;
								}
							}
						}
					}
				}
				if (nearest >= 0 && Math::sqrt(nd) <= float(ring) * cell) {
					break;
				}
			}
			if (nearest < 0) {
				r.dist = 1e30;
				break;
			}
			float td = 1e30f;
			for (int t : vtris[nearest]) {
				const float d = closest_on_triangle(p, wv[r.idx[t]], wv[r.idx[t + 1]], wv[r.idx[t + 2]]).distance_squared_to(p);
				if (d < td) {
					td = d;
					r.tri[s] = t;
				}
			}
			r.dist += Math::sqrt(td);
		}
		if (r.dist < best.dist) {
			best = r;
			best_surface = si;
		}
	}
	if (best_surface < 0) {
		return false;
	}

	std::shared_ptr<ScalpBinding> b = std::make_shared<ScalpBinding>();
	static uint64_t binding_serial = 0;
	b->version = ++binding_serial;
	b->surface = best_surface;
	b->rest_positions.resize(best.verts.size() * 3);
	for (int64_t i = 0; i < best.verts.size(); i++) {
		b->rest_positions.set(i * 3, best.verts[i].x);
		b->rest_positions.set(i * 3 + 1, best.verts[i].y);
		b->rest_positions.set(i * 3 + 2, best.verts[i].z);
	}
	b->strand_tris.resize(int64_t(strands) * 3);
	b->local.resize(pts.size() * 4);
	float *lp = b->local.ptrw();
	for (int s = 0; s < strands; s++) {
		const int t = best.tri[s];
		int vi[3];
		for (int j = 0; j < 3; j++) {
			vi[j] = best.idx[t + j];
			b->strand_tris.set(s * 3 + j, vi[j]);
		}
		const Transform3D inv = triangle_frame(mx.xform(best.verts[vi[0]]), mx.xform(best.verts[vi[1]]), mx.xform(best.verts[vi[2]])).affine_inverse();
		const int a = offs[s], e = offs[s + 1];
		for (int i = a; i < e; i++) {
			const Vector3 q = inv.xform(hx.xform(pts[i]));
			const float t01 = float(i - a) / float(e - 1 - a);
			lp[i * 4 + 0] = q.x;
			lp[i * 4 + 1] = q.y;
			lp[i * 4 + 2] = q.z;
			lp[i * 4 + 3] = widths.is_empty() ? Math::lerp(data->get_root_width(), data->get_tip_width(), t01) : widths[i];
		}
	}
	// Dominant bone of the root triangles (skin bind index), for the hair's bounds.
	follow_bind = -1;
	if (mi->get_skin().is_valid()) {
		const PackedInt32Array bones = best.arrays[Mesh::ARRAY_BONES];
		const PackedFloat32Array weights = best.arrays[Mesh::ARRAY_WEIGHTS];
		const int64_t per = best.verts.size() > 0 ? bones.size() / best.verts.size() : 0;
		if (per > 0 && weights.size() == bones.size()) {
			std::unordered_map<int, float> sum;
			for (int s = 0; s < strands; s++) {
				for (int j = 0; j < 3; j++) {
					const int v = b->strand_tris[s * 3 + j];
					for (int64_t k = 0; k < per; k++) {
						sum[bones[v * per + k]] += weights[v * per + k];
					}
				}
			}
			float bw = 0.0f;
			for (const auto &kv : sum) {
				if (kv.second > bw) {
					bw = kv.second;
					follow_bind = kv.first;
				}
			}
		}
	}
	_follow_xform(mi, bind_follow);
	bind_hair_xform = hx;
	scalp_binding = b;
	return true;
}

void GoghotHair::_free_shadow() {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (shadow_instance.is_valid()) {
		rs->free_rid(shadow_instance);
	}
	if (shadow_mesh.is_valid()) {
		rs->free_rid(shadow_mesh);
	}
	shadow_instance = RID();
	shadow_mesh = RID();
	shadow_texture.unref();
	shadow_serial = 0;
}

void GoghotHair::_update_shadow() {
	ShadowProxy proxy;
	if (!cast_shadow || Engine::get_singleton()->is_editor_hint() || !GoghotHairEffect::get_shadow_proxy(get_instance_id(), proxy) || !proxy.points.is_valid()) {
		_free_shadow();
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (shadow_material.is_null()) {
		Ref<Shader> sh;
		sh.instantiate();
		sh->set_code(HAIR_SHADOW_MESH_GLSL);
		shadow_material.instantiate();
		shadow_material->set_shader(sh);
	}
	if (proxy.serial != shadow_serial) {
		_free_shadow();
		// One quad per segment: UV = (first point, corner); positions come from the point texture.
		const int64_t ns = proxy.segments.size();
		PackedVector3Array verts;
		verts.resize(ns * 4);
		verts.fill(Vector3());
		PackedVector2Array uvs;
		uvs.resize(ns * 4);
		PackedInt32Array idx;
		idx.resize(ns * 6);
		Vector2 *uv = uvs.ptrw();
		int32_t *ix = idx.ptrw();
		const int32_t *seg = proxy.segments.ptr();
		for (int64_t k = 0; k < ns; k++) {
			for (int c = 0; c < 4; c++) {
				uv[k * 4 + c] = Vector2(float(seg[k]), float(c));
			}
			const int32_t b = int32_t(k * 4);
			const int32_t q[6] = { b, b + 1, b + 2, b + 2, b + 1, b + 3 };
			for (int j = 0; j < 6; j++) {
				ix[k * 6 + j] = q[j];
			}
		}
		Array arrays;
		arrays.resize(RenderingServer::ARRAY_MAX);
		arrays[RenderingServer::ARRAY_VERTEX] = verts;
		arrays[RenderingServer::ARRAY_TEX_UV] = uvs;
		arrays[RenderingServer::ARRAY_INDEX] = idx;
		shadow_mesh = rs->mesh_create();
		rs->mesh_add_surface_from_arrays(shadow_mesh, RenderingServer::PRIMITIVE_TRIANGLES, arrays);
		shadow_texture.instantiate();
		shadow_texture->set_texture_rd_rid(proxy.points);
		shadow_material->set_shader_parameter("points", shadow_texture);
		shadow_instance = rs->instance_create2(shadow_mesh, get_world_3d()->get_scenario());
		rs->instance_geometry_set_cast_shadows_setting(shadow_instance, RenderingServer::SHADOW_CASTING_SETTING_SHADOWS_ONLY);
		rs->instance_geometry_set_material_override(shadow_instance, shadow_material->get_rid());
		shadow_serial = proxy.serial;
	}
	shadow_material->set_shader_parameter("opacity", CLAMP(fiber_opacity, 0.0f, 1.0f));
	// The points are in world space; bounds from the strands (with room for simulation / LOD widening).
	rs->instance_set_transform(shadow_instance, Transform3D());
	rs->instance_set_custom_aabb(shadow_instance, last_state.world_aabb.grow(0.05f + last_state.world_aabb.get_longest_axis_size() * 0.1f));
}

Dictionary GoghotHair::get_debug_info() {
	Dictionary d;
	d["has_sun"] = last_state.has_sun;
	d["sun_dir"] = last_state.sun_dir;
	d["sun_color"] = last_state.sun_color;
	d["sky_sh"] = last_state.sky_sh;
	d["ambient"] = last_state.ambient;
	return d;
}

void GoghotHair::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE:
			set_process_internal(true);
			break;
		case NOTIFICATION_EXIT_TREE:
			GoghotHairEffect::remove(get_instance_id());
			_free_shadow();
			break;
		case NOTIFICATION_INTERNAL_PROCESS:
			if (is_visible_in_tree() && data.is_valid()) {
				_attach_effect();
				_publish();
				_update_shadow();
			} else {
				GoghotHairEffect::remove(get_instance_id());
				_free_shadow();
			}
			break;
	}
}

GoghotHair::GoghotHair() {}

void GoghotHair::_bind_methods() {
#define HAIR_PROP(m_type, m_name, m_hint, m_hint_str)                                            \
	ClassDB::bind_method(D_METHOD("set_" #m_name, "value"), &GoghotHair::set_##m_name);           \
	ClassDB::bind_method(D_METHOD("get_" #m_name), &GoghotHair::get_##m_name);                    \
	ADD_PROPERTY(PropertyInfo(m_type, #m_name, m_hint, m_hint_str), "set_" #m_name, "get_" #m_name);
	HAIR_PROP(Variant::OBJECT, data, PROPERTY_HINT_RESOURCE_TYPE, "GoghotHairData")
	HAIR_PROP(Variant::COLOR, base_color, PROPERTY_HINT_COLOR_NO_ALPHA, "")
	HAIR_PROP(Variant::FLOAT, roughness, PROPERTY_HINT_RANGE, "0.05,1,0.01")
	HAIR_PROP(Variant::FLOAT, width_scale, PROPERTY_HINT_RANGE, "0,10,0.01")
	HAIR_PROP(Variant::FLOAT, fiber_opacity, PROPERTY_HINT_RANGE, "0,1,0.01")
	HAIR_PROP(Variant::FLOAT, shadow_density, PROPERTY_HINT_RANGE, "0,4,0.01")
	HAIR_PROP(Variant::FLOAT, ambient_occlusion, PROPERTY_HINT_RANGE, "0,1,0.01")
	HAIR_PROP(Variant::INT, children_per_strand, PROPERTY_HINT_RANGE, "0,16,1")
	HAIR_PROP(Variant::BOOL, cast_shadow, PROPERTY_HINT_NONE, "")
	ADD_GROUP("Simulation", "simulation_");
	HAIR_PROP(Variant::BOOL, simulation_enabled, PROPERTY_HINT_NONE, "")
	HAIR_PROP(Variant::FLOAT, simulation_global_stiffness, PROPERTY_HINT_RANGE, "0,1,0.001")
	HAIR_PROP(Variant::FLOAT, simulation_local_stiffness, PROPERTY_HINT_RANGE, "0,1,0.01")
	HAIR_PROP(Variant::FLOAT, simulation_damping, PROPERTY_HINT_RANGE, "0,1,0.01")
	HAIR_PROP(Variant::FLOAT, simulation_gravity_scale, PROPERTY_HINT_RANGE, "0,4,0.01")
	HAIR_PROP(Variant::ARRAY, simulation_colliders, PROPERTY_HINT_TYPE_STRING, String::num_int64(Variant::NODE_PATH) + "/" + String::num_int64(PROPERTY_HINT_NODE_PATH_VALID_TYPES) + ":CollisionShape3D")
	ADD_GROUP("", "");
	ClassDB::bind_method(D_METHOD("set_scalp", "value"), &GoghotHair::set_scalp);
	ClassDB::bind_method(D_METHOD("get_scalp"), &GoghotHair::get_scalp);
	ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "scalp", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "MeshInstance3D"), "set_scalp", "get_scalp");
	ClassDB::bind_method(D_METHOD("bind_to_scalp"), &GoghotHair::bind_to_scalp);
	ADD_GROUP("Distance LOD", "lod_");
	HAIR_PROP(Variant::BOOL, lod_enabled, PROPERTY_HINT_NONE, "")
	HAIR_PROP(Variant::FLOAT, lod_target_width, PROPERTY_HINT_RANGE, "0.05,4,0.01,suffix:px")
	HAIR_PROP(Variant::FLOAT, lod_min_fraction, PROPERTY_HINT_RANGE, "0.01,1,0.01")
	ADD_GROUP("", "");
	HAIR_PROP(Variant::INT, debug_view, PROPERTY_HINT_ENUM, "Off,Sun Transmittance,Sun Specular,Fibers To Sun")
	ClassDB::bind_method(D_METHOD("get_debug_info"), &GoghotHair::get_debug_info);
#undef HAIR_PROP
}

} // namespace goghot
