// Goghot local exposure, pass 1: bilateral grid of log2 luminance (after the global exposure).
// Concatenated after exposure_common.glsl at shader creation. One thread per tile; every 2nd pixel sampled.
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba16f, set = 0, binding = 0) uniform restrict readonly image2D color_img;
void main() {
	ivec2 g = ivec2(gl_GlobalInvocationID.xy);
	ivec2 gs = le_grid_size();
	if (any(greaterThanEqual(g, gs))) { return; }
	float s[LE_SLICES];
	float w[LE_SLICES];
	for (int k = 0; k < LE_SLICES; k++) { s[k] = 0.0; w[k] = 0.0; }
	float tsum = 0.0;
	float tw = 0.0;
	float scale = exp2(-ev);
	const float top = LE_MIN_LOG2 + float(LE_SLICES) * LE_STEP - 1e-3;
	for (int y = 0; y < LE_TILE; y += 2) {
		for (int x = 0; x < LE_TILE; x += 2) {
			ivec2 p = g * LE_TILE + ivec2(x, y);
			if (any(greaterThanEqual(p, params.size))) { continue; }
			float l = lum(imageLoad(color_img, p).rgb) * scale;
			if (!(l > 0.0) || isinf(l)) { continue; } // black, NaN, Inf
			float lg = clamp(log2(l), LE_MIN_LOG2, top);
			int k = int((lg - LE_MIN_LOG2) / LE_STEP);
			s[k] += lg;
			w[k] += 1.0;
			tsum += lg;
			tw += 1.0;
		}
	}
	int base = (g.y * gs.x + g.x) * LE_SLICES;
	for (int k = 0; k < LE_SLICES; k++) { le_grid[base + k] = vec2(s[k], w[k]); }
	le_tile[g.y * gs.x + g.x] = vec2(tsum, tw);
}
