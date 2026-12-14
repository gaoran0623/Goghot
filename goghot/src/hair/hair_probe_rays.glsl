// GI probes of the hair (PROBE_RES^3 over its voxel grid): PROBE_RAYS directions per probe (spherical
// Fibonacci, randomly rotated every frame), traced by Goghot GI's hardware ray tracing (trace_radiance).
// One thread per ray.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint frame;
	uint pad0, pad1;
} pc;

struct VisRay { // gi_common.glsl
	vec4 o;
	vec4 d;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict writeonly buffer ProbeRays { VisRay rays[]; };

uint hash_u(uint x) {
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

float hash_f(uint x) {
	return float(hash_u(x) >> 8) / 16777216.0;
}

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= uint(PROBE_RES * PROBE_RES * PROBE_RES * PROBE_RAYS)) {
		return;
	}
	HairParams h = hairs[pc.hair];
	uint probe = i / uint(PROBE_RAYS);
	uint k = i % uint(PROBE_RAYS);
	// Spherical Fibonacci direction k.
	float z = 1.0 - (2.0 * float(k) + 1.0) / float(PROBE_RAYS);
	float phi = 2.39996323 * float(k);
	vec3 d = vec3(sqrt(max(0.0, 1.0 - z * z)) * vec2(cos(phi), sin(phi)), z);
	// Random rotation per frame (same for all probes): uniform unit quaternion.
	uint seed = hash_u(pc.frame * 747796405u + 1u);
	float u1 = hash_f(seed), u2 = hash_f(seed + 1u), u3 = hash_f(seed + 2u);
	vec4 q = vec4(sqrt(1.0 - u1) * sin(2.0 * PI * u2), sqrt(1.0 - u1) * cos(2.0 * PI * u2), sqrt(u1) * sin(2.0 * PI * u3), sqrt(u1) * cos(2.0 * PI * u3));
	d = d + 2.0 * cross(q.xyz, cross(q.xyz, d) + q.w * d);
	VisRay r;
	r.o = vec4(probe_center(probe, h), 0.0);
	r.d = vec4(normalize(d), -1.0);
	rays[i] = r;
}
