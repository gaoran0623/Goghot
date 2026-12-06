// Strand points to world space + splat the fiber density into the hair's voxel grid. One thread per point.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint pad0, pad1, pad2; // pad0: guide point count
} pc;

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer LocalPoints { vec4 local_pts[]; }; // xyz, w: width (m)
layout(set = 0, binding = 2, std430) restrict readonly buffer PointInfo { uint pinfo[]; };
layout(set = 0, binding = 3, std430) restrict writeonly buffer WorldPoints { vec4 world_pts[]; }; // xyz, w: width (m)
layout(set = 0, binding = 4, std430) restrict buffer Density { uint density[]; };

void main() {
	HairParams h = hairs[pc.hair];
	uint i = gl_GlobalInvocationID.x;
	if (i >= pc.pad0) { // guide points
		return;
	}
	vec4 lp = local_pts[i];
	vec3 p = (h.xform * vec4(lp.xyz, 1.0)).xyz;
	float scale = length(h.xform[0].xyz);
	float width = lp.w * scale * h.shape.w;
	world_pts[i] = vec4(p, width);

	// Fiber projected area in this voxel / voxel cross section = expected fibers crossed per voxel step.
	uint info = pinfo[i];
	if ((info & PINFO_LAST) != 0u) {
		return;
	}
	vec3 q = (h.xform * vec4(local_pts[i + 1].xyz, 1.0)).xyz;
	float vs = h.vox_origin.w;
	float amount = width * h.lod.y * lod_fade(info, h) * length(q - p) / (vs * vs);
	ivec3 v = voxel_of(0.5 * (p + q), h);
	if (voxel_inside(v)) {
		atomicAdd(density[voxel_index(v)], uint(amount * DENSITY_SCALE + 0.5));
	}
}
