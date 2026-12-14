#[compute]

#version 450

#VERSION_DEFINES

// Picks the cut of a surface's cluster LOD hierarchy for one view: one thread per cluster, and every
// chosen cluster becomes an indexed indirect draw of its own index range. A cluster is chosen when
// projected(own) <= threshold < projected(parent); neighbours compute the same value for the group
// they share, so the cut has no cracks. The chosen clusters inside the frustum (and, for camera passes,
// not facing away) also go to a second, culled draw list.
// Shadow passes pass a minimum distance (directional) or a scale of the distance to the light (spot / omni):
// errors below a shadow texel are always fine there.
// Streamed surfaces: a cluster's page must be resident; where the finer group it would give way to is not,
// the cluster stays and requests that group's page. first_index is then within the page's pool slot.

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

struct DrawCommand {
	uint index_count;
	uint instance_count;
	uint first_index;
	int vertex_offset;
	uint first_instance;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Clusters {
	Cluster data[];
}
clusters;

// All chosen clusters, then (from cluster_count on) the culled ones; a shadow pass list has only the culled ones, from 0.
layout(set = 0, binding = 1, std430) restrict writeonly buffer Draws {
	DrawCommand data[];
}
draws;

layout(set = 0, binding = 2, std430) restrict buffer DrawCounts {
	uint draw_count;
	uint culled_draw_count;
}
draw_counts;

// Streaming (FLAG_STREAMING): per cluster the page of its group and the page of the finer group it replaces.
layout(set = 0, binding = 3, std430) restrict readonly buffer ClusterPages {
	uvec2 data[];
}
cluster_pages;

layout(set = 0, binding = 4, std430) restrict readonly buffer PageTable {
	uint data[]; // Pool slot of each page, PAGE_NONE when not resident.
}
page_table;

layout(set = 0, binding = 5, std430) restrict buffer Requests {
	uint data[]; // Per page: request priority (float bits, how far the error is over the threshold), used.
}
requests;

#define PAGE_NONE 0xFFFFFFFFu
#define SLOT_INDICES 12288u // MeshStorage::ClusterStream::SLOT_INDICES

#define FLAG_FRUSTUM 1
#define FLAG_CONE 2
#define FLAG_CULLED_ONLY 4 // Shadow pass cut: only the culled list.
#define FLAG_STREAMING 8

layout(push_constant, std430) uniform Params {
	vec3 view; // Mesh space.
	float threshold;
	uint cluster_count; // Tested: the coarsest ones (sorted by parent error), the others cannot be chosen.
	uint groups_x;
	uint culled_base; // Where the culled list starts (all clusters).
	uint flags;
	vec3 cull_view; // Mesh space camera of the culled list.
	float min_distance; // Distances below count as this: errors under threshold * min_distance are always fine (shadow texel).
	vec4 planes[4]; // Mesh space side planes of the frustum, normals pointing out.
	vec3 light_view; // Spot / omni shadow passes: the light, mesh space.
	float light_scale; // Distances count as at least light_scale * distance to the light (error under a shadow texel), 0: off.
}
params;

float projected(vec4 sphere, float error) {
	if (error <= 0.0) {
		return 0.0;
	}
	float d = max(distance(params.view, sphere.xyz) - sphere.w, params.min_distance);
	d = max(d, params.light_scale * (distance(params.light_view, sphere.xyz) - sphere.w));
	return d > 0.0 ? error / d : 3.0e38;
}

void main() {
	uint cluster = (gl_WorkGroupID.y * params.groups_x + gl_WorkGroupID.x) * 64 + gl_LocalInvocationIndex;
	if (cluster >= params.cluster_count) {
		return;
	}
	Cluster c = clusters.data[cluster];
	if (projected(c.parent_sphere, c.parent_error) <= params.threshold) {
		return;
	}
	float own = projected(c.own_sphere, c.own_error);
	uint first_index = c.first_index;
	uvec2 pages = uvec2(PAGE_NONE);
	if (bool(params.flags & FLAG_STREAMING)) {
		pages = cluster_pages.data[cluster];
		uint slot = page_table.data[pages.x];
		if (slot == PAGE_NONE) {
			return;
		}
		if (own > params.threshold && pages.y != PAGE_NONE && page_table.data[pages.y] != PAGE_NONE) {
			return; // The finer group is drawn.
		}
		first_index += slot * SLOT_INDICES;
	} else if (own > params.threshold) {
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
	bool in_frustum = visible;
	if (visible && bool(params.flags & FLAG_CONE)) {
		// Every triangle faces away from the camera (the sphere encloses them all).
		vec3 to_center = c.own_sphere.xyz - params.cull_view;
		if (dot(to_center, c.cone.xyz) >= c.cone.w * length(to_center) + c.own_sphere.w) {
			visible = false;
		}
	}

	if (in_frustum && bool(params.flags & FLAG_STREAMING)) {
		// Only what is in the view asks for pages and keeps them (also back-facing clusters: their finer
		// clusters may face the view).
		requests.data[pages.x * 2 + 1] = 1;
		if (own > params.threshold && pages.y != PAGE_NONE) {
			atomicMax(requests.data[pages.y * 2], floatBitsToUint(min(own / params.threshold, 1.0e30)));
		}
	}

	DrawCommand draw;
	draw.index_count = c.index_count;
	draw.instance_count = 1;
	draw.first_index = first_index;
	draw.vertex_offset = 0;
	draw.first_instance = first_index / 3; // Triangle base: the visibility buffer stores triangles of the index buffer.
	uint culled_base = 0;
	if (!bool(params.flags & FLAG_CULLED_ONLY)) {
		draws.data[atomicAdd(draw_counts.draw_count, 1)] = draw;
		culled_base = params.culled_base;
	}
	if (visible) {
		draws.data[culled_base + atomicAdd(draw_counts.culled_draw_count, 1)] = draw;
	}
}
