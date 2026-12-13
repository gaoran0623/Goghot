// Goghot histogram auto exposure: shared declarations (push constants must match HistogramExposure::_push_constants).
#version 450
#define BINS 128
layout(push_constant, std430) uniform Params {
	ivec2 size;
	float min_log2;
	float max_log2;
	float low_pct;
	float high_pct;
	float key;
	float comp_ev;
	float min_ev;
	float max_ev;
	float speed_up;
	float speed_down;
	float dt;
	float center_weight;
	float center_sigma;
	float snap;
	int stride;
	float adaptation;
	float exposure_norm; // camera exposure normalization: color = nits * this (0 = unknown: no absolute curves)
	float eye_adaptation;
	float chiaro_start; // nits
	float chiaro_full; // nits
	float hl_low_pct;
	float hl_high_pct;
	float hl_key;
	float le_highlight; // local exposure (UE): contrast scale above / below middle grey (1 = off)
	float le_shadow;
	float le_blend; // base luminance: 0 = bilateral grid, 1 = wide blur
} params;
layout(set = 0, binding = 1, std430) restrict buffer Hist { uint hist[BINS]; };
layout(set = 0, binding = 2, std430) restrict buffer State { float ev; float initialized; float metered_nits; float pad_state; };
float lum(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Local exposure (UE PostProcessLocalExposure): bilateral grid of log2 luminance after the global exposure,
// one cell per LE_TILE^2 pixels and LE_SLICES luminance slices of LE_STEP EV from LE_MIN_LOG2.
#define LE_TILE 32
#define LE_SLICES 16
#define LE_MIN_LOG2 -11.0
#define LE_STEP 1.0
layout(set = 0, binding = 3, std430) restrict buffer LEGrid { vec2 le_grid[]; }; // (sum log2, count)
layout(set = 0, binding = 4, std430) restrict buffer LEGridBlur { vec2 le_grid_blur[]; };
layout(set = 0, binding = 5, std430) restrict buffer LETile { vec2 le_tile[]; }; // per tile (sum log2, count)
layout(set = 0, binding = 6, std430) restrict buffer LETileBlur { float le_tile_blur[]; }; // wide blurred mean log2
ivec2 le_grid_size() { return (params.size + LE_TILE - 1) / LE_TILE; }
bool le_enabled() { return params.le_highlight != 1.0 || params.le_shadow != 1.0; }
