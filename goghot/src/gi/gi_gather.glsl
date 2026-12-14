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
layout(set = 0, binding = 9, std430) restrict readonly buffer RayHits { vec4 ray_hits[]; };
layout(set = 0, binding = 10, std430) restrict readonly buffer ResPrev { Reservoir res_prev[]; };
layout(set = 0, binding = 11, std430) restrict writeonly buffer ResCur { Reservoir res_cur[]; };
layout(set = 0, binding = 12, std430) restrict readonly buffer GuidePrev { vec4 guide_prev[]; }; // previous probe positions

// ReSTIR (gi_common.glsl): this probe's RESTIR_R reservoirs from the fresh rays plus the previous frame's
// reservoirs; returns the probe's mean radiance (irradiance / PI) and its SH projection.
vec3 restir_probe(uint i, Probe pr, mat3 v2w, vec3 nw, out vec4 sh_r, out vec4 sh_g, out vec4 sh_b) {
	// Probe surface point (the same point the guide stores for the previous frame's probe): the shift's
	// Jacobian must compare like with like, or a constant offset compounds through the reused weights.
	vec3 o_new = (fr.view_to_world * vec4(pr.pos.xyz, 1.0)).xyz;
	uint pj = uint(mapped[i * MAPPED_STRIDE + GUIDE_VEC4].x + 0.5); // previous probe + 1 (0: none)
	vec3 o_old = pj != 0u ? guide_prev[(pj - 1u) * GUIDE_STRIDE + GUIDE_VEC4 + 1u].xyz : o_new;
	float cap = fr.filter_params.z * float(RESTIR_CAND);
	vec3 e_sum = vec3(0.0);
	sh_r = vec4(0.0);
	sh_g = vec4(0.0);
	sh_b = vec4(0.0);
	mat3 w2v = transpose(v2w);
	for (uint r = 0u; r < RESTIR_R; r++) {
		uint seed = hash_u((i * RESTIR_R + r) * 747796405u + uint(fr.frame) * 2891336453u);
		float wsum = 0.0;
		float m = 0.0;
		float phat_sel = 0.0;
		Reservoir sel;
		sel.hit = vec4(0.0);
		sel.nrm = vec4(0.0);
		sel.rad = vec4(0.0);
		for (uint c = 0u; c < RESTIR_CAND; c++) {
			uint k = i * 32u + r + RESTIR_R * c;
			vec4 ray = rays[k];
			if (ray.w < 0.0) {
				continue;
			}
			vec4 rd = ray_dirs[k];
			vec3 L = ray.w > 0.0 ? ray.rgb : fr.sky.rgb;
			vec4 h0 = ray_hits[k * 2u];
			vec4 h1 = ray_hits[k * 2u + 1u];
			if (h0.w < 0.5) { // no hit record: keep the sample as a direction
				h0 = vec4(normalize(v2w * rd.xyz), 2.0);
			}
			m += 1.0;
			float cv = dot(rd.xyz, pr.normal.xyz);
			float lum = luminance(L);
			lum = (isnan(lum) || isinf(lum)) ? 0.0 : lum;
			// RIS weight: target / source pdf, source pdf = (cos / PI) / estimator weight (gi_ray_sample.glsl).
			float w = cv > 0.0 ? lum * PI * max(rd.w, 0.0) : 0.0;
			wsum += w;
			if (w > 0.0 && hash_f(seed + c * 101u) * wsum < w) {
				sel.hit = vec4(h0.xyz, 0.0);
				sel.nrm = vec4(h1.xyz, 0.0);
				sel.rad = vec4(L, h0.w);
				phat_sel = lum * cv;
			}
		}
		if (pj != 0u) { // temporal reuse
			Reservoir q = res_prev[(pj - 1u) * RESTIR_R + r];
			if (q.rad.w > 0.5 && q.hit.w > 0.0 && q.nrm.w > 0.0) {
				float mp = min(q.hit.w, cap);
				vec3 dw;
				float jac = 1.0;
				bool ok = true;
				if (q.rad.w > 1.5) {
					dw = q.hit.xyz;
				} else {
					vec3 dn = q.hit.xyz - o_new;
					vec3 dold = q.hit.xyz - o_old;
					float dn2 = dot(dn, dn);
					float do2 = dot(dold, dold);
					ok = dn2 > 1e-8 && do2 > 1e-8;
					dw = ok ? dn * inversesqrt(dn2) : nw;
					float cn = dot(q.nrm.xyz, -dw);
					float co = ok ? dot(q.nrm.xyz, -dold * inversesqrt(do2)) : 0.0;
					ok = ok && cn > 0.0 && co > 0.0;
					jac = ok ? (cn / co) * (do2 / dn2) : 0.0;
					ok = ok && jac > 0.1 && jac < 10.0;
				}
				float cv = dot(dw, nw);
				float ph = (ok && cv > 0.0) ? luminance(q.rad.rgb) * cv : 0.0;
				float w = ph * q.nrm.w * mp * jac;
				m += mp;
				wsum += w;
				if (w > 0.0 && hash_f(seed + 977u) * wsum < w) {
					sel.hit = vec4(q.hit.xyz, 0.0);
					sel.nrm = vec4(q.nrm.xyz, 0.0);
					sel.rad = q.rad;
					phat_sel = ph;
				}
			}
		}
		float W = (phat_sel > 0.0 && m > 0.0) ? wsum / (m * phat_sel) : 0.0;
		W = (isnan(W) || isinf(W)) ? 0.0 : W;
		Reservoir outr;
		outr.hit = vec4(sel.hit.xyz, W > 0.0 ? m : 0.0);
		outr.nrm = vec4(sel.nrm.xyz, W);
		outr.rad = W > 0.0 ? sel.rad : vec4(0.0);
		res_cur[i * RESTIR_R + r] = outr;
		if (W > 0.0) {
			vec3 dw = sel.rad.w > 1.5 ? sel.hit.xyz : normalize(sel.hit.xyz - o_new);
			float cv = max(dot(dw, nw), 0.0);
			e_sum += sel.rad.rgb * (cv * W);
			vec4 y = vec4(SH_Y0, SH_Y1 * (w2v * dw)) * W;
			sh_r += sel.rad.r * y;
			sh_g += sel.rad.g * y;
			sh_b += sel.rad.b * y;
		}
	}
	float inv_r = 1.0 / float(RESTIR_R);
	sh_r *= inv_r;
	sh_g *= inv_r;
	sh_b *= inv_r;
	return e_sum * (inv_r / PI);
}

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
	// Emissive light samples (gi_rt_raygen.glsl emissive_sample): their own estimator, added.
	vec3 nee_e = vec3(0.0);
	vec4 nee_r = vec4(0.0), nee_g = vec4(0.0), nee_b = vec4(0.0);
	if (fr.nee_params.x != 0 && pr.pos.w > 0.5 && n > 0.0) {
		float inv_s = 1.0 / float(fr.nee_params.y);
		for (uint s = 0u; s < uint(fr.nee_params.y); s++) {
			uint rec = nee_record(i, s);
			vec4 a = ray_hits[rec];
			vec3 d = ray_hits[rec + 1u].xyz;
			if (a.w <= 0.0 || any(isnan(a.rgb)) || any(isinf(a.rgb))) {
				continue;
			}
			nee_e += a.rgb * (max(dot(d, pr.normal.xyz), 0.0) * inv_s / PI);
			vec4 y = vec4(SH_Y0, SH_Y1 * d) * inv_s;
			nee_r += a.r * y;
			nee_g += a.g * y;
			nee_b += a.b * y;
		}
	}
	if (fr.filter_params.y > 0.5) {
		if (n > 0.0 && pr.pos.w > 0.5) {
			vec4 rr, rg, rb;
			radiance[i] = vec4(restir_probe(i, pr, v2w, nw, rr, rg, rb) + nee_e, 1.0);
			sh[i * SH_STRIDE + 0u] = rr + nee_r;
			sh[i * SH_STRIDE + 1u] = rg + nee_g;
			sh[i * SH_STRIDE + 2u] = rb + nee_b;
		} else {
			radiance[i] = vec4(0.0);
			for (uint r = 0u; r < RESTIR_R; r++) {
				Reservoir e;
				e.hit = vec4(0.0);
				e.nrm = vec4(0.0);
				e.rad = vec4(0.0);
				res_cur[i * RESTIR_R + r] = e;
			}
			sh[i * SH_STRIDE + 0u] = vec4(0.0);
			sh[i * SH_STRIDE + 1u] = vec4(0.0);
			sh[i * SH_STRIDE + 2u] = vec4(0.0);
		}
	} else {
		radiance[i] = n > 0.0 ? vec4(sum / n + nee_e, 1.0) : vec4(0.0);
		float inv_n = n > 0.0 ? 1.0 / n : 0.0;
		sh[i * SH_STRIDE + 0u] = sh_r * inv_n + nee_r;
		sh[i * SH_STRIDE + 1u] = sh_g * inv_n + nee_g;
		sh[i * SH_STRIDE + 2u] = sh_b * inv_n + nee_b;
	}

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
