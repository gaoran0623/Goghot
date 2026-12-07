// Strand points to world space + splat the fiber density into the hair's voxel grid. One thread per point.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint pad0, pad1, pad2; // pad0: guide point count, pad1: XFORM_*
} pc;

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer LocalPoints { vec4 local_pts[]; }; // xyz, w: width (m)
layout(set = 0, binding = 2, std430) restrict readonly buffer PointInfo { uint pinfo[]; };
layout(set = 0, binding = 3, std430) restrict buffer WorldPoints { vec4 world_pts[]; }; // xyz, w: width (m); XFORM_POSE: the animated pose
layout(set = 0, binding = 4, std430) restrict buffer Density { uint density[]; };
layout(set = 0, binding = 5, std430) restrict readonly buffer StrandOf { uint strand_of[]; }; // HAIR_SCALP: guide strand of each point
layout(set = 0, binding = 6, std430) restrict readonly buffer StrandFrames { mat4 strand_frames[]; }; // HAIR_SCALP: root triangle frame -> world

#define XFORM_POSE 1u // simulated hair: only write the animated pose (hair_sim.glsl input)
#define XFORM_SPLAT 2u // simulated hair: only splat the density of the simulated points (world_pts)

void main() {
	HairParams h = hairs[pc.hair];
	uint i = gl_GlobalInvocationID.x;
	if (i >= pc.pad0) { // guide points
		return;
	}
	if (pc.pad1 == XFORM_SPLAT) {
		uint info = pinfo[i];
		if ((info & PINFO_LAST) != 0u) {
			return;
		}
		vec4 p = world_pts[i];
		vec3 q = world_pts[i + 1].xyz;
		float vs = h.vox_origin.w;
		float amount = p.w * h.lod.y * lod_fade(info, h) * length(q - p.xyz) / (vs * vs);
		ivec3 v = voxel_of(0.5 * (p.xyz + q), h);
		if (voxel_inside(v)) {
			atomicAdd(density[voxel_index(v)], uint(amount * DENSITY_SCALE + 0.5));
		}
		return;
	}
	vec4 lp = local_pts[i];
	// Scalp bound: local positions are in the root triangle's frame.
	bool bound = (h.info.w & HAIR_SCALP) != 0u;
	vec3 p = ((bound ? strand_frames[strand_of[i]] : h.xform) * vec4(lp.xyz, 1.0)).xyz;
	float scale = length(h.xform[0].xyz);
	float width = lp.w * scale * h.shape.w;
	world_pts[i] = vec4(p, width);
	if (pc.pad1 == XFORM_POSE) {
		return;
	}

	// Fiber projected area in this voxel / voxel cross section = expected fibers crossed per voxel step.
	uint info = pinfo[i];
	if ((info & PINFO_LAST) != 0u) {
		return;
	}
	vec3 q = ((bound ? strand_frames[strand_of[i]] : h.xform) * vec4(local_pts[i + 1].xyz, 1.0)).xyz;
	float vs = h.vox_origin.w;
	float amount = width * h.lod.y * lod_fade(info, h) * length(q - p) / (vs * vs);
	ivec3 v = voxel_of(0.5 * (p + q), h);
	if (voxel_inside(v)) {
		atomicAdd(density[voxel_index(v)], uint(amount * DENSITY_SCALE + 0.5));
	}
}
