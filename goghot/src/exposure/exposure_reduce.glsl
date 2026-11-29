// Goghot histogram auto exposure. Concatenated after exposure_common.glsl at shader creation.
layout(local_size_x = 1) in;
void main() {
	float total = 0.0;
	for (int i = 0; i < BINS; i++) { total += float(hist[i]); }
	// Weighted mean log2 luminance between two percentiles of the (center weighted) histogram.
	float m_lo[2] = float[2](total * params.low_pct, total * params.hl_low_pct);
	float m_hi[2] = float[2](total * params.high_pct, total * params.hl_high_pct);
	float sum_w[2] = float[2](0.0, 0.0);
	float sum_log[2] = float[2](0.0, 0.0);
	float acc = 0.0;
	for (int i = 0; i < BINS; i++) {
		float c = float(hist[i]);
		float center = params.min_log2 + (float(i) + 0.5) / float(BINS) * (params.max_log2 - params.min_log2);
		for (int k = 0; k < 2; k++) {
			float w = clamp(m_hi[k] - acc, 0.0, c) - clamp(m_lo[k] - acc, 0.0, c); // portion of this bin inside [lo, hi]
			sum_w[k] += w;
			sum_log[k] += w * center;
		}
		acc += c;
		hist[i] = 0u; // clear for next frame
	}
	if (sum_w[0] <= 0.0) {
		// Nothing metered (everything darker than the histogram range): keep the current exposure
		// instead of jumping to EV 0, which turned a dark view black.
		if (initialized < 0.5) { ev = 0.0; initialized = 1.0; }
		return;
	}
	float avg_log2 = sum_log[0] / sum_w[0];
	float hl_log2 = sum_w[1] > 0.0 ? sum_log[1] / sum_w[1] : avg_log2 + 1.0;
	// EV here = -log2(scale); scale = key / avg luminance * 2^comp. 0 = the camera's own exposure.
	float need = avg_log2 - log2(params.key);
	// Low light (chiaroscuro): the darker the scene (the more the camera would have to brighten it),
	// the more the exposure is set by its lit parts (the hl percentile band lands at hl_key) instead of
	// the average, so what the light falls on reads well and the rest sinks into shadow; and the whole
	// image is darkened by up to night_ev on top. Fades in between night_start and night_full (EV).
	float t = clamp((params.night_start - need) / max(params.night_start - params.night_full, 1e-3), 0.0, 1.0);
	t = t * t * (3.0 - 2.0 * t);
	float metered = mix(need, hl_log2 - log2(params.hl_key), t);
	// adaptation < 1: only part of the way to full adaptation, measured from EV 0 (the camera's own exposure;
	// with physical light units that is daylight), so dark interiors stay darker than bright exteriors.
	float target_ev = clamp(metered * params.adaptation - params.comp_ev + t * params.night_ev, params.min_ev, params.max_ev);
	if (initialized < 0.5 || params.snap > 0.5) {
		ev = target_ev;
		initialized = 1.0;
	} else {
		float speed = target_ev > ev ? params.speed_down : params.speed_up;
		ev += (target_ev - ev) * (1.0 - exp(-params.dt * speed));
	}
}
