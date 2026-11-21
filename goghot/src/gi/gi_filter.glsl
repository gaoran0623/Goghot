// Spatial filter on probes: bilateral average with the 3x3 uniform probes around the probe tile,
// weighted by plane distance and normal similarity. Where the previous frame's pixel history at the
// probe is short (just disoccluded, or the camera moved) the temporal pass has little to average yet,
// so the filter grows to 5x5 there (the outer ring weighted down); a long history keeps the 3x3 detail.
layout(local_size_x = 64) in;
layout(set = 0, binding = 1, std430) restrict readonly buffer Probes { Probe probes[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Counter { uint counter[4]; };
layout(set = 0, binding = 3, std430) restrict readonly buffer Radiance { vec4 radiance[]; };
layout(set = 0, binding = 4, std430) restrict writeonly buffer Filtered { vec4 filtered[]; };
layout(set = 0, binding = 5) uniform sampler2D history_prev; // rgb, a = count (gi_temporal.glsl)
layout(set = 0, binding = 6) uniform sampler2D aux_prev; // view normal, linear depth
layout(set = 0, binding = 7, std430) restrict readonly buffer SH { vec4 sh[]; };
layout(set = 0, binding = 8, std430) restrict writeonly buffer SHFiltered { vec4 sh_filtered[]; };

// History length the temporal pass will find for this probe's surface (0 when it has none).
float history_frames(Probe pr) {
	if (fr.has_history == 0) {
		return 0.0;
	}
	vec4 pv = fr.cur_to_prev_view * vec4(pr.pos.xyz, 1.0);
	vec4 pc4 = fr.prev_proj * pv;
	if (pc4.w <= 0.0) {
		return 0.0;
	}
	vec2 puv = (pc4.xy / pc4.w) * 0.5 + 0.5;
	if (any(lessThan(puv, vec2(0.0))) || any(greaterThanEqual(puv, vec2(1.0)))) {
		return 0.0;
	}
	ivec2 ppix = ivec2(puv * vec2(fr.size));
	vec4 aux = texelFetch(aux_prev, ppix, 0);
	float expected_lin = -pv.z;
	vec3 n_prev = normalize(mat3(fr.cur_to_prev_view) * pr.normal.xyz);
	bool ok = aux.w > 0.0 && abs(aux.w - expected_lin) < expected_lin * 0.05 && dot(n_prev, aux.xyz) > 0.8;
	return ok ? texelFetch(history_prev, ppix, 0).a : 0.0;
}

void main() {
	uint i = gl_GlobalInvocationID.x;
	uint uniform_count = uint(fr.probe_grid.x * fr.probe_grid.y);
	if (i >= uniform_count + min(counter[0], uint(fr.max_adaptive))) {
		return;
	}
	Probe pr = probes[i];
	vec4 self = radiance[i];
	if (pr.pos.w < 0.5 || fr.debug_mode == 2) {
		filtered[i] = self;
		for (uint c = 0u; c < SH_STRIDE; c++) {
			sh_filtered[i * SH_STRIDE + c] = sh[i * SH_STRIDE + c];
		}
		return;
	}
	int pix_index = int(pr.normal.w);
	ivec2 pix = ivec2(pix_index % fr.size.x, pix_index / fr.size.x);
	ivec2 tile = min(pix / fr.spacing, fr.probe_grid - 1);
	vec4 sum = vec4(self.rgb, 1.0) * self.w;
	vec4 sh_sum[3];
	for (uint c = 0u; c < SH_STRIDE; c++) {
		sh_sum[c] = sh[i * SH_STRIDE + c] * self.w;
	}
	int radius = (fr.filter_widen_frames > 0.0 && history_frames(pr) < fr.filter_widen_frames) ? 2 : 1;
	for (int y = -radius; y <= radius; y++) {
		for (int x = -radius; x <= radius; x++) {
			ivec2 tt = tile + ivec2(x, y);
			if (any(lessThan(tt, ivec2(0))) || any(greaterThanEqual(tt, fr.probe_grid))) {
				continue;
			}
			uint j = uint(tt.x + tt.y * fr.probe_grid.x);
			if (j == i) {
				continue;
			}
			Probe q = probes[j];
			vec4 r = radiance[j];
			if (q.pos.w < 0.5 || r.w <= 0.0) {
				continue;
			}
			float w = plane_weight(pr.pos.xyz, pr.normal.xyz, q.pos.xyz) * normal_weight(pr.normal.xyz, q.normal.xyz);
			w *= max(abs(x), abs(y)) > 1 ? 0.5 : 1.0;
			vec4 qr = sh[j * SH_STRIDE + 0u], qg = sh[j * SH_STRIDE + 1u], qb = sh[j * SH_STRIDE + 2u];
			// Directional: the neighbour's value carried over to this probe's normal.
			vec3 rv = fr.directional != 0 ? r.rgb * sh_directional_ratio(qr, qg, qb, q.normal.xyz, pr.normal.xyz) : r.rgb;
			sum += vec4(rv, 1.0) * w;
			sh_sum[0] += qr * w;
			sh_sum[1] += qg * w;
			sh_sum[2] += qb * w;
		}
	}
	filtered[i] = sum.w > 0.0 ? vec4(sum.rgb / sum.w, 1.0) : self;
	for (uint c = 0u; c < SH_STRIDE; c++) {
		sh_filtered[i * SH_STRIDE + c] = sum.w > 0.0 ? sh_sum[c] / sum.w : sh[i * SH_STRIDE + c];
	}
}
