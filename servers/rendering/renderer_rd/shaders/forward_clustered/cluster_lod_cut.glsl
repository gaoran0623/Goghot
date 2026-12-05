#[compute]

#version 450

#VERSION_DEFINES

// Picks the cut of a surface's cluster LOD hierarchy for one view and compacts the chosen clusters'
// indices into an index buffer drawn indirectly. One workgroup per cluster.
// A cluster is drawn when projected(own) <= threshold < projected(parent); neighbours compute the
// same value for the group they share, so the cut has no cracks.

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct Cluster {
	vec4 own_sphere;
	vec4 parent_sphere;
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
}
draw_args;

layout(push_constant, std430) uniform Params {
	vec3 view; // Mesh space.
	float threshold;
	uint cluster_count;
	uint groups_x;
	uint max_index_count;
	uint pad;
}
params;

shared uint offset;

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
	if (gl_LocalInvocationIndex == 0) {
		offset = atomicAdd(draw_args.index_count, c.index_count);
	}
	barrier();
	uint base = offset;
	for (uint i = gl_LocalInvocationIndex; i < c.index_count; i += 64) {
		if (base + i < params.max_index_count) {
			cut_indices.data[base + i] = source_indices.data[c.first_index + i];
		}
	}
}
