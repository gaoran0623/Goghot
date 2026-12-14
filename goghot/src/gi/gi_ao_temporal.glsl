// Short-range AO, temporal accumulation (half resolution): reprojected history (validated like the
// GI history) blended with this frame's visibility sample, 1/count with the count capped. Texels
// that traced no ray this frame keep their history.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 1) uniform sampler2D depth_tex;
layout(set = 0, binding = 2) uniform sampler2D normal_tex;
layout(set = 0, binding = 3) uniform sampler2D ao_prev;
layout(set = 0, binding = 4) uniform sampler2D aux_prev;
layout(set = 0, binding = 5, std430) restrict readonly buffer AORays { AORay ao_rays[]; };
layout(rgba16f, set = 0, binding = 6) uniform restrict writeonly image2D ao_cur; // r AO, g frames, b linear depth
layout(set = 0, binding = 7) uniform sampler2D velocity_tex; // this frame's motion vectors (object_motion)

void main() {
	ivec2 hp = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(hp, fr.ao_grid.xy))) {
		return;
	}
	uint idx = uint(hp.x + hp.y * fr.ao_grid.x);
	ivec2 pix = ao_pixel(hp);
	float depth = texelFetch(depth_tex, pix, 0).r;
	if (depth <= 0.0) {
		imageStore(ao_cur, hp, vec4(1.0, 0.0, -1.0, 0.0));
		return;
	}
	vec2 uv = (vec2(pix) + 0.5) / vec2(fr.size);
	vec3 p = view_from_depth(uv, depth);
	vec3 n = decode_normal(texelFetch(normal_tex, pix, 0));
	vec2 hist = ao_history(p, n, uv, ao_prev, aux_prev, velocity_tex);
	float s = ao_rays[idx].o.w > 0.0 ? ao_rays[idx].d.w : -1.0;
	vec2 result = hist;
	if (s >= 0.0) {
		float count = min(hist.g + 1.0, fr.ao_params.w);
		result = vec2(mix(hist.r, s, 1.0 / count), count);
	}
	imageStore(ao_cur, hp, vec4(result, -p.z, 0.0));
}
