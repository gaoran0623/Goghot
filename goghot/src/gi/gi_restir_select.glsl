// ReSTIR spatial reuse, selection (goghot/docs/restir_gi_design.md, step 2). One thread per probe
// reservoir: the reservoir after temporal reuse (gather) is merged with one random reservoir of a random
// neighbour probe (5x5 uniform probes around, on a similar surface), shifted to this probe by
// reconnection. When the neighbour's sample wins, a visibility ray from this probe to the sample point
// is written for the world tracer (second launch); gi_restir_resolve.glsl falls back to this probe's
// own reservoir if it is occluded.
layout(local_size_x = 64) in;
layout(set = 0, binding = 1, std430) restrict readonly buffer Probes { Probe probes[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Counter { uint counter[4]; };
layout(set = 0, binding = 3, std430) restrict readonly buffer ResCur { Reservoir res_cur[]; };
layout(set = 0, binding = 4, std430) restrict writeonly buffer ResSpatial { Reservoir res_spatial[]; };
layout(set = 0, binding = 5, std430) restrict writeonly buffer VisRays { VisRay vis_rays[]; };

void main() {
	uint idx = gl_GlobalInvocationID.x;
	uint i = idx / RESTIR_R;
	uint r = idx % RESTIR_R;
	uint total = uint(fr.probe_grid.x * fr.probe_grid.y) + min(counter[0], uint(fr.max_adaptive));
	if (i >= total) {
		return;
	}
	Reservoir own = res_cur[idx];
	VisRay vis;
	vis.o = vec4(0.0, 0.0, 0.0, -1.0);
	vis.d = vec4(0.0, 0.0, 0.0, -1.0);
	Probe pr = probes[i];
	if (pr.pos.w < 0.5) {
		res_spatial[idx] = own;
		vis_rays[idx] = vis;
		return;
	}
	mat3 v2w = mat3(fr.view_to_world);
	vec3 nw = normalize(v2w * pr.normal.xyz);
	vec3 o_i = (fr.view_to_world * vec4(pr.pos.xyz, 1.0)).xyz;
	float cap = fr.filter_params.z * float(RESTIR_CAND);
	uint seed = hash_u(idx * 1597334677u + uint(fr.frame) * 3812015801u);

	// Own reservoir at its own probe (target re-evaluated, same as the shift with identity).
	float wsum = 0.0;
	float m = 0.0;
	float phat_sel = 0.0;
	Reservoir sel = own;
	bool from_nb = false;
	if (own.rad.w > 0.5 && own.hit.w > 0.0 && own.nrm.w > 0.0) {
		vec3 dw;
		float jac;
		float ph = restir_target(own, o_i, o_i, nw, dw, jac);
		float mo = min(own.hit.w, cap);
		wsum = ph * own.nrm.w * mo;
		m = mo;
		phat_sel = ph;
	}

	// One neighbour among the 5x5 uniform probes around (a few tries for a similar surface).
	int pix_index = int(pr.normal.w);
	ivec2 tile = min(ivec2(pix_index % fr.size.x, pix_index / fr.size.x) / fr.spacing, fr.probe_grid - 1);
	for (uint t = 0u; t < 3u; t++) {
		ivec2 off = ivec2(int(hash_u(seed + t * 17u) % 5u) - 2, int(hash_u(seed + t * 17u + 5u) % 5u) - 2);
		ivec2 tt = tile + off;
		if (off == ivec2(0) || any(lessThan(tt, ivec2(0))) || any(greaterThanEqual(tt, fr.probe_grid))) {
			continue;
		}
		uint j = uint(tt.x + tt.y * fr.probe_grid.x);
		Probe q = probes[j];
		if (q.pos.w < 0.5 || plane_weight(pr.pos.xyz, pr.normal.xyz, q.pos.xyz) * normal_weight(pr.normal.xyz, q.normal.xyz) < 0.25) {
			continue;
		}
		Reservoir nb = res_cur[j * RESTIR_R + hash_u(seed + t * 17u + 9u) % RESTIR_R];
		if (!(nb.rad.w > 0.5 && nb.hit.w > 0.0 && nb.nrm.w > 0.0)) {
			break;
		}
		vec3 o_j = (fr.view_to_world * vec4(q.pos.xyz, 1.0)).xyz;
		vec3 dw;
		float jac;
		float ph = restir_target(nb, o_j, o_i, nw, dw, jac);
		float mn = min(nb.hit.w, cap);
		float w = ph * nb.nrm.w * mn * jac;
		m += ph > 0.0 ? mn : 0.0; // a sample this probe cannot use does not dilute its own history
		wsum += w;
		if (w > 0.0 && hash_f(seed + 31u) * wsum < w) {
			sel = nb;
			phat_sel = ph;
			from_nb = true;
			vec3 o = (fr.view_to_world * vec4(probe_ray_origin(pr), 1.0)).xyz;
			if (nb.rad.w > 1.5) {
				vis.o = vec4(o, 0.0);
				vis.d = vec4(nb.hit.xyz, -1.0);
			} else {
				vec3 dd = nb.hit.xyz - o;
				float len = length(dd);
				vis.o = vec4(o, max(len * 0.98 - 0.01, 0.0));
				vis.d = vec4(dd / max(len, 1e-6), -1.0);
			}
		}
		break;
	}
	float W = (phat_sel > 0.0 && m > 0.0) ? wsum / (m * phat_sel) : 0.0;
	W = (isnan(W) || isinf(W)) ? 0.0 : W;
	Reservoir outr;
	outr.hit = vec4(sel.hit.xyz, W > 0.0 ? m : 0.0);
	outr.nrm = vec4(sel.nrm.xyz, W);
	outr.rad = W > 0.0 ? sel.rad : vec4(0.0);
	res_spatial[idx] = outr;
	vis_rays[idx] = vis;
}
