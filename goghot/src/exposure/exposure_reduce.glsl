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
	float dark = 0.0; // extra EV of darkening
	float t = 0.0; // chiaroscuro weight
	if (params.exposure_norm > 0.0) {
		// Absolute luminance of the metered scene (cd/m2): exposure follows the human eye, not a camera.
		float nits = exp2(avg_log2) / params.exposure_norm;
		metered_nits = nits;
		// Eye adaptation (Krawczyk et al. 2005, "Perceptual effects in real-time tone mapping"): the key
		// the eye adapts a scene of log-average luminance L to is 1.03 - 2 / (2 + log10(L + 1)). Taken
		// relative to 100 cd/m2 (and never brighter): bright interiors and daylight read as they are,
		// dim rooms darker (~1 EV at 3 cd/m2, ~1.7 EV at 1 cd/m2), night up to ~4 EV.
		float k = 1.03 - 2.0 / (2.0 + log(nits + 1.0) / log(10.0));
		float k_ref = 1.03 - 2.0 / (2.0 + log(101.0) / log(10.0));
		dark = params.eye_adaptation * max(0.0, log2(k_ref / max(k, 1e-3)));
		// Chiaroscuro (candle light and darker, between chiaro_start and chiaro_full cd/m2): exposure moves
		// from the average to the lit parts (the hl percentile band lands at hl_key), so what the light
		// falls on reads well and the rest sinks into shadow; this replaces the eye darkening there.
		float a = log2(max(params.chiaro_start, 1e-6));
		float b = log2(max(params.chiaro_full, 1e-7));
		t = clamp((a - log2(max(nits, 1e-9))) / max(a - b, 1e-3), 0.0, 1.0);
		t = t * t * (3.0 - 2.0 * t);
	}
	float metered = mix(need + dark, hl_log2 - log2(params.hl_key), t);
	// adaptation < 1: only part of the way to full adaptation, measured from EV 0 (the camera's own exposure;
	// with physical light units that is daylight), so dark interiors stay darker than bright exteriors.
	float target_ev = clamp(metered * params.adaptation - params.comp_ev, params.min_ev, params.max_ev);
	if (initialized < 0.5 || params.snap > 0.5) {
		ev = target_ev;
		initialized = 1.0;
	} else {
		float speed = target_ev > ev ? params.speed_down : params.speed_up;
		ev += (target_ev - ev) * (1.0 - exp(-params.dt * speed));
	}
}
