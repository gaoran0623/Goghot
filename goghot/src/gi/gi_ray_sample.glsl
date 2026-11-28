// Probe ray directions (lighting importance sampling, see GUIDE_BINS in gi_common.glsl). One
// workgroup per probe, one lane per ray. Finds the previous frame's probe on the same surface
// (reprojection to its tile, then normal / position check), writes its luminance bins (with a floor)
// to the mapped guide for the gather pass, and per ray the view-space direction and estimator
// weight to ray_dirs (w < 0: no ray). Without a usable guide every ray is cosine distributed
// (weight 1), as before.
layout(local_size_x = 32) in;
layout(set = 0, binding = 1, std430) restrict readonly buffer Probes { Probe probes[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Counter { uint counter[4]; };
layout(set = 0, binding = 3, std430) restrict readonly buffer GuidePrev { vec4 guide_prev[]; };
layout(set = 0, binding = 4, std430) restrict writeonly buffer Mapped { vec4 mapped[]; };
layout(set = 0, binding = 5, std430) restrict writeonly buffer RayDirs { vec4 ray_dirs[]; };

const uint BINS_PER_LANE = GUIDE_BINS / 32u;
shared float s_bin[GUIDE_BINS];
shared float s_cdf[GUIDE_BINS];
shared uint s_nb[9];
shared float s_nsum[9];
shared float s_valid_sum;
shared float s_floor;

void main() {
	uint probe_index = gl_WorkGroupID.x;
	uint lane = gl_LocalInvocationID.x;
	uint total = uint(fr.probe_grid.x * fr.probe_grid.y) + min(counter[0], uint(fr.max_adaptive));
	if (probe_index >= total) {
		return;
	}
	Probe pr = probes[probe_index];
	mat3 v2w = mat3(fr.view_to_world);
	vec3 nw = normalize(v2w * pr.normal.xyz);
	vec3 pw = (fr.view_to_world * vec4(pr.pos.xyz, 1.0)).xyz;

	// Previous probes on the same surface: the reprojected tile and its 8 neighbours (lanes 0..8 test one
	// each). Their bin shapes (normalized per probe) are pooled, the centre counting double: a single
	// probe's bins hold about one ray each per frame, too noisy on their own to guide by.
	if (lane < 9u) {
		s_nb[lane] = 0u;
		s_nsum[lane] = 0.0;
		if (pr.pos.w > 0.5 && fr.has_history != 0 && (fr.guide_enabled != 0 || fr.filter_params.y > 0.5)) {
			vec4 pc = fr.prev_proj * (fr.cur_to_prev_view * vec4(pr.pos.xyz, 1.0));
			if (pc.w > 0.0) {
				vec2 puv = (pc.xy / pc.w) * 0.5 + 0.5;
				if (all(greaterThanEqual(puv, vec2(0.0))) && all(lessThan(puv, vec2(1.0)))) {
					ivec2 tile = ivec2(puv * vec2(fr.size)) / fr.spacing + ivec2(int(lane % 3u) - 1, int(lane / 3u) - 1);
					if (all(greaterThanEqual(tile, ivec2(0))) && all(lessThan(tile, fr.probe_grid))) {
						uint j = uint(tile.x + tile.y * fr.probe_grid.x);
						vec4 gn = guide_prev[j * GUIDE_STRIDE + GUIDE_VEC4];
						vec4 gp = guide_prev[j * GUIDE_STRIDE + GUIDE_VEC4 + 1u];
						float tol = (0.05 + 0.03 * max(-pr.pos.z, fr.near)) * (lane == 4u ? 1.0 : 2.0);
						if (gn.w > 0.5 && dot(gn.xyz, nw) > 0.9 && abs(dot(gp.xyz - pw, nw)) < tol) {
							float sum = 0.0;
							for (uint k = 0u; k < GUIDE_VEC4; k++) {
								vec4 g = guide_prev[j * GUIDE_STRIDE + k];
								sum += g.x + g.y + g.z + g.w;
							}
							if (sum > 0.0) {
								s_nb[lane] = j + 1u;
								s_nsum[lane] = sum;
							}
						}
					}
				}
			}
		}
	}
	barrier();
	bool valid = false;
	for (uint m = 0u; m < 9u; m++) {
		valid = valid || s_nb[m] != 0u;
	}
	valid = valid && fr.guide_enabled != 0; // (the search also runs for ReSTIR's previous probe)
	for (uint e = 0u; e < BINS_PER_LANE; e++) {
		uint c = lane * BINS_PER_LANE + e;
		float pooled = 0.0;
		for (uint m = 0u; m < 9u; m++) {
			if (s_nb[m] != 0u) {
				uint j = s_nb[m] - 1u;
				pooled += (m == 4u ? 2.0 : 1.0) * guide_prev[j * GUIDE_STRIDE + c / 4u][c % 4u] / s_nsum[m];
			}
		}
		s_bin[c] = valid ? pooled : 1.0;
	}
	// Mapped guide: the centre probe's own bins (unpooled, previous luminance per bin) for the gather
	// pass to blend into the new guide.
	if (lane < GUIDE_VEC4) {
		mapped[probe_index * MAPPED_STRIDE + lane] = s_nb[4] != 0u ? guide_prev[(s_nb[4] - 1u) * GUIDE_STRIDE + lane] : vec4(0.0);
	} else if (lane == GUIDE_VEC4) {
		// x: previous probe index + 1 (0: none; ReSTIR temporal reuse), y: guide valid
		mapped[probe_index * MAPPED_STRIDE + GUIDE_VEC4] = vec4(float(s_nb[4]), s_nb[4] != 0u && fr.guide_enabled != 0 ? 1.0 : 0.0, 0.0, 0.0);
	}
	barrier();
	if (lane == 0u) {
		float sum = 0.0;
		for (uint k = 0u; k < GUIDE_BINS; k++) {
			sum += s_bin[k];
		}
		// Floor: every bin keeps at least 20% of the mean, so the guide can never starve a direction.
		float fl = 0.2 * sum / float(GUIDE_BINS) + 1e-8;
		float acc = 0.0;
		for (uint k = 0u; k < GUIDE_BINS; k++) {
			acc += s_bin[k] + fl;
			s_cdf[k] = acc;
		}
		s_valid_sum = acc;
		s_floor = fl;
	}
	barrier();

	if (pr.pos.w < 0.5 || lane >= uint(fr.rays)) {
		ray_dirs[probe_index * 32u + lane] = vec4(0.0, 0.0, 0.0, -1.0);
		return;
	}
	vec3 t, b;
	probe_world_frame(nw, t, b);
	uint seed = probe_index * 7177u + uint(fr.frame) * 31337u;
	uint bits = bitfieldReverse(lane);
	vec2 h = vec2((float(lane) + 0.5) / float(fr.rays), float(bits) * 2.3283064365386963e-10);
	vec2 u = fract(h + vec2(hash_f(seed), hash_f(seed + 1u)));
	float weight = 1.0;
	if (valid) {
		uint c;
		if ((lane & 1u) == 1u) {
			// Guided half: invert the bin CDF with the stratified u.x, then a uniform point in the bin.
			// Binary search of the CDF.
			uint lo_i = 0u;
			uint hi_i = GUIDE_BINS - 1u;
			float target = u.x * s_valid_sum;
			while (lo_i < hi_i) {
				uint mid = (lo_i + hi_i) / 2u;
				if (target < s_cdf[mid]) {
					hi_i = mid;
				} else {
					lo_i = mid + 1u;
				}
			}
			c = lo_i;
			float lo = c > 0u ? s_cdf[c - 1u] / s_valid_sum : 0.0;
			float hi = s_cdf[c] / s_valid_sum;
			float f = clamp((u.x - lo) / max(hi - lo, 1e-8), 0.0, 0.999999);
			u = vec2((float(c % GUIDE_RINGS) + f) / float(GUIDE_RINGS), (float(c / GUIDE_RINGS) + u.y) / float(GUIDE_SECTORS));
		} else {
			c = min(uint(u.x * float(GUIDE_RINGS)), GUIDE_RINGS - 1u) + GUIDE_RINGS * min(uint(u.y * float(GUIDE_SECTORS)), GUIDE_SECTORS - 1u);
		}
		float q = (s_bin[c] + s_floor) / s_valid_sum;
		weight = 1.0 / (0.5 + 0.5 * float(GUIDE_BINS) * q);
	}
	vec3 dw = dir_from_u(u, nw, t, b);
	ray_dirs[probe_index * 32u + lane] = vec4(transpose(v2w) * dw, weight);
}
