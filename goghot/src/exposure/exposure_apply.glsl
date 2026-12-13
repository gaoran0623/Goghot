// Goghot histogram auto exposure. Concatenated after exposure_common.glsl at shader creation.
// Global exposure, then local exposure (UE PostProcessLocalExposure): base = local log2 luminance from the
// bilateral grid (edge aware) blended with the wide blur; contrast of the base around middle grey is scaled
// (shadows lifted, highlights lowered, like the eye adapting locally), detail (pixel - base) is kept.
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba16f, set = 0, binding = 0) uniform restrict image2D color_img;

float le_tile_blur_at(vec2 gf, ivec2 gs) {
	ivec2 g0 = ivec2(floor(gf));
	vec2 f = gf - vec2(g0);
	float r = 0.0;
	for (int y = 0; y <= 1; y++) {
		for (int x = 0; x <= 1; x++) {
			ivec2 g = clamp(g0 + ivec2(x, y), ivec2(0), gs - 1);
			r += le_tile_blur[g.y * gs.x + g.x] * (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
		}
	}
	return r;
}

void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, params.size))) { return; }
	vec4 c = imageLoad(color_img, p);
	vec3 rgb = c.rgb * exp2(-ev);
	if (le_enabled()) {
		float l = lum(rgb);
		if (l > 0.0 && !isinf(l)) {
			float lg = log2(l);
			ivec2 gs = le_grid_size();
			vec2 gf = (vec2(p) + 0.5) / float(LE_TILE) - 0.5;
			ivec2 g0 = ivec2(floor(gf));
			vec2 f = gf - vec2(g0);
			float sf = clamp((lg - LE_MIN_LOG2) / LE_STEP - 0.5, 0.0, float(LE_SLICES - 1));
			int s0 = int(floor(sf));
			int s1 = min(s0 + 1, LE_SLICES - 1);
			float fs = sf - float(s0);
			vec2 acc = vec2(0.0);
			for (int y = 0; y <= 1; y++) {
				for (int x = 0; x <= 1; x++) {
					ivec2 g = clamp(g0 + ivec2(x, y), ivec2(0), gs - 1);
					float wb = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
					int base = (g.y * gs.x + g.x) * LE_SLICES;
					acc += le_grid_blur[base + s0] * (wb * (1.0 - fs)) + le_grid_blur[base + s1] * (wb * fs);
				}
			}
			float blurred = le_tile_blur_at(gf, gs);
			float bilateral = acc.y > 1e-3 ? acc.x / acc.y : blurred;
			float base_lg = mix(bilateral, blurred, params.le_blend);
			float mid = log2(params.key);
			float contrast = base_lg > mid ? params.le_highlight : params.le_shadow;
			rgb *= exp2((base_lg - mid) * (contrast - 1.0));
		}
	}
	imageStore(color_img, p, vec4(rgb, c.a));
}
