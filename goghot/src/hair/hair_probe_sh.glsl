// GI probes of the hair: the traced radiance of each probe's rays -> L1 SH (radiance), blended with the
// previous frames. Probes inside geometry (many back face hits, e.g. inside the head) get a low validity
// and are skipped by the lighting's interpolation. One workgroup per probe, one thread per ray.
layout(local_size_x = PROBE_RAYS) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint reset; // 1: no history
	uint pad0, pad1;
} pc;

struct VisRay { // gi_common.glsl; after the trace: o = (radiance, 2 back face / 1)
	vec4 o;
	vec4 d;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer ProbeRays { VisRay rays[]; };
layout(set = 0, binding = 1, std430) restrict buffer ProbeSH { vec4 probe_sh[]; }; // 4 per probe: rgb L00, L1-1, L10, L11; [0].w validity

shared vec3 s_sh[PROBE_RAYS][4];
shared float s_back[PROBE_RAYS];

const float HISTORY = 0.85;

void main() {
	uint probe = gl_WorkGroupID.x;
	uint k = gl_LocalInvocationID.x;
	VisRay r = rays[probe * uint(PROBE_RAYS) + k];
	vec3 L = max(r.o.xyz, vec3(0.0));
	vec3 d = r.d.xyz;
	const float w = 4.0 * PI / float(PROBE_RAYS);
	s_sh[k][0] = L * (0.282095 * w);
	s_sh[k][1] = L * (0.488603 * d.y * w);
	s_sh[k][2] = L * (0.488603 * d.z * w);
	s_sh[k][3] = L * (0.488603 * d.x * w);
	s_back[k] = r.o.w > 1.5 ? 1.0 : 0.0;
	barrier();
	for (uint s = uint(PROBE_RAYS) / 2u; s > 0u; s >>= 1u) {
		if (k < s) {
			for (int c = 0; c < 4; c++) {
				s_sh[k][c] += s_sh[k + s][c];
			}
			s_back[k] += s_back[k + s];
		}
		barrier();
	}
	if (k < 4u) {
		float valid = 1.0 - clamp((s_back[0] / float(PROBE_RAYS) - 0.1) * 4.0, 0.0, 1.0);
		vec4 cur = vec4(s_sh[0][k], k == 0u ? valid : 0.0);
		uint idx = probe * 4u + k;
		probe_sh[idx] = pc.reset != 0u ? cur : mix(cur, probe_sh[idx], HISTORY);
	}
}
