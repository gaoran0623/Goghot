/**************************************************************************/
/*  mesh_cluster_lod.cpp                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "mesh_cluster_lod.h"

#include "core/object/class_db.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "scene/resources/mesh.h"
#include "servers/rendering/rendering_server.h"

#include <thirdparty/meshoptimizer/meshoptimizer.h>

#include <cfloat>

namespace {

constexpr int GROUP_SIZE = 8; // clusters per group (Nanite: 8 -> about 4 after halving)
constexpr float STUCK_RATIO = 0.85f; // a group that keeps more than this after simplification stays a root
constexpr float NORMAL_WEIGHT = 0.5f;
constexpr int MAX_LEVELS = 32;

struct BuildCluster {
	LocalVector<uint32_t> indices;
	float sphere[4] = {};
	float error = 0.0f;
	float cone[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
	float parent_sphere[4] = {};
	float parent_error = MeshClusterLOD::ROOT_ERROR;
	int level = 0;
	int group = -1;
};

struct Builder {
	const float *positions = nullptr;
	uint32_t vertex_count = 0;
	uint32_t max_triangles = 128;
	LocalVector<BuildCluster> clusters;
	LocalVector<uint32_t> local_of; // scratch: mesh vertex -> local vertex, UINT32_MAX when unused

	// Splits a triangle list into clusters (meshlets). p_sphere / p_error: the group's, or null for
	// level 0 (each cluster's own bounds, error 0).
	void make_clusters(const uint32_t *p_indices, size_t p_count, int p_level, const float *p_sphere, float p_error, LocalVector<uint32_t> &r_ids) {
		// Compact to the vertices used, so the clusterizer does not walk the whole mesh for each group.
		LocalVector<uint32_t> verts;
		LocalVector<uint32_t> local;
		local.resize(p_count);
		for (size_t i = 0; i < p_count; i++) {
			const uint32_t v = p_indices[i];
			if (local_of[v] == UINT32_MAX) {
				local_of[v] = verts.size();
				verts.push_back(v);
			}
			local[i] = local_of[v];
		}
		LocalVector<float> pos;
		pos.resize(verts.size() * 3);
		for (uint32_t i = 0; i < verts.size(); i++) {
			pos[i * 3 + 0] = positions[verts[i] * 3 + 0];
			pos[i * 3 + 1] = positions[verts[i] * 3 + 1];
			pos[i * 3 + 2] = positions[verts[i] * 3 + 2];
			local_of[verts[i]] = UINT32_MAX;
		}

		const size_t max_vertices = 255;
		const size_t bound = meshopt_buildMeshletsBound(p_count, max_vertices, max_triangles);
		LocalVector<meshopt_Meshlet> meshlets;
		meshlets.resize(bound);
		LocalVector<uint32_t> meshlet_vertices;
		meshlet_vertices.resize(p_count);
		LocalVector<uint8_t> meshlet_triangles;
		meshlet_triangles.resize(p_count);
		const size_t n = meshopt_buildMeshlets(meshlets.ptr(), meshlet_vertices.ptr(), meshlet_triangles.ptr(), local.ptr(), p_count,
				pos.ptr(), verts.size(), sizeof(float) * 3, max_vertices, max_triangles, 0.25f);

		for (size_t m = 0; m < n; m++) {
			const meshopt_Meshlet &ml = meshlets[m];
			const meshopt_Bounds b = meshopt_computeMeshletBounds(&meshlet_vertices[ml.vertex_offset], &meshlet_triangles[ml.triangle_offset],
					ml.triangle_count, pos.ptr(), verts.size(), sizeof(float) * 3);
			BuildCluster c;
			c.level = p_level;
			c.indices.resize(ml.triangle_count * 3);
			for (uint32_t t = 0; t < ml.triangle_count * 3; t++) {
				c.indices[t] = verts[meshlet_vertices[ml.vertex_offset + meshlet_triangles[ml.triangle_offset + t]]];
			}
			if (p_sphere) {
				for (int k = 0; k < 4; k++) {
					c.sphere[k] = p_sphere[k];
				}
				c.error = p_error;
			} else {
				c.sphere[0] = b.center[0];
				c.sphere[1] = b.center[1];
				c.sphere[2] = b.center[2];
				c.sphere[3] = b.radius;
				c.error = 0.0f;
			}
			c.cone[0] = b.cone_axis[0];
			c.cone[1] = b.cone_axis[1];
			c.cone[2] = b.cone_axis[2];
			c.cone[3] = b.cone_cutoff;
			r_ids.push_back(clusters.size());
			clusters.push_back(c);
		}
	}
};

} // namespace

Ref<MeshClusterLOD> MeshClusterLOD::build(const Ref<Mesh> &p_mesh, int p_surface, int p_max_triangles) {
	ERR_FAIL_COND_V(p_mesh.is_null(), Ref<MeshClusterLOD>());
	ERR_FAIL_INDEX_V(p_surface, p_mesh->get_surface_count(), Ref<MeshClusterLOD>());
	ERR_FAIL_COND_V_MSG(p_mesh->surface_get_primitive_type(p_surface) != Mesh::PRIMITIVE_TRIANGLES, Ref<MeshClusterLOD>(), "Only triangle surfaces can have a cluster LOD.");
	ERR_FAIL_COND_V(p_max_triangles < 16 || p_max_triangles > 512, Ref<MeshClusterLOD>());

	const Array arrays = p_mesh->surface_get_arrays(p_surface);
	const PackedVector3Array verts = arrays[Mesh::ARRAY_VERTEX];
	const PackedVector3Array normals = arrays[Mesh::ARRAY_NORMAL];
	PackedInt32Array src_indices = arrays[Mesh::ARRAY_INDEX];
	const uint32_t vertex_count = verts.size();
	ERR_FAIL_COND_V(vertex_count < 3, Ref<MeshClusterLOD>());
	if (src_indices.is_empty()) {
		src_indices.resize(vertex_count - vertex_count % 3);
		for (int i = 0; i < src_indices.size(); i++) {
			src_indices.write[i] = i;
		}
	}
	ERR_FAIL_COND_V(src_indices.size() % 3 != 0, Ref<MeshClusterLOD>());

	LocalVector<float> positions;
	positions.resize(vertex_count * 3);
	for (uint32_t i = 0; i < vertex_count; i++) {
		positions[i * 3 + 0] = verts[i].x;
		positions[i * 3 + 1] = verts[i].y;
		positions[i * 3 + 2] = verts[i].z;
	}
	const bool has_normals = normals.size() == int(vertex_count);
	LocalVector<float> attributes;
	if (has_normals) {
		attributes.resize(vertex_count * 3);
		for (uint32_t i = 0; i < vertex_count; i++) {
			attributes[i * 3 + 0] = normals[i].x;
			attributes[i * 3 + 1] = normals[i].y;
			attributes[i * 3 + 2] = normals[i].z;
		}
	}
	const float attribute_weights[3] = { NORMAL_WEIGHT, NORMAL_WEIGHT, NORMAL_WEIGHT };

	// Vertices split for attribute seams share a position: borders between groups are found by position.
	LocalVector<uint32_t> remap;
	remap.resize(vertex_count);
	meshopt_generatePositionRemap(remap.ptr(), positions.ptr(), vertex_count, sizeof(float) * 3);

	Builder b;
	b.positions = positions.ptr();
	b.vertex_count = vertex_count;
	b.max_triangles = p_max_triangles;
	b.local_of.resize(vertex_count);
	for (uint32_t i = 0; i < vertex_count; i++) {
		b.local_of[i] = UINT32_MAX;
	}

	LocalVector<uint32_t> idx;
	idx.resize(src_indices.size());
	for (int i = 0; i < src_indices.size(); i++) {
		ERR_FAIL_INDEX_V(src_indices[i], int(vertex_count), Ref<MeshClusterLOD>());
		idx[i] = src_indices[i];
	}
	LocalVector<uint32_t> pending;
	b.make_clusters(idx.ptr(), idx.size(), 0, nullptr, 0.0f, pending);

	LocalVector<int32_t> owner; // per position: the group that uses it, -2 when used by more than one
	owner.resize(vertex_count);
	for (uint32_t i = 0; i < vertex_count; i++) {
		owner[i] = -1;
	}
	LocalVector<uint8_t> lock;
	lock.resize(vertex_count);
	memset(lock.ptr(), 0, vertex_count);
	// Per position: used by a cluster that stays a root (its group could not be simplified). Those
	// clusters are drawn at every coarser cut, so their positions never move again.
	LocalVector<uint8_t> frozen;
	frozen.resize(vertex_count);
	memset(frozen.ptr(), 0, vertex_count);

	int level = 0;
	int group_count = 0;
	while (pending.size() > 1 && level < MAX_LEVELS) {
		// Group neighbouring clusters (adjacency through shared positions, then proximity).
		LocalVector<uint32_t> cluster_indices;
		LocalVector<uint32_t> cluster_counts;
		for (uint32_t id : pending) {
			for (uint32_t v : b.clusters[id].indices) {
				cluster_indices.push_back(remap[v]);
			}
			cluster_counts.push_back(b.clusters[id].indices.size());
		}
		LocalVector<uint32_t> part;
		part.resize(pending.size());
		const size_t group_total = meshopt_partitionClusters(part.ptr(), cluster_indices.ptr(), cluster_indices.size(), cluster_counts.ptr(), pending.size(),
				positions.ptr(), vertex_count, sizeof(float) * 3, GROUP_SIZE);
		LocalVector<LocalVector<uint32_t>> groups;
		groups.resize(group_total);
		for (uint32_t k = 0; k < pending.size(); k++) {
			groups[part[k]].push_back(pending[k]);
		}

		// Positions used by more than one group: the group borders, which stay where they are.
		for (uint32_t g = 0; g < groups.size(); g++) {
			for (uint32_t id : groups[g]) {
				for (uint32_t v : b.clusters[id].indices) {
					const uint32_t r = remap[v];
					if (owner[r] == -1) {
						owner[r] = g;
					} else if (owner[r] != int32_t(g)) {
						owner[r] = -2;
					}
				}
			}
		}

		LocalVector<uint32_t> next;
		LocalVector<uint32_t> merged;
		LocalVector<uint32_t> simplified;
		for (uint32_t g = 0; g < groups.size(); g++) {
			merged.clear();
			for (uint32_t id : groups[g]) {
				for (uint32_t v : b.clusters[id].indices) {
					merged.push_back(v);
					lock[v] = (owner[remap[v]] == -2 || frozen[remap[v]]) ? meshopt_SimplifyVertex_Lock : 0;
				}
			}
			simplified.resize(merged.size());
			const size_t target = (merged.size() / 6) * 3;
			float result_error = 0.0f;
			const unsigned int options = meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute;
			size_t n;
			if (has_normals) {
				n = meshopt_simplifyWithAttributes(simplified.ptr(), merged.ptr(), merged.size(), positions.ptr(), vertex_count, sizeof(float) * 3,
						attributes.ptr(), sizeof(float) * 3, attribute_weights, 3, lock.ptr(), target, FLT_MAX, options, &result_error);
			} else {
				n = meshopt_simplifyWithAttributes(simplified.ptr(), merged.ptr(), merged.size(), positions.ptr(), vertex_count, sizeof(float) * 3,
						nullptr, 0, nullptr, 0, lock.ptr(), target, FLT_MAX, options, &result_error);
			}
			for (uint32_t v : merged) {
				lock[v] = 0;
			}
			if (n == 0 || float(n) > float(merged.size()) * STUCK_RATIO) {
				// Cannot get coarser with its border locked: these clusters stay roots.
				for (uint32_t v : merged) {
					frozen[remap[v]] = 1;
				}
				continue;
			}

			// The group's error and sphere enclose its clusters', so the parents' always do.
			float error = result_error;
			LocalVector<float> centers;
			LocalVector<float> radii;
			for (uint32_t id : groups[g]) {
				const BuildCluster &c = b.clusters[id];
				error = MAX(error, c.error);
				centers.push_back(c.sphere[0]);
				centers.push_back(c.sphere[1]);
				centers.push_back(c.sphere[2]);
				radii.push_back(c.sphere[3]);
			}
			const meshopt_Bounds gb = meshopt_computeSphereBounds(centers.ptr(), groups[g].size(), sizeof(float) * 3, radii.ptr(), sizeof(float));
			const float sphere[4] = { gb.center[0], gb.center[1], gb.center[2], gb.radius };
			for (uint32_t id : groups[g]) {
				BuildCluster &c = b.clusters[id];
				for (int k = 0; k < 4; k++) {
					c.parent_sphere[k] = sphere[k];
				}
				c.parent_error = error;
				c.group = group_count;
			}
			group_count++;
			b.make_clusters(simplified.ptr(), n, level + 1, sphere, error, next);
		}

		for (uint32_t id : pending) {
			for (uint32_t v : b.clusters[id].indices) {
				owner[remap[v]] = -1;
			}
		}
		if (next.is_empty()) {
			break;
		}
		pending = next;
		level++;
	}

	Ref<MeshClusterLOD> lod;
	lod.instantiate();
	lod->surface = p_surface;
	lod->vertex_count = vertex_count;
	lod->level_count = level + 1;
	uint32_t total = 0;
	for (const BuildCluster &c : b.clusters) {
		total += c.indices.size();
	}
	lod->indices.resize(total);
	lod->cluster_info.resize(b.clusters.size() * INFO_STRIDE);
	lod->cluster_bounds.resize(b.clusters.size() * BOUNDS_STRIDE);
	int32_t *iw = lod->indices.ptrw();
	int32_t *info = lod->cluster_info.ptrw();
	float *bounds = lod->cluster_bounds.ptrw();
	uint32_t offset = 0;
	for (uint32_t i = 0; i < b.clusters.size(); i++) {
		const BuildCluster &c = b.clusters[i];
		for (uint32_t k = 0; k < c.indices.size(); k++) {
			iw[offset + k] = c.indices[k];
		}
		info[i * INFO_STRIDE + 0] = offset;
		info[i * INFO_STRIDE + 1] = c.indices.size();
		info[i * INFO_STRIDE + 2] = c.level;
		info[i * INFO_STRIDE + 3] = c.group;
		offset += c.indices.size();
		float *o = bounds + i * BOUNDS_STRIDE;
		o[0] = c.sphere[0];
		o[1] = c.sphere[1];
		o[2] = c.sphere[2];
		o[3] = c.sphere[3];
		o[4] = c.error;
		o[5] = c.parent_sphere[0];
		o[6] = c.parent_sphere[1];
		o[7] = c.parent_sphere[2];
		o[8] = c.parent_sphere[3];
		o[9] = c.parent_error;
		o[10] = c.cone[0];
		o[11] = c.cone[1];
		o[12] = c.cone[2];
		o[13] = c.cone[3];
		o[14] = 0.0f;
		o[15] = 0.0f;
	}
	return lod;
}

static float _projected_error(const Vector3 &p_view, const float *p_sphere, float p_error) {
	if (p_error >= MeshClusterLOD::ROOT_ERROR) {
		return Math::INF;
	}
	if (p_error <= 0.0f) {
		return 0.0f;
	}
	const float d = p_view.distance_to(Vector3(p_sphere[0], p_sphere[1], p_sphere[2])) - p_sphere[3];
	return p_error / MAX(d, 1e-6f);
}

PackedInt32Array MeshClusterLOD::get_cut(const Vector3 &p_view_position, float p_threshold) const {
	PackedInt32Array out;
	const int count = get_cluster_count();
	const float *bounds = cluster_bounds.ptr();
	const int32_t *info = cluster_info.ptr();
	const int32_t *src = indices.ptr();
	for (int i = 0; i < count; i++) {
		const float *bd = bounds + i * BOUNDS_STRIDE;
		if (_projected_error(p_view_position, bd, bd[4]) <= p_threshold && _projected_error(p_view_position, bd + 5, bd[9]) > p_threshold) {
			const int from = out.size();
			const int n = info[i * INFO_STRIDE + 1];
			out.resize(from + n);
			memcpy(out.ptrw() + from, src + info[i * INFO_STRIDE + 0], n * sizeof(int32_t));
		}
	}
	return out;
}

int MeshClusterLOD::get_cluster_count() const {
	return MIN(cluster_info.size() / INFO_STRIDE, cluster_bounds.size() / BOUNDS_STRIDE);
}

int MeshClusterLOD::get_level_triangle_count(int p_level) const {
	int tris = 0;
	const int count = get_cluster_count();
	for (int i = 0; i < count; i++) {
		if (cluster_info[i * INFO_STRIDE + 2] == p_level) {
			tris += cluster_info[i * INFO_STRIDE + 1] / 3;
		}
	}
	return tris;
}

int MeshClusterLOD::count_open_edges(const PackedVector3Array &p_vertices, const PackedInt32Array &p_indices) {
	HashMap<Vector3, int> position_id;
	LocalVector<int> id_of;
	id_of.resize(p_vertices.size());
	for (int i = 0; i < p_vertices.size(); i++) {
		HashMap<Vector3, int>::Iterator it = position_id.find(p_vertices[i]);
		if (it) {
			id_of[i] = it->value;
		} else {
			const int id = position_id.size();
			position_id.insert(p_vertices[i], id);
			id_of[i] = id;
		}
	}
	HashMap<uint64_t, int> edges;
	for (int t = 0; t + 2 < p_indices.size(); t += 3) {
		for (int e = 0; e < 3; e++) {
			const int a = p_indices[t + e];
			const int c = p_indices[t + (e + 1) % 3];
			ERR_FAIL_INDEX_V(a, p_vertices.size(), -1);
			ERR_FAIL_INDEX_V(c, p_vertices.size(), -1);
			uint64_t ia = id_of[a];
			uint64_t ic = id_of[c];
			if (ia == ic) {
				continue;
			}
			if (ia > ic) {
				SWAP(ia, ic);
			}
			edges[(ia << 32) | ic] += 1;
		}
	}
	int open = 0;
	for (const KeyValue<uint64_t, int> &kv : edges) {
		if (kv.value == 1) {
			open++;
		}
	}
	return open;
}

void MeshClusterLOD::set_surface(int p_surface) {
	surface = p_surface;
}

int MeshClusterLOD::get_surface() const {
	return surface;
}

void MeshClusterLOD::set_vertex_count(int p_count) {
	vertex_count = p_count;
}

int MeshClusterLOD::get_vertex_count() const {
	return vertex_count;
}

void MeshClusterLOD::set_level_count(int p_count) {
	level_count = p_count;
}

int MeshClusterLOD::get_level_count() const {
	return level_count;
}

void MeshClusterLOD::set_indices(const PackedInt32Array &p_indices) {
	indices = p_indices;
}

PackedInt32Array MeshClusterLOD::get_indices() const {
	return indices;
}

void MeshClusterLOD::set_cluster_info(const PackedInt32Array &p_info) {
	cluster_info = p_info;
}

PackedInt32Array MeshClusterLOD::get_cluster_info() const {
	return cluster_info;
}

void MeshClusterLOD::set_cluster_bounds(const PackedFloat32Array &p_bounds) {
	cluster_bounds = p_bounds;
}

PackedFloat32Array MeshClusterLOD::get_cluster_bounds() const {
	return cluster_bounds;
}

void MeshClusterLOD::_bind_methods() {
	ClassDB::bind_static_method("MeshClusterLOD", D_METHOD("build", "mesh", "surface", "max_triangles"), &MeshClusterLOD::build, DEFVAL(128));
	ClassDB::bind_method(D_METHOD("get_cut", "view_position", "threshold"), &MeshClusterLOD::get_cut);
	ClassDB::bind_method(D_METHOD("get_cluster_count"), &MeshClusterLOD::get_cluster_count);
	ClassDB::bind_method(D_METHOD("apply", "mesh"), &MeshClusterLOD::apply);
	ClassDB::bind_method(D_METHOD("get_level_triangle_count", "level"), &MeshClusterLOD::get_level_triangle_count);
	ClassDB::bind_static_method("MeshClusterLOD", D_METHOD("count_open_edges", "vertices", "indices"), &MeshClusterLOD::count_open_edges);

	ClassDB::bind_method(D_METHOD("set_surface", "surface"), &MeshClusterLOD::set_surface);
	ClassDB::bind_method(D_METHOD("get_surface"), &MeshClusterLOD::get_surface);
	ClassDB::bind_method(D_METHOD("set_vertex_count", "count"), &MeshClusterLOD::set_vertex_count);
	ClassDB::bind_method(D_METHOD("get_vertex_count"), &MeshClusterLOD::get_vertex_count);
	ClassDB::bind_method(D_METHOD("set_level_count", "count"), &MeshClusterLOD::set_level_count);
	ClassDB::bind_method(D_METHOD("get_level_count"), &MeshClusterLOD::get_level_count);
	ClassDB::bind_method(D_METHOD("set_indices", "indices"), &MeshClusterLOD::set_indices);
	ClassDB::bind_method(D_METHOD("get_indices"), &MeshClusterLOD::get_indices);
	ClassDB::bind_method(D_METHOD("set_cluster_info", "info"), &MeshClusterLOD::set_cluster_info);
	ClassDB::bind_method(D_METHOD("get_cluster_info"), &MeshClusterLOD::get_cluster_info);
	ClassDB::bind_method(D_METHOD("set_cluster_bounds", "bounds"), &MeshClusterLOD::set_cluster_bounds);
	ClassDB::bind_method(D_METHOD("get_cluster_bounds"), &MeshClusterLOD::get_cluster_bounds);

	ADD_PROPERTY(PropertyInfo(Variant::INT, "surface"), "set_surface", "get_surface");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "vertex_count", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR), "set_vertex_count", "get_vertex_count");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "level_count", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR), "set_level_count", "get_level_count");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "indices", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR), "set_indices", "get_indices");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "cluster_info", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR), "set_cluster_info", "get_cluster_info");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_FLOAT32_ARRAY, "cluster_bounds", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR), "set_cluster_bounds", "get_cluster_bounds");
}

void MeshClusterLOD::apply(const Ref<Mesh> &p_mesh) const {
	ERR_FAIL_COND(p_mesh.is_null());
	ERR_FAIL_INDEX(surface, p_mesh->get_surface_count());
	RS::get_singleton()->mesh_surface_set_cluster_lod(p_mesh->get_rid(), surface, indices, cluster_info, cluster_bounds);
}
