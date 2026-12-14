#pragma once

#include <godot_cpp/classes/compositor_effect.hpp>
#include <godot_cpp/variant/packed_color_array.hpp>
#include <godot_cpp/classes/render_data.hpp>
#include <godot_cpp/classes/render_scene_buffers_rd.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/templates/hash_map.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/projection.hpp>
#include <godot_cpp/variant/transform3d.hpp>

#include "gi_scene.h"
#include "world_tracer.h"

#include <memory>
#include <mutex>

namespace goghot {

class GoghotGIColorCapture;

// Screen-space probe final gather: PRE_OPAQUE CompositorEffect with provides_indirect_light
// (engine patch 1). Writes irradiance / PI into rbgi/ambient.
//   HZB -> uniform probes (1 per spacing^2 tile) + adaptive probes on depth/normal discontinuities
//   -> screen trace (cosine rays, previous frame color at hits) -> world tracer for rays that left
//   the screen (tier A hardware RT + radiance cache; needs a GoghotGIScene feeding the scene, sky
//   otherwise) -> gather -> 3x3 bilateral probe filter -> per-pixel interpolation -> temporal.
// Needs a GoghotGIColorCapture (POST_SKY) in the same compositor to supply previous-frame color;
// create it with create_color_capture(). Single view, Forward+ only.
class GoghotScreenProbeGI : public godot::CompositorEffect {
	GDCLASS(GoghotScreenProbeGI, godot::CompositorEffect);
	friend class GoghotGIColorCapture;
	friend class GoghotGIDebug;

	enum Pass {
		PASS_HZB_COPY,
		PASS_HZB_DOWN,
		PASS_PROBE_PLACE,
		PASS_PROBE_ADAPTIVE,
		PASS_RAY_SAMPLE,
		PASS_TRACE,
		PASS_GATHER,
		PASS_FILTER,
		PASS_RESOLVE,
		PASS_TEMPORAL,
		PASS_FOG_ACCUMULATE,
		PASS_REFL_TRACE,
		PASS_REFL_RESOLVE,
		PASS_COPY,
		PASS_AO_PREP,
		PASS_AO_TEMPORAL,
		PASS_RESTIR_SELECT,
		PASS_RESTIR_RESOLVE,
		PASS_MAX
	};

	// Settings (scene independent defaults).
	int probe_spacing = 16; // default changed from the 32 px spec by the user (2026-11-19, phase 3 data)
	int rays_per_probe = 32;
	float thickness = 0.05f;
	float max_distance = 100.0f;
	float plane_threshold = 0.05f;
	float normal_power = 8.0f;
	int temporal_max_frames = 48;
	int max_steps = 64;
	float response_sigma = 4.0f; // per-channel max deviation; 3 triggers on noise in colored light
	int response_min_frames = 8;
	bool jitter_probes = false; // measured: jitter adds flicker and does not improve accuracy
	// Lighting importance sampling of probe rays from the previous frame's probe (gi_ray_sample.glsl).
	bool guide_rays = true;
	// The probe filter grows from 3x3 to 5x5 where the pixel history is shorter than this (0 = off).
	int filter_widen_frames = 8;
	// Directional probes: per-probe L1 SH, evaluated with each pixel's normal (gi_common.glsl).
	bool directional_probes = true;
	// Probe firefly spreading: radiance above this multiple of the 3x3 median is spread over 7x7 probes (0 = off).
	float firefly_ratio = 4.0f;
	// Probe radiance above this multiple of the 3x3 median is dropped (rare slivers of a very bright sky; 0 = off).
	float firefly_clamp = 128.0f;
	// Emissive light sampling (tier A): each probe also samples NEE_SAMPLES points on emissive triangles
	// (picked by power) with shadow rays, combined with the probe rays by multiple importance sampling.
	// Small bright emitters (bulbs, LED strips) then light the scene without blotches.
	static constexpr int NEE_SAMPLES = 8;
	bool emissive_sampling = true;
	// Probe level ReSTIR (tier A; goghot/docs/restir_gi_design.md): temporal reuse of probe ray samples.
	// restir_history caps a reservoir's history at this many frames' worth of candidates.
	bool restir = false;
	float restir_history = 20.0f;
	// ReSTIR spatial reuse (one neighbour reservoir per reservoir, visibility tested; a second ray launch).
	bool restir_spatial = false;
	// Short-range AO (tier A): strength (0 = off), ray length in probe spacings, history frames after which a
	// texel traces one frame in four, history cap. Off by default: measured 2026-11-22 against Cycles it
	// darkens contact areas the probes already darken (cornell_box FLIP 0.0547 -> 0.0621, indoor_window
	// 0.0538 -> 0.0562 at radius 0.5; sponza 0.0760 -> 0.0754). Making it pay needs the probe rays to leave
	// the near field to it (as Lumen does), which also drops near-field colour bleeding.
	float short_range_ao = 0.0f;
	float ao_radius = 0.5f;
	int ao_stable_frames = 16;
	int ao_max_frames = 64;
	godot::Color sky_color = godot::Color(0, 0, 0);
	float sky_energy = 1.0f;
	godot::PackedColorArray sky_sh;
	bool deformed_blas_cache = true; // see GIWorldTracer
	int deformed_triangle_budget = 250000; // 9 L2 SH coefficients of the sky radiance (linear, world), empty = uniform sky_color
	int debug_mode = 0;
	bool world_tracing = true;
	float cache_min_cell = 0.05f;
	float cache_cell_scale = 0.02f;
	int cache_max_frames = 1; // response (2026-11-19, 16 scenes): 1 follows light / scene changes fastest (dynamic ghost 0.108 -> 0.073 vs 4) at equal flicker; the cache is then a per-frame spatial average, multi-bounce still advances a bounce per frame
	int cache_mature_frames = 8;
	// GI volume (engine patch 3): feeds volumetric fog and the indirect light of transparent surfaces (the
	// screen GI buffers hold the GI of the opaque surface behind them). Half size = the fog length with
	// volumetric fog, else gi_volume_extent.
	bool fog_gi = true;
	int fog_resolution = 32;
	float gi_volume_extent = 32.0f;
	int fog_rays_per_voxel = 4;
	int fog_max_frames = 32;
	bool reflections = true;
	bool deformed_geometry = true; // trace skinned instances in their animated pose (engine patch 2)
	enum { TRACER_AUTO, TRACER_A, TRACER_B, TRACER_C };
	int tracer = TRACER_AUTO;
	int voxel_resolution = 128; // per cascade, 3 cascades x4 apart
	float voxel_size = 0.125f; // finest cascade
	int voxel_bounce_rays = 1; // measured: 4 doubles the cost for ~1% FLIP
	int voxel_cache_max_frames = 4; // tier B: one bounce ray per voxel face; phase 7: 4 better than 8 in 12 of 16 scenes
	int active_tier = TRACER_C;
	bool world_rays_ready = false; // tier A traced this frame (trace_visibility)
	float reflection_max_roughness = 0.7f;
	int reflection_min_frames = 8; // measured: 4 flickers (2.1% of pixels), 12 lags
	int reflection_max_frames = 32;

	// GPU state.
	godot::RenderingDevice *rd = nullptr;
	godot::RID shaders[PASS_MAX];
	godot::RID pipelines[PASS_MAX];
	godot::RID linear_sampler;
	godot::RID nearest_sampler;
	godot::RID velocity_dummy; // 1x1 zero motion vectors when the engine has none
	godot::RID frame_ubo;
	bool ready = false;

	godot::Vector2i size;
	int hzb_levels = 0;
	godot::RID hzb;
	godot::Vector<godot::RID> hzb_mips;
	godot::RID probes, counter, adaptive_map, rays, radiance, filtered;
	godot::RID ray_dirs, guide[2], guide_mapped; // see gi_ray_sample.glsl
	godot::RID ray_hits, reservoirs[2], res_spatial, vis_rays; // ReSTIR (gi_common.glsl)
	godot::RID sh, sh_filtered; // directional probes (SH_STRIDE vec4 per probe)
	godot::RID ao_rays, ao_hist[2]; // short-range AO (half resolution)
	godot::Vector2i ao_size;
	godot::RID resolved;
	godot::RID history[2], aux[2], moments[2];
	godot::RID refl_rays, refl_history[2];
	godot::Vector2i refl_size;
	godot::RID prev_color;
	// Fog GI volume (world aligned, follows the camera in whole voxels).
	godot::RID fog_rays, fog_volume, fog_history;
	int fog_res_alloc = 0;
	godot::Vector3i fog_center_cell;
	bool fog_has_history = false;
	godot::RID fog_env_bound;
	float fog_extent_bound = 0.0f;
	void _free_fog();
	godot::Vector2i probe_grid, adaptive_grid;
	int max_adaptive = 0;

	int frame = 0;
	int ping = 0;
	bool has_history = false;
	// The GI state (history, probes, sized buffers) belongs to one viewport: the largest 3D viewport rendering
	// this world. Others (light meters, minimaps, editor previews) get their GI buffers cleared, so they fall
	// back to the built-in ambient, instead of reallocating everything every time the size alternates.
	uint64_t primary_buffers = 0;
	int64_t primary_area = 0;
	uint64_t primary_seen_frame = 0;
	uint64_t secondary_viewports = 0; // callbacks skipped as secondary (stats)
	bool prev_color_valid = false;
	godot::Projection prev_proj;
	godot::Transform3D prev_cam;

	// World tracer (render thread) and the scene snapshot handed over from the main thread.
	GIWorldTracer world;
	std::mutex scene_mutex;
	std::shared_ptr<const GISceneSnapshot> pending_scene;
	std::shared_ptr<const GISceneSnapshot> scene;

	void _create_pipelines();
	void _free_all();
	void _free_sized();
	void _ensure_size(const godot::Vector2i &p_size);
	godot::RID _tex(godot::RenderingDevice::DataFormat p_format, const godot::Vector2i &p_size, int p_mips, uint32_t p_usage);
	void _dispatch(int64_t p_list, Pass p_pass, const godot::TypedArray<godot::RDUniform> &p_uniforms, uint32_t p_x, uint32_t p_y, uint32_t p_z = 1);
	void _capture_color(godot::RenderSceneBuffersRD *p_rb);
	void _render_debug(godot::RenderSceneBuffersRD *p_rb, int p_mode);
	godot::RID debug_shaders[3], debug_pipelines[3];

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	void set_environment_effect(bool p_enable) { environment_effect = p_enable; }
	bool is_environment_effect() const { return environment_effect; }
	// Whether this effect should render a view with environment p_env (see environment_effect).
	bool renders_environment(const godot::RID &p_env) const;
	void _render_callback(int32_t p_effect_callback_type, godot::RenderData *p_render_data) override;
	godot::Ref<GoghotGIColorCapture> create_color_capture();
	void set_scene_snapshot(std::shared_ptr<const GISceneSnapshot> p_scene); // any thread
	bool is_world_tracer_supported() const { return world.is_ready(); }
	// Visibility rays for other effects (strand hair) against this view's hardware ray tracing scene, on the
	// render thread after this effect ran (PRE_OPAQUE). p_vis_rays: VisRay entries (gi_common.glsl); d.w gets
	// the fraction of light passed. Returns false (nothing traced) when the view has no tier A world tracer.
	bool has_world_rays() const { return world_rays_ready; }
	bool trace_visibility(const godot::RID &p_vis_rays, uint32_t p_count);
	// Same for radiance rays (gi_rt_raygen.glsl radiance_ray): emission + direct + cached indirect at the hit, sky on a miss.
	bool trace_radiance(const godot::RID &p_rays, uint32_t p_count);
	void reset_history();

#define GOGHOT_PROP(m_type, m_name)            \
	void set_##m_name(m_type p_v) { m_name = p_v; } \
	m_type get_##m_name() const { return m_name; }
	GOGHOT_PROP(int, probe_spacing)
	GOGHOT_PROP(int, rays_per_probe)
	GOGHOT_PROP(float, thickness)
	GOGHOT_PROP(float, max_distance)
	GOGHOT_PROP(float, plane_threshold)
	GOGHOT_PROP(float, normal_power)
	GOGHOT_PROP(int, temporal_max_frames)
	GOGHOT_PROP(int, max_steps)
	GOGHOT_PROP(float, response_sigma)
	GOGHOT_PROP(int, response_min_frames)
	GOGHOT_PROP(bool, jitter_probes)
	GOGHOT_PROP(bool, guide_rays)
	GOGHOT_PROP(int, filter_widen_frames)
	GOGHOT_PROP(bool, directional_probes)
	GOGHOT_PROP(float, firefly_ratio)
	GOGHOT_PROP(float, firefly_clamp)
	GOGHOT_PROP(bool, emissive_sampling)
	GOGHOT_PROP(bool, restir)
	GOGHOT_PROP(float, restir_history)
	GOGHOT_PROP(bool, restir_spatial)
	GOGHOT_PROP(float, short_range_ao)
	GOGHOT_PROP(float, ao_radius)
	GOGHOT_PROP(int, ao_stable_frames)
	GOGHOT_PROP(int, ao_max_frames)
	GOGHOT_PROP(godot::Color, sky_color)
	GOGHOT_PROP(float, sky_energy)
	GOGHOT_PROP(godot::PackedColorArray, sky_sh)
	GOGHOT_PROP(bool, deformed_blas_cache)
	GOGHOT_PROP(int, deformed_triangle_budget)
	GOGHOT_PROP(int, debug_mode)
	GOGHOT_PROP(bool, world_tracing)
	GOGHOT_PROP(float, cache_min_cell)
	GOGHOT_PROP(float, cache_cell_scale)
	GOGHOT_PROP(int, cache_max_frames)
	GOGHOT_PROP(int, cache_mature_frames)
	GOGHOT_PROP(bool, fog_gi)
	GOGHOT_PROP(int, fog_resolution)
	GOGHOT_PROP(float, gi_volume_extent)
	GOGHOT_PROP(int, fog_rays_per_voxel)
	GOGHOT_PROP(int, fog_max_frames)
	GOGHOT_PROP(bool, reflections)
	GOGHOT_PROP(bool, deformed_geometry)
	GOGHOT_PROP(int, tracer)
	GOGHOT_PROP(int, voxel_resolution)
	GOGHOT_PROP(float, voxel_size)
	GOGHOT_PROP(int, voxel_bounce_rays)
	GOGHOT_PROP(int, voxel_cache_max_frames)
	int get_active_tier() const { return active_tier; } // 1 = A, 2 = B, 3 = C
	godot::Dictionary get_stats() const;
	double render_cpu_ms = 0.0; // CPU time of the last render callback (render thread)
	// Registered with RenderingServer.goghot_gi_set_effects (engine patch 7) by the environment Goghot GI.
	// Effects that are not (a PotatoEaterGI node's, in a compositor) skip views whose environment enables Goghot
	// GI: that one renders them.
	bool environment_effect = false;
	// Phase timings of the last callback (ms): before update_scene, update_scene, recording the passes.
	double setup_ms = 0.0, record_ms = 0.0;
	uint64_t cb_begin_us = 0, cb_end_us = 0; // absolute ticks of the last primary callback (frame breakdown)
	void _render_gi(godot::RenderData *p_render_data); // world tracer statistics of the last frame (see GIWorldTracer::Stats)
	GOGHOT_PROP(float, reflection_max_roughness)
	GOGHOT_PROP(int, reflection_min_frames)
	GOGHOT_PROP(int, reflection_max_frames)
#undef GOGHOT_PROP

	GoghotScreenProbeGI();
	~GoghotScreenProbeGI();
};

// POST_SKY helper: stores the lit HDR color (no transparents, before exposure) for the next frame.
class GoghotGIColorCapture : public godot::CompositorEffect {
	GDCLASS(GoghotGIColorCapture, godot::CompositorEffect);

	godot::Ref<GoghotScreenProbeGI> gi;

protected:
	static void _bind_methods();

public:
	void set_gi(const godot::Ref<GoghotScreenProbeGI> &p_gi) { gi = p_gi; }
	godot::Ref<GoghotScreenProbeGI> get_gi() const { return gi; }
	void _render_callback(int32_t p_effect_callback_type, godot::RenderData *p_render_data) override;

	GoghotGIColorCapture();
};

} // namespace goghot
