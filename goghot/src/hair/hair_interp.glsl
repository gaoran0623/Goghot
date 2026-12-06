// Child strands interpolated from the guide strands (already in world space, later simulated), + density splat.
// One thread per child point. A child blends three neighboring guides with fixed barycentric weights; where
// those guides part ways (a parting, separate clumps) it follows one guide at a fixed offset instead.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint child_points;
	uint guide_points;
	uint pad;
} pc;

struct Child {
	uvec4 guides; // xyz: guide strands, w: first point (global point index)
	vec4 weights; // xyz: barycentric weights, w: 1 = follow guide x at `offset`
	vec4 offset; // xyz: root offset from guide x (hair local space), w: unused
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer GuideStrands { uvec2 guide_strands[]; }; // first point, count
layout(set = 0, binding = 2, std430) restrict readonly buffer Children { Child children[]; };
layout(set = 0, binding = 3, std430) restrict readonly buffer ChildOf { uint child_of[]; }; // child of each child point
layout(set = 0, binding = 4, std430) restrict buffer WorldPoints { vec4 world_pts[]; };
layout(set = 0, binding = 5, std430) restrict buffer Density { uint density[]; };
layout(set = 0, binding = 6, std430) restrict readonly buffer PointInfo { uint pinfo[]; };

vec4 guide_at(uint g, float t) {
	uvec2 gs = guide_strands[g];
	float f = t * float(gs.y - 1u);
	uint i0 = min(uint(f), gs.y - 2u);
	return mix(world_pts[gs.x + i0], world_pts[gs.x + i0 + 1u], f - float(i0));
}

vec4 child_point(Child c, uint k, uint n, mat3 basis) {
	float t = float(k) / float(n - 1u);
	if (c.weights.w > 0.5) {
		vec4 g = guide_at(c.guides.x, t);
		return vec4(g.xyz + basis * c.offset.xyz * (1.0 - 0.5 * t), g.w);
	}
	vec4 a = guide_at(c.guides.x, t);
	vec4 b = guide_at(c.guides.y, t);
	vec4 d = guide_at(c.guides.z, t);
	return vec4(a.xyz * c.weights.x + b.xyz * c.weights.y + d.xyz * c.weights.z, a.w);
}

void main() {
	uint ci = gl_GlobalInvocationID.x;
	if (ci >= pc.child_points) {
		return;
	}
	HairParams h = hairs[pc.hair];
	uint p = pc.guide_points + ci;
	float fade = lod_fade(pinfo[p], h);
	if (fade <= 0.0) {
		return; // dropped by the distance LOD
	}
	Child c = children[child_of[ci]];
	uint n = guide_strands[c.guides.x].y;
	uint k = p - c.guides.w;
	mat3 basis = mat3(h.xform);
	vec4 here = child_point(c, k, n, basis);
	world_pts[p] = here;
	if (k + 1u >= n) {
		return;
	}
	vec3 q = child_point(c, k + 1u, n, basis).xyz;
	float vs = h.vox_origin.w;
	float amount = here.w * h.lod.y * fade * length(q - here.xyz) / (vs * vs);
	ivec3 v = voxel_of(0.5 * (here.xyz + q), h);
	if (voxel_inside(v)) {
		atomicAdd(density[voxel_index(v)], uint(amount * DENSITY_SCALE + 0.5));
	}
}
