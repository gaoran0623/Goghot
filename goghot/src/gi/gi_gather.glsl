// Gather: weighted mean radiance of each probe's rays = irradiance / PI. Directions and weights come
// from gi_ray_sample.glsl (weight 1 for cosine-only probes; with a guide, the balance-heuristic
// weight of each ray). Rays still unresolved here (no world tracer, or no scene) take the sky
// radiance. Also writes this probe's guide for the next frame: mean luminance per bin (blended with
// the previous probe's bins where it had a guide), its world normal and position.
layout(local_size_x = 64) in;
layout(set = 0, binding = 1, std430) restrict readonly buffer Counter { uint counter[4]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Rays { vec4 rays[]; };
layout(set = 0, binding = 3, std430) restrict writeonly buffer Radiance { vec4 radiance[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer Probes { Probe probes[]; };
layout(set = 0, binding = 5, std430) restrict readonly buffer RayDirs { vec4 ray_dirs[]; };
layout(set = 0, binding = 6, std430) restrict readonly buffer Mapped { vec4 mapped[]; };
layout(set = 0, binding = 7, std430) restrict writeonly buffer GuideCur { vec4 guide_cur[]; };
layout(set = 0, binding = 8, std430) restrict writeonly buffer SH { vec4 sh[]; }; // SH_STRIDE per probe

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= uint(fr.probe_grid.x * fr.probe_grid.y) + min(counter[0], uint(fr.max_adaptive))) {
		return;
	}
	Probe pr = probes[i];
	mat3 v2w = mat3(fr.view_to_world);
	vec3 nw = normalize(v2w * pr.normal.xyz);
	vec3 t, b;
	probe_world_frame(nw, t, b);

	float bin_sum[GUIDE_BINS];
	float bin_count[GUIDE_BINS];
	for (uint c = 0u; c < GUIDE_BINS; c++) {
		bin_sum[c] = 0.0;
		bin_count[c] = 0.0;
	}
	vec3 sum = vec3(0.0);
	float n = 0.0;
	vec4 sh_r = vec4(0.0), sh_g = vec4(0.0), sh_b = vec4(0.0);
	for (uint k = 0u; k < 32u; k++) {
		vec4 r = rays[i * 32u + k];
		if (r.w < 0.0) {
			continue;
		}
		vec4 rd = ray_dirs[i * 32u + k];
		vec3 L = r.w > 0.0 ? r.rgb : fr.sky.rgb;
		sum += L * max(rd.w, 0.0);
		n += 1.0;
		// SH projection: L * Y / pdf, pdf = cos / pi / mixture weight.
		float cos_p = max(dot(rd.xyz, pr.normal.xyz), 0.2);
		vec4 y = vec4(SH_Y0, SH_Y1 * rd.xyz) * (PI * max(rd.w, 0.0) / cos_p);
		sh_r += L.r * y;
		sh_g += L.g * y;
		sh_b += L.b * y;
		float lum = dot(L, vec3(0.2126, 0.7152, 0.0722));
		lum = (isnan(lum) || isinf(lum)) ? 0.0 : max(lum, 0.0);
		uint c = guide_bin(normalize(v2w * rd.xyz), nw, t, b);
		bin_sum[c] += lum;
		bin_count[c] += 1.0;
	}
	radiance[i] = n > 0.0 ? vec4(sum / n, 1.0) : vec4(0.0);
	float inv_n = n > 0.0 ? 1.0 / n : 0.0;
	sh[i * SH_STRIDE + 0u] = sh_r * inv_n;
	sh[i * SH_STRIDE + 1u] = sh_g * inv_n;
	sh[i * SH_STRIDE + 2u] = sh_b * inv_n;

	bool prev_valid = mapped[i * MAPPED_STRIDE + GUIDE_VEC4].y > 0.5;
	float total_sum = 0.0;
	float total_count = 0.0;
	for (uint c = 0u; c < GUIDE_BINS; c++) {
		total_sum += bin_sum[c];
		total_count += bin_count[c];
	}
	float mean_now = total_count > 0.0 ? total_sum / total_count : 0.0;
	for (uint q = 0u; q < GUIDE_VEC4; q++) {
		vec4 prev4 = mapped[i * MAPPED_STRIDE + q];
		vec4 out4;
		for (uint e = 0u; e < 4u; e++) {
			uint c = q * 4u + e;
			float prev = prev4[e];
			float avg = bin_count[c] > 0.0 ? bin_sum[c] / bin_count[c] : (prev_valid ? prev : mean_now);
			out4[e] = (prev_valid && bin_count[c] > 0.0) ? mix(prev, avg, GUIDE_BLEND) : avg;
		}
		guide_cur[i * GUIDE_STRIDE + q] = out4;
	}
	vec3 pw = (fr.view_to_world * vec4(pr.pos.xyz, 1.0)).xyz;
	guide_cur[i * GUIDE_STRIDE + GUIDE_VEC4] = vec4(nw, (pr.pos.w > 0.5 && n > 0.0) ? 1.0 : 0.0);
	guide_cur[i * GUIDE_STRIDE + GUIDE_VEC4 + 1u] = vec4(pw, 0.0);
}
