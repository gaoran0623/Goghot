// Short-range AO, ray setup (tier A only; Lumen-style short range AO, adaptive like Fast-SDF-AO).
// Screen probes are 16 px apart: contact shadows and narrow gaps between them are lost. One short
// visibility ray per half-resolution texel (cosine around the pixel normal) fills that in; its length
// is a few probe spacings at the pixel's depth, so it only adds what the probes cannot resolve. A
// texel whose reprojected history is converged (>= stable frames) traces on one frame in four.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D normal_tex;
layout(set = 0, binding = 3) uniform sampler2D ao_prev; // r = AO, g = history frames
layout(set = 0, binding = 4) uniform sampler2D aux_prev; // view normal, linear depth (gi_temporal.glsl)
layout(set = 0, binding = 5, std430) restrict writeonly buffer AORays { AORay ao_rays[]; };
layout(set = 0, binding = 6) uniform sampler2D velocity_tex; // this frame's motion vectors (object_motion)

void main() {
	ivec2 hp = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(hp, fr.ao_grid.xy))) {
		return;
	}
	uint idx = uint(hp.x + hp.y * fr.ao_grid.x);
	AORay none;
	none.o = vec4(0.0);
	none.d = vec4(0.0, 0.0, 0.0, -1.0);
	ivec2 pix = ao_pixel(hp);
	float depth = texelFetch(depth_tex, pix, 0).r;
	if (depth <= 0.0) {
		ao_rays[idx] = none;
		return;
	}
	vec2 uv = (vec2(pix) + 0.5) / vec2(fr.size);
	vec3 p = view_from_depth(uv, depth);
	vec3 n = decode_normal(texelFetch(normal_tex, pix, 0));

	// History frames at the reprojected position (validated like the GI history).
	float frames = ao_history(p, n, uv, ao_prev, aux_prev, velocity_tex).g;
	if (frames >= fr.ao_params.z && ((hash_u(idx) + uint(fr.frame)) & 3u) != 0u) {
		ao_rays[idx] = none; // converged: trace one frame in four
		return;
	}
	float lin = -p.z;
	float pixel_size = 2.0 * lin / (abs(fr.proj[1][1]) * float(fr.size.y));
	float len = clamp(fr.ao_params.y * float(fr.spacing) * pixel_size, 0.03, 1.5);
	vec3 nw = normalize(mat3(fr.view_to_world) * n);
	vec3 pw = (fr.view_to_world * vec4(p, 1.0)).xyz;
	uint seed = hash_u(idx * 9781u + uint(fr.frame) * 6271u);
	vec3 t, b;
	probe_world_frame(nw, t, b);
	vec3 dir = dir_from_u(vec2(hash_f(seed), hash_f(seed + 1u)), nw, t, b);
	AORay r;
	r.o = vec4(pw + nw * max(0.002, lin * 1e-3), len);
	r.d = vec4(dir, -1.0);
	ao_rays[idx] = r;
}
