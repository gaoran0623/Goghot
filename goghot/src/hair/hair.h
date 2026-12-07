#pragma once

#include "hair_data.h"

#include <godot_cpp/classes/compositor_effect.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/texture2drd.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_color_array.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace goghot {

// Guide strand roots bound to a scalp mesh surface (rest pose), built by GoghotHair on the main thread.
struct ScalpBinding {
	uint64_t version = 0;
	int surface = 0;
	godot::PackedFloat32Array rest_positions; // scalp surface vertices (mesh space), 3 floats each
	godot::PackedInt32Array strand_tris; // 3 scalp vertices per guide strand (its root triangle)
	godot::PackedFloat32Array local; // 4 per guide point: position in its root triangle's frame, width
};

// What the render thread needs of one hair this frame (published by GoghotHair on the main thread).
struct HairFrameState {
	uint64_t node_id = 0;
	godot::Ref<GoghotHairData> data;
	godot::Transform3D xform; // with a scalp: follows the scalp's dominant bone
	godot::AABB world_aabb;
	std::shared_ptr<const ScalpBinding> scalp; // or null
	godot::RID scalp_instance; // RenderingServer instance of the scalp mesh
	godot::Transform3D scalp_xform; // scalp mesh space -> world
	bool scalp_deformed = false; // skinned / blend shapes: read Godot's deformed vertex buffer
	godot::Color base_color;
	float roughness = 0.35f;
	float width_scale = 1.0f;
	float fiber_opacity = 1.0f;
	float shadow_density = 0.6f;
	float ambient_occlusion = 1.0f;
	int debug_view = 0;
	int children_per_strand = 0;
	bool lod_enabled = true;
	float lod_target_width = 0.5f;
	float lod_min_fraction = 0.1f;
	bool cast_shadow = true;
	uint64_t gi_effect_id = 0; // GoghotScreenProbeGI: the scene's shadow on the hair (hardware ray tracing)
	bool has_sky = false;
	bool has_sun = false;
	godot::Vector3 sun_dir; // toward the light
	godot::Color sun_color; // scene light units
	// Local lights (omni / spot / area), the strongest at the hair: 16 floats each (hair_common.glsl lights).
	godot::PackedFloat32Array local_lights;
	godot::PackedColorArray sky_sh; // 9 coefficients or empty
	godot::Color ambient; // used when sky_sh is empty
	// Guide strand dynamics (hair_sim.glsl).
	bool simulate = false;
	uint64_t sim_frame = 0; // process frame: the simulation steps once per frame, whatever the viewports
	float sim_dt = 0.0f;
	godot::Vector3 gravity;
	float stiffness_global = 0.2f;
	float stiffness_local = 0.5f;
	float damping = 0.05f;
	godot::PackedFloat32Array colliders; // 8 floats each: a.xyz, radius, b.xyz, 0 (world; sphere: a = b)
};

// Shadow proxy of one hair: the point texture written every frame and the segments of the proxy mesh.
struct ShadowProxy {
	godot::RID points; // RD texture
	godot::PackedInt32Array segments; // first point of each segment
	uint64_t serial = 0; // changes when points / segments are recreated
};

// Strand hair renderer: compute software raster with analytic coverage and multi-layer alpha blending,
// composited over the opaque scene before transparent objects (POST_SKY). Renders every GoghotHair of the
// world; GoghotHair nodes add the shared instance to the active camera's compositor.
class GoghotHairEffect : public godot::CompositorEffect {
	GDCLASS(GoghotHairEffect, godot::CompositorEffect);

public:
	enum Pass {
		PASS_XFORM,
		PASS_INTERP,
		PASS_LIGHT,
		PASS_PREP,
		PASS_SCAN,
		PASS_BIN,
		PASS_RASTER,
		PASS_SHADOW,
		PASS_SUN_RAYS,
		PASS_PROBE_RAYS,
		PASS_PROBE_SH,
		PASS_SCALP,
		PASS_SIM,
		PASS_MAX,
	};
	enum Draw {
		DRAW_DEPTH,
		DRAW_DEPTH_VELOCITY,
		DRAW_COMPOSITE,
		DRAW_MAX,
	};

private:
	struct GPUHair {
		uint64_t version = 0;
		uint32_t points = 0, segments = 0, guide_points = 0, child_points = 0;
		float ref_width = 0.0f; // median fiber width (local)
		float kept = 1.0f; // distance LOD: fraction of strands drawn last frame
		godot::RID local_pts, pinfo, seg_point, world_pts, lit, density, guide_strands, children, child_of;
		godot::RID world_prev; // last frame's world_pts (motion vectors)
		godot::RID vis_rays; // sun shadow rays (VisRay per point, traced by Goghot GI)
		godot::RID probe_rays, probe_sh; // GI probes (hair_probe_*.glsl)
		bool probes_valid = false; // probe_sh holds history
		godot::RID strand_of, strand_tris, strand_frames, scalp_rest; // scalp binding
		uint32_t guide_strands_n = 0;
		int scalp_surface = -1; // >= 0: bound
		godot::RID sim_target, sim_prev, sim_colliders; // guide strand dynamics (positions: the guide part of world_pts)
		uint64_t sim_frame = UINT64_MAX; // last stepped process frame
		bool sim_valid = false; // sim_pos / sim_prev hold a state
		float sim_dt_prev = 0.0f;
		godot::RID shadow_pts; // shadow proxy: points texture (SHADOW_TEX_WIDTH wide)
		godot::PackedInt32Array shadow_segments; // first point of each segment
		bool has_prev = false;
	};

	godot::RenderingDevice *rd = nullptr;
	godot::RID shaders[PASS_MAX];
	godot::RID pipelines[PASS_MAX];
	godot::RID nearest_sampler;
	// Hair depth (R32F, NDC) and color (multisampled targets only: rgb, transmittance) / velocity, drawn into the
	// scene targets with full screen draws (depth formats and multisampled textures are not storage capable).
	godot::RID hair_depth, hair_color, hair_velocity, dummy_velocity;
	godot::Vector2i hair_depth_size;
	godot::RID draw_shaders[DRAW_MAX];
	std::unordered_map<uint64_t, godot::RID> draw_pipelines; // by framebuffer format and draw
	std::unordered_map<uint64_t, godot::RID> draw_framebuffers; // by attachments
	std::unordered_map<uint64_t, godot::Projection> prev_vp; // unjittered view_proj of the last frame, by render target
	void _draw(Draw p_draw, const godot::TypedArray<godot::RID> &p_attachments, const godot::TypedArray<godot::RDUniform> &p_uniforms);
	void _ensure_targets(const godot::Vector2i &p_size, bool p_msaa);
	godot::RID params_buf, frame_buf, segs_buf, tile_count, tile_offset, tile_cursor, entries;
	uint32_t params_cap = 0, segs_cap = 0, tiles_cap = 0, entries_cap = 0;
	std::unordered_map<uint64_t, GPUHair> gpu; // by GoghotHair node id
	bool ready = false;
	uint32_t frame_counter = 0;

	void _create_resources();
	void _free_resources();
	void _free_gpu_hair(GPUHair &p_h);
	bool _upload(GPUHair &p_h, const godot::Ref<GoghotHairData> &p_data, int p_children, const ScalpBinding *p_scalp);
	static uint64_t _version_key(const godot::Ref<GoghotHairData> &p_data, int p_children, const ScalpBinding *p_scalp) {
		return ((uint64_t(p_data->get_instance_id()) * 0x9E3779B97F4A7C15ull) ^ p_data->get_version()) + uint64_t(p_children) * 0xBF58476D1CE4E5B9ull + (p_scalp ? p_scalp->version * 0x94D049BB133111EBull : 0ull);
	}
	void _ensure(godot::RID &p_buf, uint32_t &p_cap, uint32_t p_need, uint32_t p_stride);

	static std::mutex states_mutex;
	static std::vector<HairFrameState> states;
	static std::unordered_map<uint64_t, ShadowProxy> shadow_proxies; // by node id
	struct Retired {
		godot::RID rid;
		int frames;
	};
	std::vector<Retired> retired; // shadow point textures a proxy material may still sample

protected:
	static void _bind_methods() {}
	void _notification(int p_what);

public:
	void _render_callback(int32_t p_effect_callback_type, godot::RenderData *p_render_data) override;

	static void publish(const HairFrameState &p_state);
	static bool get_shadow_proxy(uint64_t p_node_id, ShadowProxy &r_proxy);
	static void remove(uint64_t p_node_id);
	static godot::Ref<GoghotHairEffect> get_shared();
	static void free_shared();

	GoghotHairEffect();
	~GoghotHairEffect();
};

// Strand hair. Strands come from `data` (GoghotHairData: load_ghair, generate_test, or set in the editor)
// in this node's local space; attach the node to the head (e.g. under a BoneAttachment3D).
// Lighting: the first visible DirectionalLight3D of the scene and the sky ambient of Goghot GI (or the
// Environment's ambient color), self shadowing from the hair's own density.
class GoghotHair : public godot::Node3D {
	GDCLASS(GoghotHair, godot::Node3D);

	godot::Ref<GoghotHairData> data;
	godot::Color base_color = godot::Color(0.28f, 0.17f, 0.09f);
	float roughness = 0.35f;
	float width_scale = 1.0f;
	float fiber_opacity = 1.0f;
	float shadow_density = 0.6f;
	float ambient_occlusion = 1.0f;
	int debug_view = 0;
	int children_per_strand = 0; // child strands interpolated per guide strand (GPU)
	bool lod_enabled = true;
	float lod_target_width = 0.5f; // px: thinner fibers are traded for fewer, wider ones
	float lod_min_fraction = 0.1f;
	bool cast_shadow = true;
	godot::NodePath scalp_path;
	bool simulation_enabled = false;
	float simulation_global_stiffness = 0.2f;
	float simulation_local_stiffness = 0.5f;
	float simulation_damping = 0.05f;
	float simulation_gravity_scale = 1.0f;
	godot::TypedArray<godot::NodePath> simulation_colliders; // CollisionShape3D (sphere, capsule)

	// Scalp binding (built when the scalp or the data changes, or by bind_to_scalp()).
	std::shared_ptr<const ScalpBinding> scalp_binding;
	godot::NodePath bound_scalp_path;
	uint64_t bound_data_version = 0;
	godot::ObjectID bound_data_id;
	godot::Transform3D bind_hair_xform; // hair global transform at bind time
	godot::Transform3D bind_follow; // dominant bone (or scalp) world transform at bind time
	int follow_bind = -1; // skin bind index of the dominant bone, -1: the scalp node's transform
	bool _bind_scalp();
	bool _follow_xform(godot::MeshInstance3D *p_mi, godot::Transform3D &r_xform) const;

	// Shadow-only proxy mesh: the strands drawn into the engine's shadow maps (one frame behind the hair).
	godot::RID shadow_instance, shadow_mesh;
	godot::Ref<godot::ShaderMaterial> shadow_material;
	godot::Ref<godot::Texture2DRD> shadow_texture;
	uint64_t shadow_serial = 0;
	void _update_shadow();
	void _free_shadow();

	godot::ObjectID light_id;
	godot::ObjectID gi_id;
	uint64_t light_search_usec = 0;
	std::vector<godot::ObjectID> local_light_ids; // omni / spot / area lights of the scene (refreshed periodically)
	uint64_t local_light_search_usec = 0;
	void _collect_local_lights(HairFrameState &r_state, float p_exposure, bool p_physical);
	uint64_t gi_search_usec = 0;
	HairFrameState last_state;
	void _publish();
	void _attach_effect();

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	void set_data(const godot::Ref<GoghotHairData> &p_data) { data = p_data; }
	godot::Ref<GoghotHairData> get_data() const { return data; }
	void set_base_color(const godot::Color &p_c) { base_color = p_c; }
	godot::Color get_base_color() const { return base_color; }
	void set_roughness(float p_v) { roughness = p_v; }
	float get_roughness() const { return roughness; }
	void set_width_scale(float p_v) { width_scale = p_v; }
	float get_width_scale() const { return width_scale; }
	void set_fiber_opacity(float p_v) { fiber_opacity = p_v; }
	float get_fiber_opacity() const { return fiber_opacity; }
	void set_shadow_density(float p_v) { shadow_density = p_v; }
	float get_shadow_density() const { return shadow_density; }
	void set_ambient_occlusion(float p_v) { ambient_occlusion = p_v; }
	float get_ambient_occlusion() const { return ambient_occlusion; }
	void set_lod_enabled(bool p_v) { lod_enabled = p_v; }
	bool get_lod_enabled() const { return lod_enabled; }
	void set_lod_target_width(float p_v) { lod_target_width = p_v; }
	float get_lod_target_width() const { return lod_target_width; }
	void set_lod_min_fraction(float p_v) { lod_min_fraction = p_v; }
	float get_lod_min_fraction() const { return lod_min_fraction; }
	void set_scalp(const godot::NodePath &p_v) { scalp_path = p_v; }
	godot::NodePath get_scalp() const { return scalp_path; }
	bool bind_to_scalp() { return _bind_scalp(); }
	void set_simulation_enabled(bool p_v) { simulation_enabled = p_v; }
	bool get_simulation_enabled() const { return simulation_enabled; }
	void set_simulation_global_stiffness(float p_v) { simulation_global_stiffness = p_v; }
	float get_simulation_global_stiffness() const { return simulation_global_stiffness; }
	void set_simulation_local_stiffness(float p_v) { simulation_local_stiffness = p_v; }
	float get_simulation_local_stiffness() const { return simulation_local_stiffness; }
	void set_simulation_damping(float p_v) { simulation_damping = p_v; }
	float get_simulation_damping() const { return simulation_damping; }
	void set_simulation_gravity_scale(float p_v) { simulation_gravity_scale = p_v; }
	float get_simulation_gravity_scale() const { return simulation_gravity_scale; }
	void set_simulation_colliders(const godot::TypedArray<godot::NodePath> &p_v) { simulation_colliders = p_v; }
	godot::TypedArray<godot::NodePath> get_simulation_colliders() const { return simulation_colliders; }
	void set_cast_shadow(bool p_v) { cast_shadow = p_v; }
	bool get_cast_shadow() const { return cast_shadow; }
	void set_children_per_strand(int p_v) { children_per_strand = p_v; }
	int get_children_per_strand() const { return children_per_strand; }
	void set_debug_view(int p_v) { debug_view = p_v; }
	int get_debug_view() const { return debug_view; }
	godot::Dictionary get_debug_info();

	GoghotHair();
};

} // namespace goghot
