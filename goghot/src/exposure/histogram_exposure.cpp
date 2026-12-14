#include "histogram_exposure.h"

#include <godot_cpp/classes/rd_shader_source.hpp>
#include <godot_cpp/classes/rd_shader_spirv.hpp>
#include <godot_cpp/classes/rd_uniform.hpp>
#include <godot_cpp/classes/render_data.hpp>
#include <godot_cpp/classes/render_scene_buffers_rd.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/uniform_set_cache_rd.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include "exposure/exposure_apply.glsl.gen.h"
#include "exposure/exposure_common.glsl.gen.h"
#include "exposure/exposure_grid.glsl.gen.h"
#include "exposure/exposure_grid_blur.glsl.gen.h"
#include "exposure/exposure_histogram.glsl.gen.h"
#include "exposure/exposure_reduce.glsl.gen.h"

using namespace godot;

namespace goghot {

enum { PASS_HIST, PASS_REDUCE, PASS_APPLY, PASS_GRID, PASS_GRID_BLUR, PASS_COUNT };

static Ref<RDUniform> make_uniform(RenderingDevice::UniformType p_type, int p_binding, const RID &p_rid) {
	Ref<RDUniform> u;
	u.instantiate();
	u->set_uniform_type(p_type);
	u->set_binding(p_binding);
	u->add_id(p_rid);
	return u;
}

void GoghotHistogramExposure::_create_resources() {
	rd = RenderingServer::get_singleton()->get_rendering_device();
	if (rd == nullptr) {
		return; // Compatibility renderer: effect does nothing.
	}
	const char *bodies[PASS_COUNT] = { EXPOSURE_HISTOGRAM_GLSL, EXPOSURE_REDUCE_GLSL, EXPOSURE_APPLY_GLSL, EXPOSURE_GRID_GLSL, EXPOSURE_GRID_BLUR_GLSL };
	for (int i = 0; i < PASS_COUNT; i++) {
		Ref<RDShaderSource> src;
		src.instantiate();
		src->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, String(EXPOSURE_COMMON_GLSL) + String(bodies[i]));
		Ref<RDShaderSPIRV> spirv = rd->shader_compile_spirv_from_source(src);
		String err = spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE);
		if (!err.is_empty()) {
			UtilityFunctions::push_error("Goghot GoghotHistogramExposure shader ", i, ": ", err);
			return;
		}
		shaders[i] = rd->shader_create_from_spirv(spirv);
		pipelines[i] = rd->compute_pipeline_create(shaders[i]);
	}
	hist_buffer = rd->storage_buffer_create(BINS * 4);
	le_grid_size = Vector2i();
	_ensure_local_exposure(Vector2i(1, 1));
	ready = true;
}

GoghotHistogramExposure::ViewState &GoghotHistogramExposure::_view_state(uint64_t p_id) {
	auto it = views.find(p_id);
	if (it != views.end()) {
		return it->second;
	}
	ViewState &v = views[p_id];
	PackedFloat32Array state;
	state.resize(4);
	state.fill(0.0f);
	v.buffer = rd->storage_buffer_create(16, state.to_byte_array());
	return v;
}

void GoghotHistogramExposure::_ensure_local_exposure(const Vector2i &p_size) {
	// Grow only: views of different sizes share the grid (their passes run one after another).
	const Vector2i need = (p_size + Vector2i(LE_TILE - 1, LE_TILE - 1)) / LE_TILE;
	const Vector2i gs = Vector2i(MAX(need.x, le_grid_size.x), MAX(need.y, le_grid_size.y));
	if (gs == le_grid_size && le_buffers[0].is_valid()) {
		return;
	}
	for (RID &b : le_buffers) {
		if (b.is_valid()) {
			rd->free_rid(b);
		}
		b = RID();
	}
	le_grid_size = gs;
	const int64_t cells = int64_t(gs.x) * gs.y;
	le_buffers[0] = rd->storage_buffer_create(cells * LE_SLICES * 8);
	le_buffers[1] = rd->storage_buffer_create(cells * LE_SLICES * 8);
	le_buffers[2] = rd->storage_buffer_create(cells * 8);
	le_buffers[3] = rd->storage_buffer_create(cells * 4);
}

void GoghotHistogramExposure::_free_resources() {
	if (rd == nullptr) {
		return;
	}
	for (int i = 0; i < PASS_COUNT; i++) {
		if (shaders[i].is_valid()) {
			rd->free_rid(shaders[i]); // Also frees the dependent pipeline.
		}
		shaders[i] = RID();
		pipelines[i] = RID();
	}
	for (auto &kv : views) {
		if (kv.second.buffer.is_valid()) {
			rd->free_rid(kv.second.buffer);
		}
	}
	views.clear();
	for (RID *b : { &hist_buffer, &le_buffers[0], &le_buffers[1], &le_buffers[2], &le_buffers[3] }) {
		if (b->is_valid()) {
			rd->free_rid(*b);
		}
		*b = RID();
	}
	ready = false;
	rd = nullptr;
}

PackedByteArray GoghotHistogramExposure::_push_constants(const Vector2i &p_size, float p_dt, bool p_snap) const {
	// Layout must match Params in exposure_common.glsl (112 bytes).
	struct {
		int32_t size[2];
		float min_log2, max_log2, low_pct, high_pct, key, comp_ev, min_ev, max_ev;
		float speed_up, speed_down, dt, center_weight, center_sigma, snap;
		int32_t stride;
		float adaptation;
		float exposure_norm, eye_adaptation, chiaro_start, chiaro_full, hl_low_pct, hl_high_pct, hl_key, le_highlight, le_shadow, le_blend;
	} pc = {
		{ p_size.x, p_size.y },
		MIN_LOG2, MAX_LOG2, low_percentile, high_percentile, key, compensation_ev, min_ev, max_ev,
		speed_up, speed_down, p_dt, center_weight, center_sigma, p_snap ? 1.0f : 0.0f,
		METER_STRIDE, adaptation, exposure_normalization, eye_adaptation, chiaro_start, chiaro_full, hl_low_percentile, hl_high_percentile, hl_key, local_highlight_contrast, local_shadow_contrast, local_blurred_blend
	};
	static_assert(sizeof(pc) == 112, "push constant layout");
	PackedByteArray bytes;
	bytes.resize(sizeof(pc));
	memcpy(bytes.ptrw(), &pc, sizeof(pc));
	return bytes;
}

void GoghotHistogramExposure::_render_callback(int32_t p_effect_callback_type, RenderData *p_render_data) {
	if (p_effect_callback_type == EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT) {
		meter_pre_transparent = true; // the engine calls us there (extra_callback_types): meter before transparent objects
	}
	const bool meter_pass = p_effect_callback_type == (meter_pre_transparent ? EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT : EFFECT_CALLBACK_TYPE_POST_TRANSPARENT);
	const bool apply_pass = p_effect_callback_type == EFFECT_CALLBACK_TYPE_POST_TRANSPARENT;
	if ((!meter_pass && !apply_pass) || !ready || p_render_data == nullptr) {
		return;
	}
	RenderSceneBuffersRD *rb = Object::cast_to<RenderSceneBuffersRD>(p_render_data->get_render_scene_buffers().ptr());
	if (rb == nullptr) {
		return;
	}
	const Vector2i size = rb->get_internal_size();
	ViewState &view = _view_state(rb->get_instance_id());
	view.last_use = frame_counter;
	view.area = int64_t(size.x) * size.y;
	float dt = fixed_dt;
	if (meter_pass) {
		const uint64_t now = Time::get_singleton()->get_ticks_usec();
		if (dt <= 0.0f) {
			dt = view.last_usec > 0 ? CLAMP(float(now - view.last_usec) / 1e6f, 0.0f, 0.25f) : 0.0f;
		}
		view.last_usec = now;
	}
	// Editor: instant adaptation (it redraws only on changes, a smooth adaptation would stop halfway).
	const bool editor = Engine::get_singleton()->is_editor_hint();
	PackedByteArray pc = _push_constants(size, dt, snap || editor);
	if (meter_pass) {
		snap = false;
	}

	const bool local_exposure = local_highlight_contrast != 1.0f || local_shadow_contrast != 1.0f;
	if (apply_pass && local_exposure) {
		_ensure_local_exposure(size);
	}
	Ref<RDUniform> u_hist = make_uniform(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER, 1, hist_buffer);
	Ref<RDUniform> u_state = make_uniform(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER, 2, view.buffer);
	auto uset = [&](int p_pass, const RID &p_color) {
		TypedArray<RDUniform> us;
		if (p_color.is_valid()) {
			us.push_back(make_uniform(RenderingDevice::UNIFORM_TYPE_IMAGE, 0, p_color));
		}
		us.push_back(u_hist);
		us.push_back(u_state);
		for (int i = 0; i < 4; i++) {
			us.push_back(make_uniform(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER, 3 + i, le_buffers[i]));
		}
		return UniformSetCacheRD::get_cache(shaders[p_pass], 0, us);
	};

	const Vector2i msize = (size + Vector2i(METER_STRIDE - 1, METER_STRIDE - 1)) / METER_STRIDE;
	rd->capture_timestamp(meter_pass ? "goghot_exposure_meter" : "goghot_exposure_apply");
	const int64_t cl = rd->compute_list_begin();

	if (meter_pass) {
		// Meter view 0 only; apply the same exposure to all views.
		rd->compute_list_bind_compute_pipeline(cl, pipelines[PASS_HIST]);
		rd->compute_list_bind_uniform_set(cl, uset(PASS_HIST, rb->get_color_layer(0)), 0);
		rd->compute_list_set_push_constant(cl, pc, pc.size());
		rd->compute_list_dispatch(cl, (msize.x + 15) / 16, (msize.y + 15) / 16, 1);
		rd->compute_list_add_barrier(cl);

		rd->compute_list_bind_compute_pipeline(cl, pipelines[PASS_REDUCE]);
		rd->compute_list_bind_uniform_set(cl, uset(PASS_REDUCE, RID()), 0);
		rd->compute_list_set_push_constant(cl, pc, pc.size());
		rd->compute_list_dispatch(cl, 1, 1, 1);
		if (apply_pass) {
			rd->compute_list_add_barrier(cl);
		}
	}

	if (apply_pass) {
		for (uint32_t view = 0; view < rb->get_view_count(); view++) {
			const RID color = rb->get_color_layer(view);
			if (local_exposure) {
				if (view > 0) {
					rd->compute_list_add_barrier(cl);
				}
				rd->compute_list_bind_compute_pipeline(cl, pipelines[PASS_GRID]);
				rd->compute_list_bind_uniform_set(cl, uset(PASS_GRID, color), 0);
				rd->compute_list_set_push_constant(cl, pc, pc.size());
				rd->compute_list_dispatch(cl, (le_grid_size.x + 7) / 8, (le_grid_size.y + 7) / 8, 1);
				rd->compute_list_add_barrier(cl);
				rd->compute_list_bind_compute_pipeline(cl, pipelines[PASS_GRID_BLUR]);
				rd->compute_list_bind_uniform_set(cl, uset(PASS_GRID_BLUR, RID()), 0);
				rd->compute_list_set_push_constant(cl, pc, pc.size());
				rd->compute_list_dispatch(cl, (le_grid_size.x + 3) / 4, (le_grid_size.y + 3) / 4, LE_SLICES / 4);
				rd->compute_list_add_barrier(cl);
			}
			rd->compute_list_bind_compute_pipeline(cl, pipelines[PASS_APPLY]);
			rd->compute_list_bind_uniform_set(cl, uset(PASS_APPLY, color), 0);
			rd->compute_list_set_push_constant(cl, pc, pc.size());
			rd->compute_list_dispatch(cl, (size.x + 7) / 8, (size.y + 7) / 8, 1);
		}
	}
	rd->compute_list_end();
	rd->capture_timestamp("goghot_exposure_end");

	if (apply_pass) {
		frame_counter++;
		// Drop views not drawn for a while; read back the largest view still drawn.
		RID largest;
		int64_t largest_area = -1;
		for (auto it = views.begin(); it != views.end();) {
			if (frame_counter - it->second.last_use > 600u) {
				rd->free_rid(it->second.buffer);
				it = views.erase(it);
				continue;
			}
			if (frame_counter - it->second.last_use < 8u && it->second.area > largest_area) {
				largest_area = it->second.area;
				largest = it->second.buffer;
			}
			++it;
		}
		if ((frame_counter & 7u) == 0u && largest.is_valid() && !readback_pending.exchange(true)) {
			rd->buffer_get_data_async(largest, callable_mp(this, &GoghotHistogramExposure::_on_state_read), 0, 12);
		}
	}
}

void GoghotHistogramExposure::_on_state_read(const PackedByteArray &p_data) {
	if (p_data.size() >= 4) {
		current_ev.store(p_data.decode_float(0));
		if (p_data.size() >= 12) {
			current_nits.store(exposure_normalization > 0.0f ? p_data.decode_float(8) : 0.0f);
		}
	}
	readback_pending.store(false);
}

void GoghotHistogramExposure::_notification(int p_what) {
	if (p_what == NOTIFICATION_PREDELETE) {
		_free_resources();
	}
}

GoghotHistogramExposure::GoghotHistogramExposure() {
	set_effect_callback_type(EFFECT_CALLBACK_TYPE_POST_TRANSPARENT);
	// Also called before transparent objects (engine patch); an engine without the property ignores the set.
	const int pre = 1 << int(EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT);
	set("extra_callback_types", pre);
	set_access_resolved_color(true); // MSAA: meter the resolved opaque image before transparent objects
	_create_resources();
}

GoghotHistogramExposure::~GoghotHistogramExposure() {
	_free_resources();
}

void GoghotHistogramExposure::_bind_methods() {
#define GOGHOT_BIND(m_type, m_name, m_hint, m_hint_str)                                                   \
	ClassDB::bind_method(D_METHOD("set_" #m_name, "value"), &GoghotHistogramExposure::set_##m_name);           \
	ClassDB::bind_method(D_METHOD("get_" #m_name), &GoghotHistogramExposure::get_##m_name);                    \
	ADD_PROPERTY(PropertyInfo(m_type, #m_name, m_hint, m_hint_str), "set_" #m_name, "get_" #m_name);
	GOGHOT_BIND(Variant::FLOAT, low_percentile, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, high_percentile, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, key, PROPERTY_HINT_RANGE, "0.01,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, compensation_ev, PROPERTY_HINT_RANGE, "-8,8,0.1,suffix:EV")
	GOGHOT_BIND(Variant::FLOAT, adaptation, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, exposure_normalization, PROPERTY_HINT_NONE, "")
	GOGHOT_BIND(Variant::FLOAT, eye_adaptation, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, chiaro_start, PROPERTY_HINT_RANGE, "0.001,10,0.001,exp,suffix:cd/m²")
	GOGHOT_BIND(Variant::FLOAT, chiaro_full, PROPERTY_HINT_RANGE, "0.0001,10,0.0001,exp,suffix:cd/m²")
	GOGHOT_BIND(Variant::FLOAT, hl_low_percentile, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, hl_high_percentile, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, hl_key, PROPERTY_HINT_RANGE, "0.01,2,0.01")
	GOGHOT_BIND(Variant::FLOAT, min_ev, PROPERTY_HINT_RANGE, "-24,16,0.1,suffix:EV")
	GOGHOT_BIND(Variant::FLOAT, max_ev, PROPERTY_HINT_RANGE, "-16,16,0.1,suffix:EV")
	GOGHOT_BIND(Variant::FLOAT, speed_up, PROPERTY_HINT_RANGE, "0,20,0.1,suffix:1/s")
	GOGHOT_BIND(Variant::FLOAT, speed_down, PROPERTY_HINT_RANGE, "0,20,0.1,suffix:1/s")
	GOGHOT_BIND(Variant::FLOAT, center_weight, PROPERTY_HINT_RANGE, "0,10,0.1")
	GOGHOT_BIND(Variant::FLOAT, center_sigma, PROPERTY_HINT_RANGE, "0.05,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, fixed_dt, PROPERTY_HINT_NONE, "")
	GOGHOT_BIND(Variant::BOOL, snap, PROPERTY_HINT_NONE, "")
	GOGHOT_BIND(Variant::FLOAT, local_highlight_contrast, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, local_shadow_contrast, PROPERTY_HINT_RANGE, "0,1,0.01")
	GOGHOT_BIND(Variant::FLOAT, local_blurred_blend, PROPERTY_HINT_RANGE, "0,1,0.01")
#undef GOGHOT_BIND
	ClassDB::bind_method(D_METHOD("get_current_ev"), &GoghotHistogramExposure::get_current_ev);
	ClassDB::bind_method(D_METHOD("get_current_luminance"), &GoghotHistogramExposure::get_current_luminance);
}

} // namespace goghot
