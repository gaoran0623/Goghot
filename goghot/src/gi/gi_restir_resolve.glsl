// ReSTIR spatial reuse, resolve (step 2). One thread per probe: a reservoir whose neighbour sample was
// found occluded by the visibility ray keeps the probe's own reservoir instead. The final reservoirs
// (next frame's temporal history) go back to res_cur; the probe radiance and SH are recomputed from them.
layout(local_size_x = 64) in;
layout(set = 0, binding = 1, std430) restrict readonly buffer Probes { Probe probes[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Counter { uint counter[4]; };
layout(set = 0, binding = 3, std430) restrict buffer ResCur { Reservoir res_cur[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer ResSpatial { Reservoir res_spatial[]; };
layout(set = 0, binding = 5, std430) restrict readonly buffer VisRays { VisRay vis_rays[]; };
layout(set = 0, binding = 6, std430) restrict writeonly buffer Radiance { vec4 radiance[]; };
layout(set = 0, binding = 7, std430) restrict writeonly buffer SH { vec4 sh[]; };

void main() {
	uint i = gl_GlobalInvocationID.x;
	uint total = uint(fr.probe_grid.x * fr.probe_grid.y) + min(counter[0], uint(fr.max_adaptive));
	if (i >= total) {
		return;
	}
	Probe pr = probes[i];
	if (pr.pos.w < 0.5) {
		return; // gather already wrote zero radiance and empty reservoirs
	}
	mat3 v2w = mat3(fr.view_to_world);
	mat3 w2v = transpose(v2w);
	vec3 nw = normalize(v2w * pr.normal.xyz);
	vec3 o_i = (fr.view_to_world * vec4(pr.pos.xyz, 1.0)).xyz;
	vec3 e_sum = vec3(0.0);
	vec4 sh_r = vec4(0.0), sh_g = vec4(0.0), sh_b = vec4(0.0);
	for (uint r = 0u; r < RESTIR_R; r++) {
		uint idx = i * RESTIR_R + r;
		Reservoir s = res_spatial[idx];
		VisRay v = vis_rays[idx];
		if (v.o.w >= 0.0 && v.d.w < 0.5) {
			s = res_cur[idx]; // neighbour sample occluded (or not traced): keep the own reservoir
		}
		res_cur[idx] = s;
		float W = s.nrm.w;
		if (W > 0.0 && s.rad.w > 0.5) {
			vec3 dw = s.rad.w > 1.5 ? s.hit.xyz : normalize(s.hit.xyz - o_i);
			float cv = max(dot(dw, nw), 0.0);
			e_sum += s.rad.rgb * (cv * W);
			vec4 y = vec4(SH_Y0, SH_Y1 * (w2v * dw)) * W;
			sh_r += s.rad.r * y;
			sh_g += s.rad.g * y;
			sh_b += s.rad.b * y;
		}
	}
	float inv_r = 1.0 / float(RESTIR_R);
	radiance[i] = vec4(e_sum * (inv_r / PI), 1.0);
	sh[i * SH_STRIDE + 0u] = sh_r * inv_r;
	sh[i * SH_STRIDE + 1u] = sh_g * inv_r;
	sh[i * SH_STRIDE + 2u] = sh_b * inv_r;
}
