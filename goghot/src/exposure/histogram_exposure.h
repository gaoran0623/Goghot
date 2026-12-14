#pragma once

#include <atomic>
#include <unordered_map>

#include <godot_cpp/classes/compositor_effect.hpp>
#include <godot_cpp/classes/render_data.hpp>
#include <godot_cpp/classes/rendering_device.hpp>

namespace goghot {

// Histogram auto exposure as a POST_TRANSPARENT CompositorEffect, GPU only (no readback, no frame latency):
// Like UE's eye adaptation, every view (viewport) adapts on its own (state per render buffers), and in the
// editor, which redraws only on changes, the exposure adapts instantly (UE: non-realtime viewports).
//   1. histogram of log2 luminance (one pixel per METER_STRIDE^2 block, center weighted, black ignored)
//   2. percentile-trimmed mean -> target EV, temporal adaptation, state kept on the GPU
//   3. scale the HDR color buffer in place, with local exposure (UE PostProcessLocalExposure): a bilateral
//      grid of log2 luminance gives each pixel a local base luminance; its contrast around middle grey is
//      scaled (shadows lifted, highlights lowered, like the eye adapting locally), detail is kept
// Defaults are scene independent on purpose (no per-scene tuning).
// Behaviour must match goghot/testbench/proto/histogram_exposure.gd (the bench checks they agree).
class GoghotHistogramExposure : public godot::CompositorEffect {
	GDCLASS(GoghotHistogramExposure, godot::CompositorEffect);

public:
	static constexpr int BINS = 128;
	static constexpr float MIN_LOG2 = -24.0f; // physical light units: dark interiors sit far below 2^-14 before exposure
	static constexpr float MAX_LOG2 = 8.0f;
	static constexpr int METER_STRIDE = 4;
	static constexpr int LE_TILE = 32; // must match exposure_common.glsl
	static constexpr int LE_SLICES = 16;

private:
	float low_percentile = 0.6f;
	float high_percentile = 0.95f;
	float key = 0.18f;
	float compensation_ev = 0.0f;
	// 1 = full adaptation; 0.75 = a scene 8 stops darker than daylight ends up 2 stops darker on screen.
	float adaptation = 1.0f;
	// Absolute luminance curves (exposure_reduce.glsl; need exposure_normalization: color = cd/m2 * it, set
	// every frame by PotatoEaterGI from the camera attributes with physical light units, 0 = unknown):
	// eye adaptation (dim scenes read darker, like the eye) and, in candle light and darker, chiaroscuro
	// (between chiaro_start and chiaro_full cd/m2 metering moves to the lit parts: the hl band lands at hl_key).
	float exposure_normalization = 0.0f;
	float eye_adaptation = 1.0f;
	float chiaro_start = 0.5f;
	float chiaro_full = 0.02f;
	float hl_low_percentile = 0.93f;
	float hl_high_percentile = 0.995f;
	float hl_key = 0.35f;
	float min_ev = -20.0f; // physical light units: torch-lit interiors need ~14 stops below daylight
	float max_ev = 12.0f;
	float speed_up = 1.5f;
	float speed_down = 3.0f;
	float center_weight = 3.0f;
	float center_sigma = 0.25f;
	float fixed_dt = 0.0f;
	bool snap = false;
	// Local exposure: 1 = off. Below 1 compresses the local base luminance toward middle grey. Shadows are
	// lifted more than UE's defaults (0.8 / 0.8 / 0.6) and the base leans on the bilateral grid, so dark
	// objects against a bright background (backlit figures) open up like they do for the eye.
	float local_highlight_contrast = 0.8f;
	float local_shadow_contrast = 0.5f;
	float local_blurred_blend = 0.3f; // base: 0 = bilateral grid (edge aware), 1 = wide blur

	godot::RenderingDevice *rd = nullptr;
	godot::RID shaders[5];
	godot::RID pipelines[5];
	godot::RID hist_buffer;
	struct ViewState {
		godot::RID buffer;
		uint64_t last_usec = 0;
		uint32_t last_use = 0;
		int64_t area = 0;
	};
	std::unordered_map<uint64_t, ViewState> views; // render thread only
	ViewState &_view_state(uint64_t p_id);
	godot::RID le_buffers[4]; // grid, blurred grid, tile means, blurred tile means
	godot::Vector2i le_grid_size;
	void _ensure_local_exposure(const godot::Vector2i &p_size);
	bool ready = false;
	// Meter before transparent objects (Label3D, particles, glass) are drawn, apply after them
	// (engine patch: CompositorEffect.extra_callback_types). Without the patch: meter and apply after them.
	bool meter_pre_transparent = false;
	// Read-only readout of the adapted EV (async GPU readback every few frames; for debugging and tests).
	std::atomic<float> current_ev{ 0.0f };
	std::atomic<float> current_nits{ 0.0f }; // metered absolute luminance (cd/m2), 0 when unknown
	std::atomic<bool> readback_pending{ false };
	uint32_t frame_counter = 0;
	void _on_state_read(const godot::PackedByteArray &p_data);

	void _create_resources();
	void _free_resources();
	godot::PackedByteArray _push_constants(const godot::Vector2i &p_size, float p_dt, bool p_snap) const;

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	void _render_callback(int32_t p_effect_callback_type, godot::RenderData *p_render_data) override;

#define GOGHOT_PROP(m_type, m_name)            \
	void set_##m_name(m_type p_v) { m_name = p_v; } \
	m_type get_##m_name() const { return m_name; }
	GOGHOT_PROP(float, low_percentile)
	GOGHOT_PROP(float, high_percentile)
	GOGHOT_PROP(float, key)
	GOGHOT_PROP(float, compensation_ev)
	GOGHOT_PROP(float, adaptation)
	GOGHOT_PROP(float, exposure_normalization)
	GOGHOT_PROP(float, eye_adaptation)
	GOGHOT_PROP(float, chiaro_start)
	GOGHOT_PROP(float, chiaro_full)
	GOGHOT_PROP(float, hl_low_percentile)
	GOGHOT_PROP(float, hl_high_percentile)
	GOGHOT_PROP(float, hl_key)
	GOGHOT_PROP(float, min_ev)
	GOGHOT_PROP(float, max_ev)
	GOGHOT_PROP(float, speed_up)
	GOGHOT_PROP(float, speed_down)
	GOGHOT_PROP(float, center_weight)
	GOGHOT_PROP(float, center_sigma)
	GOGHOT_PROP(float, fixed_dt)
	GOGHOT_PROP(bool, snap)
	GOGHOT_PROP(float, local_highlight_contrast)
	GOGHOT_PROP(float, local_shadow_contrast)
	GOGHOT_PROP(float, local_blurred_blend)
#undef GOGHOT_PROP

	float get_current_ev() const { return current_ev.load(); }
	float get_current_luminance() const { return current_nits.load(); }

	GoghotHistogramExposure();
	~GoghotHistogramExposure();
};

} // namespace goghot
