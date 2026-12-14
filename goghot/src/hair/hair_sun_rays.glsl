// Shadow rays toward the sun from every drawn strand point, traced by Goghot GI's hardware ray tracing
// (GoghotScreenProbeGI.trace_visibility): the scene's shadow on the hair. One thread per point.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint pad0, pad1, pad2;
} pc;

struct VisRay { // gi_common.glsl
	vec4 o; // xyz origin, w: length (< 0: no ray, 0: to the sky)
	vec4 d; // xyz direction, w: result (fraction of light passed)
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer PointInfo { uint pinfo[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer WorldPoints { vec4 world_pts[]; };
layout(set = 0, binding = 3, std430) restrict writeonly buffer VisRays { VisRay vis_rays[]; };

void main() {
	HairParams h = hairs[pc.hair];
	uint i = gl_GlobalInvocationID.x;
	if (i >= h.info.x) {
		return;
	}
	VisRay r;
	r.d = vec4(normalize(h.sun_dir.xyz), 1.0);
	r.o = vec4(world_pts[i].xyz + r.d.xyz * SUN_RAY_OFFSET, 0.0);
	if (lod_fade(pinfo[i], h) <= 0.0 || h.sun_dir.w <= 0.0) {
		r.o.w = -1.0;
	}
	vis_rays[i] = r;
}
