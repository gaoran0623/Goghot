#[compute]

#version 450

#VERSION_DEFINES

// Picks the cut of a surface's cluster LOD hierarchy for one view and compacts the chosen clusters'
// indices into an index buffer drawn indirectly (all passes), and the ones inside the camera frustum
// and not facing away into a second one (camera passes). One workgroup per cluster.
// A cluster is drawn when projected(own) <= threshold < projected(parent); neighbours compute the
// same value for the group they share, so the cut has no cracks.

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct Cluster {
	vec4 own_sphere;
	vec4 parent_sphere;
	vec4 cone; // Axis, cutoff (1: never back-facing).
	float own_error;
	float parent_error;
	uint first_index;
	uint index_count;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Clusters {
	Cluster data[];
}
clusters;

layout(set = 0, binding = 1, std430) restrict readonly buffer SourceIndices {
	uint data[];
}
source_indices;

layout(set = 0, binding = 2, std430) restrict writeonly buffer CutIndices {
	uint data[];
}
cut_indices;

layout(set = 0, binding = 3, std430) restrict buffer DrawArgs {
	uint index_count;
	uint instance_count;
	uint first_index;
	int vertex_offset;
	uint first_instance;
	uint culled_index_count;
	uint culled_instance_count;
	uint culled_first_index;
	int culled_vertex_offset;
	uint culled_first_instance;
}
draw_args;

layout(set = 0, binding = 4, std430) restrict writeonly buffer CulledIndices {
	uint data[];
}
culled_indices;

#define FLAG_FRUSTUM 1
#define FLAG_CONE 2

layout(push_constant, std430) uniform Params {
	vec3 view; // Mesh space.
	float threshold;
	uint cluster_count;
	uint groups_x;
	uint max_index_count;
	uint flags;
	vec3 cull_view; // Mesh space camera of the culled cut.
	float pad;
	vec4 planes[4]; // Mesh space side planes of the frustum, normals pointing out.
}
params;

shared uint offset;
shared uint culled_offset;

float projected(vec4 sphere, float error) {
	if (error <= 0.0) {
		return 0.0;
	}
	float d = distance(params.view, sphere.xyz) - sphere.w;
	return d > 0.0 ? error / d : 3.0e38;
}

void main() {
	uint cluster = gl_WorkGroupID.y * params.groups_x + gl_WorkGroupID.x;
	if (cluster >= params.cluster_count) {
		return;
	}
	Cluster c = clusters.data[cluster];
	if (projected(c.own_sphere, c.own_error) > params.threshold || projected(c.parent_sphere, c.parent_error) <= params.threshold) {
		return;
	}
	bool visible = true;
	if (bool(params.flags & FLAG_FRUSTUM)) {
		for (int i = 0; i < 4; i++) {
			if (dot(params.planes[i].xyz, c.own_sphere.xyz) - params.planes[i].w > c.own_sphere.w) {
				visible = false;
			}
		}
	}
	if (visible && bool(params.flags & FLAG_CONE)) {
		// Every triangle faces away from the camera (the sphere encloses them all).
		vec3 to_center = c.own_sphere.xyz - params.cull_view;
		if (dot(to_center, c.cone.xyz) >= c.cone.w * length(to_center) + c.own_sphere.w) {
			visible = false;
		}
	}

	if (gl_LocalInvocationIndex == 0) {
		offset = atomicAdd(draw_args.index_count, c.index_count);
		culled_offset = visible ? atomicAdd(draw_args.culled_index_count, c.index_count) : 0;
	}
	barrier();
	uint base = offset;
	uint culled_base = culled_offset;
	for (uint i = gl_LocalInvocationIndex; i < c.index_count; i += 64) {
		uint index = source_indices.data[c.first_index + i];
		if (base + i < params.max_index_count) {
			cut_indices.data[base + i] = index;
		}
		if (visible && culled_base + i < params.max_index_count) {
			culled_indices.data[culled_base + i] = index;
		}
	}
}
