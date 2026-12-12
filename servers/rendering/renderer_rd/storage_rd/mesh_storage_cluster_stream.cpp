/**************************************************************************/
/*  mesh_storage_cluster_stream.cpp                                       */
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

#include "mesh_storage.h"

#include "core/config/project_settings.h"
#include "core/object/callable_mp.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/sort_array.h"
#include "servers/rendering/rendering_server.h"

using namespace RendererRD;

namespace {

struct SphereKey {
	uint32_t v[5];
	bool operator==(const SphereKey &p_other) const { return memcmp(v, p_other.v, sizeof(v)) == 0; }
};

struct SphereKeyHasher {
	static _FORCE_INLINE_ uint32_t hash(const SphereKey &p_key) { return hash_murmur3_buffer(p_key.v, sizeof(p_key.v)); }
};

SphereKey make_sphere_key(const float *p_sphere, float p_error) {
	SphereKey k;
	memcpy(k.v, p_sphere, sizeof(float) * 4);
	memcpy(&k.v[4], &p_error, sizeof(float));
	return k;
}

uint32_t spread_bits(uint32_t x) {
	x &= 0x3ff;
	x = (x | (x << 16)) & 0x030000FF;
	x = (x | (x << 8)) & 0x0300F00F;
	x = (x | (x << 4)) & 0x030C30C3;
	x = (x | (x << 2)) & 0x09249249;
	return x;
}

struct Unit {
	int level = 0;
	bool root = false;
	uint32_t morton = 0;
	uint32_t index_count = 0;
	LocalVector<int> clusters;
	LocalVector<int> deps; // Units holding the coarser clusters this group's clusters replace.
};

struct UnitOrder {
	const Unit *units = nullptr;
	bool operator()(int a, int b) const {
		const Unit &ua = units[a];
		const Unit &ub = units[b];
		if (ua.root != ub.root) {
			return ua.root; // Roots first: they are pinned.
		}
		if (ua.level != ub.level) {
			return ua.level > ub.level; // Coarse first: a unit only refines units before it.
		}
		return ua.morton < ub.morton;
	}
};

constexpr uint32_t REFRESH_FRAMES = 32; // Cuts are remade this often, so every view reports the pages it uses.
constexpr uint32_t UNUSED_FRAMES = 2 * REFRESH_FRAMES; // Pages no view used for this long can be evicted.
constexpr uint32_t IDLE_FRAMES = 600; // A surface no view drew for this long goes back to its pinned pages.
constexpr uint32_t INSTALLS_PER_FRAME = 64; // Pages, for all surfaces.
constexpr uint32_t MIN_EXTRA_SLOTS = 16;

} // namespace

bool MeshStorage::_cluster_stream_setup(Mesh *p_mesh, Mesh::Surface &s, const RenderingServerTypes::SurfaceData &p_original, const LocalVector<int> &p_order, Vector<uint8_t> &r_clusters) {
	typedef ClusterStream CS;
	const int cluster_count = p_original.cluster_info.size() / 4;
	const int32_t *info = p_original.cluster_info.ptr();
	const float *bounds = p_original.cluster_bounds.ptr();
	const int32_t *indices = p_original.cluster_indices.ptr();
	const uint32_t vertex_count = p_original.vertex_count;

	uint32_t offsets[RSE::ARRAY_MAX];
	uint32_t vs, ns, as, ss;
	RS::get_singleton()->mesh_surface_make_offsets_from_format(s.format, vertex_count, p_original.index_count, offsets, vs, ns, as, ss);
	ERR_FAIL_COND_V(uint64_t(p_original.vertex_data.size()) != uint64_t(vs + ns) * vertex_count, false);
	ERR_FAIL_COND_V(uint64_t(p_original.attribute_data.size()) != uint64_t(as) * vertex_count, false);

	// Units: DAG groups (swapped for their parents as a whole) and root clusters (always resident).
	int group_count = 0;
	for (int i = 0; i < cluster_count; i++) {
		group_count = MAX(group_count, info[i * 4 + 3] + 1);
	}
	LocalVector<int> unit_of;
	unit_of.resize(cluster_count);
	int unit_count = group_count;
	for (int i = 0; i < cluster_count; i++) {
		unit_of[i] = info[i * 4 + 3] >= 0 ? info[i * 4 + 3] : unit_count++;
	}
	// The group of finer clusters a cluster replaces: the group whose parent sphere and error are the cluster's own.
	HashMap<SphereKey, int, SphereKeyHasher> group_by_parent;
	for (int i = 0; i < cluster_count; i++) {
		if (info[i * 4 + 3] >= 0) {
			group_by_parent.insert(make_sphere_key(bounds + i * 16 + 5, bounds[i * 16 + 9]), info[i * 4 + 3]);
		}
	}
	LocalVector<int> source_of;
	source_of.resize(cluster_count);
	const AABB &box = s.cluster_lod->sphere_bounds;
	LocalVector<Unit> units;
	units.resize(unit_count);
	for (int i = 0; i < cluster_count; i++) {
		source_of[i] = -1;
		if (info[i * 4 + 2] > 0) {
			HashMap<SphereKey, int, SphereKeyHasher>::Iterator it = group_by_parent.find(make_sphere_key(bounds + i * 16, bounds[i * 16 + 4]));
			if (it) {
				source_of[i] = it->value;
			}
		}
		Unit &u = units[unit_of[i]];
		if (u.clusters.is_empty()) {
			u.level = info[i * 4 + 2];
			u.root = info[i * 4 + 3] < 0;
			const Vector3 rel = (Vector3(bounds[i * 16], bounds[i * 16 + 1], bounds[i * 16 + 2]) - box.position) / box.size.max(Vector3(1e-6, 1e-6, 1e-6));
			const uint32_t x = CLAMP(int(rel.x * 1023.0f), 0, 1023);
			const uint32_t y = CLAMP(int(rel.y * 1023.0f), 0, 1023);
			const uint32_t z = CLAMP(int(rel.z * 1023.0f), 0, 1023);
			u.morton = spread_bits(x) | (spread_bits(y) << 1) | (spread_bits(z) << 2);
		}
		u.clusters.push_back(i);
		u.index_count += info[i * 4 + 1];
	}
	for (int i = 0; i < cluster_count; i++) {
		if (source_of[i] >= 0) {
			LocalVector<int> &deps = units[source_of[i]].deps;
			if (!deps.has(unit_of[i])) {
				deps.push_back(unit_of[i]);
			}
		}
	}
	LocalVector<int> unit_order;
	unit_order.resize(unit_count);
	for (int u = 0; u < unit_count; u++) {
		ERR_FAIL_COND_V(units[u].clusters.is_empty() || units[u].index_count > CS::SLOT_INDICES, false);
		unit_order[u] = u;
	}
	SortArray<int, UnitOrder> sorter;
	sorter.compare.units = units.ptr();
	sorter.sort(unit_order.ptr(), unit_count);

	// Pack units into pages, each page with its own vertices.
	ClusterStream *st = memnew(ClusterStream);
	LocalVector<uint32_t> page_mark; // Per vertex: the page that has it.
	page_mark.resize(vertex_count);
	LocalVector<uint32_t> unit_mark; // Per vertex: the unit last counted.
	unit_mark.resize(vertex_count);
	LocalVector<uint32_t> local_of;
	local_of.resize(vertex_count);
	for (uint32_t v = 0; v < vertex_count; v++) {
		page_mark[v] = CS::NONE;
		unit_mark[v] = CS::NONE;
	}
	LocalVector<uint32_t> page_of_unit;
	page_of_unit.resize(unit_count);
	LocalVector<uint32_t> cluster_page;
	cluster_page.resize(cluster_count);
	LocalVector<uint32_t> cluster_first;
	cluster_first.resize(cluster_count);
	LocalVector<uint8_t> page_has_root;
	uint32_t total_indices = 0;
	for (int k = 0; k < unit_count; k++) {
		const int u = unit_order[k];
		const Unit &unit = units[u];
		uint32_t new_vertices = 0;
		uint32_t unit_vertices = 0;
		const uint32_t current = st->pages.is_empty() ? CS::NONE : st->pages.size() - 1;
		for (int c : unit.clusters) {
			const int32_t *ci = indices + info[c * 4 + 0];
			for (int j = 0; j < info[c * 4 + 1]; j++) {
				const uint32_t v = ci[j];
				if (unit_mark[v] != uint32_t(u)) {
					unit_mark[v] = u;
					unit_vertices++;
					if (page_mark[v] != current) {
						new_vertices++;
					}
				}
			}
		}
		if (unit_vertices > CS::SLOT_VERTICES) {
			memdelete(st);
			ERR_FAIL_V_MSG(false, "Cluster LOD group has too many vertices to stream.");
		}
		if (current == CS::NONE || st->pages[current].vertex_count + new_vertices > CS::SLOT_VERTICES || st->pages[current].index_count + unit.index_count > CS::SLOT_INDICES) {
			CS::Page page;
			page.vertex_from = st->page_vertices.size();
			page.index_from = st->page_indices.size();
			st->pages.push_back(page);
			page_has_root.push_back(0);
		}
		const uint32_t p = st->pages.size() - 1;
		CS::Page &page = st->pages[p];
		page_of_unit[u] = p;
		if (unit.root) {
			page_has_root[p] = 1;
		}
		for (int c : unit.clusters) {
			cluster_page[c] = p;
			cluster_first[c] = page.index_count;
			const int32_t *ci = indices + info[c * 4 + 0];
			for (int j = 0; j < info[c * 4 + 1]; j++) {
				const uint32_t v = ci[j];
				if (page_mark[v] != p) {
					page_mark[v] = p;
					local_of[v] = page.vertex_count++;
					st->page_vertices.push_back(v);
				}
				st->page_indices.push_back(local_of[v]);
			}
			page.index_count += info[c * 4 + 1];
		}
		total_indices += unit.index_count;
	}

	// Page dependencies: the pages of the coarser units its groups refine.
	{
		LocalVector<LocalVector<int>> units_of_page;
		units_of_page.resize(st->pages.size());
		for (int u = 0; u < unit_count; u++) {
			units_of_page[page_of_unit[u]].push_back(u);
		}
		LocalVector<uint32_t> dep_mark;
		dep_mark.resize(st->pages.size());
		for (uint32_t p = 0; p < st->pages.size(); p++) {
			dep_mark[p] = CS::NONE;
		}
		for (uint32_t p = 0; p < st->pages.size(); p++) {
			CS::Page &page = st->pages[p];
			page.dep_from = st->page_deps.size();
			for (int u : units_of_page[p]) {
				for (int d : units[u].deps) {
					const uint32_t dp = page_of_unit[d];
					if (dp != p && dep_mark[dp] != p) {
						ERR_FAIL_COND_V(dp > p, (memdelete(st), false)); // Packed coarse first.
						dep_mark[dp] = p;
						st->page_deps.push_back(dp);
					}
				}
			}
			page.dep_count = st->page_deps.size() - page.dep_from;
		}
	}

	// Pinned: the pages with roots and the coarsest pages up to 1/64 of the data (any prefix is closed under dependencies).
	uint32_t pinned = 0;
	uint32_t pinned_indices = 0;
	while (pinned < st->pages.size() && (page_has_root[pinned] || pinned_indices + st->pages[pinned].index_count <= total_indices / 64)) {
		pinned_indices += st->pages[pinned].index_count;
		pinned++;
	}
	pinned = MAX(pinned, 1u);
	st->pinned_count = pinned;

	// The surface's own indices: the finest cut of the pinned pages (drawn where clusters are not: MultiMesh, Mobile...).
	LocalVector<uint32_t> fallback;
	for (int i = 0; i < cluster_count; i++) {
		const uint32_t p = cluster_page[i];
		if (p < pinned && (source_of[i] < 0 || page_of_unit[source_of[i]] >= pinned)) {
			const uint32_t *pi = st->page_indices.ptr() + st->pages[p].index_from + cluster_first[i];
			for (int j = 0; j < info[i * 4 + 1]; j++) {
				fallback.push_back(p * CS::SLOT_VERTICES + pi[j]);
			}
		}
	}
	ERR_FAIL_COND_V(fallback.is_empty(), (memdelete(st), false));
	// Its error, and coarser cuts of the pinned pages at doubling errors: the surface's mesh LODs, so instances
	// far enough away draw one of them (one draw, no cut to pick), as surfaces that are not streamed do.
	float fallback_error = 0.0;
	for (int i = 0; i < cluster_count; i++) {
		const uint32_t p = cluster_page[i];
		if (p < pinned && (source_of[i] < 0 || page_of_unit[source_of[i]] >= pinned)) {
			fallback_error = MAX(fallback_error, bounds[i * 16 + 4]);
		}
	}
	LocalVector<LocalVector<uint32_t>> lod_indices;
	LocalVector<float> lod_errors;
	float lod_error = MAX(fallback_error, 1e-6f);
	uint32_t previous_size = fallback.size();
	for (int level = 0; level < 16; level++) {
		lod_error *= 2.0f;
		LocalVector<uint32_t> cut;
		bool complete = true;
		for (int i = 0; i < cluster_count && complete; i++) {
			if (bounds[i * 16 + 9] > lod_error && bounds[i * 16 + 4] <= lod_error) {
				const uint32_t p = cluster_page[i];
				complete = p < pinned;
				if (complete) {
					const uint32_t *pi = st->page_indices.ptr() + st->pages[p].index_from + cluster_first[i];
					for (int j = 0; j < info[i * 4 + 1]; j++) {
						cut.push_back(p * CS::SLOT_VERTICES + pi[j]);
					}
				}
			}
		}
		if (!complete || cut.is_empty()) {
			break;
		}
		if (cut.size() * 4 > previous_size * 3) {
			continue; // Not much smaller: try a larger error.
		}
		previous_size = cut.size();
		lod_errors.push_back(lod_error);
		lod_indices.push_back(cut);
	}

	// Cluster records: first index within the page; per cluster its page and the page of the finer group it replaces.
	Vector<uint8_t> cluster_pages;
	cluster_pages.resize(cluster_count * 2 * sizeof(uint32_t));
	uint32_t *cp = reinterpret_cast<uint32_t *>(cluster_pages.ptrw());
	float *c = reinterpret_cast<float *>(r_clusters.ptrw());
	for (int j = 0; j < cluster_count; j++) {
		const int i = p_order[j];
		memcpy(&c[j * 16 + 14], &cluster_first[i], sizeof(uint32_t));
		cp[j * 2 + 0] = cluster_page[i];
		cp[j * 2 + 1] = source_of[i] >= 0 ? page_of_unit[source_of[i]] : CS::NONE;
	}

	st->id = cluster_stream_next_id++;
	st->original = p_original;
	st->vertex_stride = vs;
	st->normal_stride = ns;
	st->attrib_stride = as;

	// The surface's buffers become the pools (the data stays in RAM).
	if (s.vertex_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.vertex_buffer);
		s.vertex_buffer = RID();
	}
	if (s.attribute_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.attribute_buffer);
		s.attribute_buffer = RID();
	}
	if (s.index_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.index_buffer);
	}
	if (s.lod_count) {
		for (uint32_t j = 0; j < s.lod_count; j++) {
			RD::get_singleton()->free_rid(s.lods[j].index_buffer);
		}
		memdelete_arr(s.lods);
		s.lods = nullptr;
		s.lod_count = 0;
	}
	s.index_count = fallback.size();
	s.index_buffer_size = fallback.size() * sizeof(uint32_t);
	s.index_buffer = RD::get_singleton()->index_buffer_create(fallback.size(), RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(reinterpret_cast<const uint8_t *>(fallback.ptr()), s.index_buffer_size));
	s.index_array = RD::get_singleton()->index_array_create(s.index_buffer, 0, s.index_count);
	s.storage_buffers = true;
	s.cluster_lod->fallback_error = fallback_error;
	if (lod_indices.size()) {
		s.lods = memnew_arr(Mesh::Surface::LOD, lod_indices.size());
		s.lod_count = lod_indices.size();
		for (uint32_t i = 0; i < lod_indices.size(); i++) {
			Mesh::Surface::LOD &lod = s.lods[i];
			lod.index_count = lod_indices[i].size();
			lod.index_buffer_size = lod.index_count * sizeof(uint32_t);
			lod.index_buffer = RD::get_singleton()->index_buffer_create(lod.index_count, RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(reinterpret_cast<const uint8_t *>(lod_indices[i].ptr()), lod.index_buffer_size));
			lod.index_array = RD::get_singleton()->index_array_create(lod.index_buffer, 0, lod.index_count);
			lod.edge_length = lod_errors[i];
		}
	}

	s.cluster_lod->stream = st;
	for (uint32_t p = 0; p < pinned; p++) {
		st->pages[p].slot = p;
	}
	_cluster_stream_resize(s, MIN(st->pages.size(), pinned + MIN_EXTRA_SLOTS));
	for (uint32_t p = 0; p < pinned; p++) {
		for (uint32_t d = 0; d < st->pages[p].dep_count; d++) {
			st->pages[st->page_deps[st->pages[p].dep_from + d]].resident_dependents++;
		}
		_cluster_stream_upload(s, p, p);
	}

	s.cluster_lod->stream_cluster_pages = RD::get_singleton()->storage_buffer_create(cluster_pages.size(), cluster_pages);
	LocalVector<uint32_t> table;
	table.resize(st->pages.size());
	for (uint32_t p = 0; p < st->pages.size(); p++) {
		table[p] = st->pages[p].slot;
	}
	s.cluster_lod->stream_page_table = RD::get_singleton()->storage_buffer_create(table.size() * sizeof(uint32_t), Span<uint8_t>(reinterpret_cast<const uint8_t *>(table.ptr()), table.size() * sizeof(uint32_t)));
	Vector<uint8_t> zero;
	zero.resize_initialized(st->pages.size() * 2 * sizeof(uint32_t));
	s.cluster_lod->stream_requests = RD::get_singleton()->storage_buffer_create(zero.size(), zero);
	cluster_streams.insert(st->id, &s);
	uint32_t root_pages = 0;
	while (root_pages < st->pages.size() && page_has_root[root_pages]) {
		root_pages++;
	}
	print_verbose(vformat("Cluster LOD streaming: %d pages (%d with roots), %d pinned (%d of %d triangles), pool %.1f MiB.", st->pages.size(), root_pages, pinned, pinned_indices / 3, total_indices / 3, st->pool_bytes / 1048576.0));
	return true;
}

void MeshStorage::_cluster_stream_free(Mesh::Surface &s, bool p_restore) {
	ClusterStream *st = s.cluster_lod->stream;
	if (!st) {
		return;
	}
	cluster_streams.erase(st->id);
	cluster_stream_pool_bytes -= st->pool_bytes;
	RD::get_singleton()->free_rid(s.cluster_lod->stream_cluster_pages);
	RD::get_singleton()->free_rid(s.cluster_lod->stream_page_table);
	RD::get_singleton()->free_rid(s.cluster_lod->stream_requests);
	s.cluster_lod->stream = nullptr;
	s.cluster_lod->fallback_error = 0.0;

	if (p_restore) {
		// Back to the surface's own buffers (as mesh_add_surface makes them).
		const RenderingServerTypes::SurfaceData &d = st->original;
		RD::get_singleton()->free_rid(s.vertex_buffer);
		if (s.attribute_buffer.is_valid()) {
			RD::get_singleton()->free_rid(s.attribute_buffer);
			s.attribute_buffer = RID();
		}
		RD::get_singleton()->free_rid(s.index_buffer);
		if (s.lod_count) {
			for (uint32_t j = 0; j < s.lod_count; j++) {
				RD::get_singleton()->free_rid(s.lods[j].index_buffer);
			}
			memdelete_arr(s.lods);
			s.lods = nullptr;
			s.lod_count = 0;
		}
		s.version_lock.lock();
		if (s.versions) {
			memfree(s.versions);
			s.versions = nullptr;
			s.version_count = 0;
		}
		s.version_lock.unlock();
		Vector<uint8_t> vertex_data = d.vertex_data;
		if (!(d.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) && (d.format & RSE::ARRAY_FORMAT_NORMAL) && !(d.format & RSE::ARRAY_FORMAT_TANGENT)) {
			vertex_data.resize_initialized(vertex_data.size() + sizeof(uint16_t) * 2); // The last normal reads past the end.
		}
		s.vertex_buffer = RD::get_singleton()->vertex_buffer_create(vertex_data.size(), vertex_data, RD::BUFFER_CREATION_AS_STORAGE_BIT);
		s.vertex_buffer_size = vertex_data.size();
		if (d.attribute_data.size()) {
			s.attribute_buffer = RD::get_singleton()->vertex_buffer_create(d.attribute_data.size(), d.attribute_data, RD::BUFFER_CREATION_AS_STORAGE_BIT);
			s.attribute_buffer_size = d.attribute_data.size();
		}
		s.vertex_count = d.vertex_count;
		const bool is_index_16 = d.vertex_count <= 65536 && d.vertex_count > 0;
		s.index_count = d.index_count;
		s.index_buffer = RD::get_singleton()->index_buffer_create(d.index_count, is_index_16 ? RD::INDEX_BUFFER_FORMAT_UINT16 : RD::INDEX_BUFFER_FORMAT_UINT32, d.index_data, false, RD::BUFFER_CREATION_AS_STORAGE_BIT);
		s.index_buffer_size = d.index_data.size();
		s.index_array = RD::get_singleton()->index_array_create(s.index_buffer, 0, s.index_count);
		if (d.lods.size()) {
			s.lods = memnew_arr(Mesh::Surface::LOD, d.lods.size());
			s.lod_count = d.lods.size();
			for (int i = 0; i < d.lods.size(); i++) {
				const uint32_t count = d.lods[i].index_data.size() / (is_index_16 ? 2 : 4);
				s.lods[i].index_buffer = RD::get_singleton()->index_buffer_create(count, is_index_16 ? RD::INDEX_BUFFER_FORMAT_UINT16 : RD::INDEX_BUFFER_FORMAT_UINT32, d.lods[i].index_data);
				s.lods[i].index_buffer_size = d.lods[i].index_data.size();
				s.lods[i].index_array = RD::get_singleton()->index_array_create(s.lods[i].index_buffer, 0, count);
				s.lods[i].edge_length = d.lods[i].edge_length;
				s.lods[i].index_count = count;
			}
		}
	}
	memdelete(st);
}

void MeshStorage::_cluster_stream_resize(Mesh::Surface &s, uint32_t p_slot_count) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	const uint32_t old = st->slot_count;
	uint32_t keep = old;
	if (p_slot_count < old) {
		// Shrinking: only the pinned pages stay.
		for (uint32_t p = st->pinned_count; p < st->pages.size(); p++) {
			st->pages[p].slot = CS::NONE;
		}
		for (CS::Page &page : st->pages) {
			page.resident_dependents = 0;
		}
		for (uint32_t p = 0; p < st->pinned_count; p++) {
			for (uint32_t d = 0; d < st->pages[p].dep_count; d++) {
				st->pages[st->page_deps[st->pages[p].dep_from + d]].resident_dependents++;
			}
		}
		keep = st->pinned_count;
		st->table_dirty = true;
	}

	const uint32_t vs = st->vertex_stride;
	const uint32_t ns = st->normal_stride;
	const uint32_t as = st->attrib_stride;
	const uint64_t old_vertices = uint64_t(old) * CS::SLOT_VERTICES;
	const uint64_t vertices = uint64_t(p_slot_count) * CS::SLOT_VERTICES;
	const uint64_t vertex_bytes = vertices * (vs + ns) + sizeof(uint16_t) * 2; // The last normal may read past the end.
	const uint64_t attrib_bytes = vertices * as;
	const uint32_t index_count = p_slot_count * CS::SLOT_INDICES;

	RID vertex_buffer = RD::get_singleton()->vertex_buffer_create(vertex_bytes, Span<uint8_t>(), RD::BUFFER_CREATION_AS_STORAGE_BIT);
	RID attribute_buffer = as ? RD::get_singleton()->vertex_buffer_create(attrib_bytes, Span<uint8_t>(), RD::BUFFER_CREATION_AS_STORAGE_BIT) : RID();
	RID index_buffer = RD::get_singleton()->index_buffer_create(index_count, RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(), false, RD::BUFFER_CREATION_AS_STORAGE_BIT);
	if (keep > 0 && s.vertex_buffer.is_valid()) {
		const uint64_t kept_vertices = uint64_t(keep) * CS::SLOT_VERTICES;
		RD::get_singleton()->buffer_copy(s.vertex_buffer, vertex_buffer, 0, 0, kept_vertices * vs);
		if (ns) {
			RD::get_singleton()->buffer_copy(s.vertex_buffer, vertex_buffer, old_vertices * vs, vertices * vs, kept_vertices * ns);
		}
		if (as) {
			RD::get_singleton()->buffer_copy(s.attribute_buffer, attribute_buffer, 0, 0, kept_vertices * as);
		}
		RD::get_singleton()->buffer_copy(s.cluster_lod->index_buffer, index_buffer, 0, 0, keep * CS::SLOT_INDICES * sizeof(uint32_t));
	}
	// Freeing the buffers frees the vertex and index arrays made of them.
	if (s.vertex_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.vertex_buffer);
	}
	if (s.attribute_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.attribute_buffer);
	}
	if (s.cluster_lod->index_buffer.is_valid()) {
		RD::get_singleton()->free_rid(s.cluster_lod->index_buffer);
	}
	s.version_lock.lock();
	if (s.versions) {
		memfree(s.versions);
		s.versions = nullptr;
		s.version_count = 0;
	}
	s.version_lock.unlock();

	s.vertex_buffer = vertex_buffer;
	s.vertex_buffer_size = vertex_bytes;
	s.attribute_buffer = attribute_buffer;
	s.attribute_buffer_size = attrib_bytes;
	s.vertex_count = vertices;
	s.cluster_lod->index_buffer = index_buffer;
	s.cluster_lod->index_array = RD::get_singleton()->index_array_create(index_buffer, 0, index_count);

	const uint64_t bytes = vertex_bytes + attrib_bytes + uint64_t(index_count) * sizeof(uint32_t);
	cluster_stream_pool_bytes = cluster_stream_pool_bytes + bytes - st->pool_bytes;
	st->pool_bytes = bytes;
	st->slot_count = p_slot_count;

	LocalVector<uint8_t> used;
	used.resize(p_slot_count);
	memset(used.ptr(), 0, p_slot_count);
	for (const CS::Page &page : st->pages) {
		if (page.slot != CS::NONE) {
			used[page.slot] = 1;
		}
	}
	st->free_slots.clear();
	for (uint32_t k = p_slot_count; k > 0; k--) {
		if (!used[k - 1]) {
			st->free_slots.push_back(k - 1); // Lowest last: taken first.
		}
	}
	if (s.cluster_lod->vertex_format_buffer.is_valid()) {
		_cluster_lod_update_vertex_format(s);
	}
	s.cluster_lod->stream_version++;
}

void MeshStorage::_cluster_stream_upload(Mesh::Surface &s, uint32_t p_page, uint32_t p_slot) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	const CS::Page &page = st->pages[p_page];
	const uint32_t vs = st->vertex_stride;
	const uint32_t ns = st->normal_stride;
	const uint32_t as = st->attrib_stride;
	const uint32_t n = page.vertex_count;
	const uint32_t *verts = st->page_vertices.ptr() + page.vertex_from;
	const uint8_t *vertex_data = st->original.vertex_data.ptr();
	const uint8_t *normal_data = vertex_data + uint64_t(st->original.vertex_count) * vs;
	const uint8_t *attrib_data = st->original.attribute_data.ptr();

	LocalVector<uint8_t> data;
	data.resize(MAX(n * MAX(vs, MAX(ns, as)), page.index_count * uint32_t(sizeof(uint32_t))));
	uint8_t *w = data.ptr();
	for (uint32_t j = 0; j < n; j++) {
		memcpy(w + j * vs, vertex_data + uint64_t(verts[j]) * vs, vs);
	}
	RD::get_singleton()->buffer_update(s.vertex_buffer, uint64_t(p_slot) * CS::SLOT_VERTICES * vs, n * vs, w);
	if (ns) {
		for (uint32_t j = 0; j < n; j++) {
			memcpy(w + j * ns, normal_data + uint64_t(verts[j]) * ns, ns);
		}
		RD::get_singleton()->buffer_update(s.vertex_buffer, uint64_t(s.vertex_count) * vs + uint64_t(p_slot) * CS::SLOT_VERTICES * ns, n * ns, w);
	}
	if (as) {
		for (uint32_t j = 0; j < n; j++) {
			memcpy(w + j * as, attrib_data + uint64_t(verts[j]) * as, as);
		}
		RD::get_singleton()->buffer_update(s.attribute_buffer, uint64_t(p_slot) * CS::SLOT_VERTICES * as, n * as, w);
	}
	uint32_t *iw = reinterpret_cast<uint32_t *>(w);
	const uint32_t *src = st->page_indices.ptr() + page.index_from;
	const uint32_t base = p_slot * CS::SLOT_VERTICES;
	for (uint32_t j = 0; j < page.index_count; j++) {
		iw[j] = base + src[j];
	}
	RD::get_singleton()->buffer_update(s.cluster_lod->index_buffer, uint64_t(p_slot) * CS::SLOT_INDICES * sizeof(uint32_t), page.index_count * sizeof(uint32_t), iw);
}

uint32_t MeshStorage::_cluster_stream_alloc_slot(Mesh::Surface &s, uint64_t p_frame) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	if (st->free_slots.is_empty() && st->slot_count < st->pages.size()) {
		// Grow the pool while all pools stay within the budget.
		const uint64_t slot_bytes = uint64_t(CS::SLOT_VERTICES) * (st->vertex_stride + st->normal_stride + st->attrib_stride) + uint64_t(CS::SLOT_INDICES) * sizeof(uint32_t);
		const uint64_t budget = uint64_t(MAX(int(GLOBAL_GET("rendering/mesh_lod/cluster_lod/streaming_budget_mb")), 1)) << 20;
		uint32_t grow = MIN(uint32_t(st->pages.size()) - st->slot_count, MAX(st->slot_count, MIN_EXTRA_SLOTS));
		while (grow > 0 && cluster_stream_pool_bytes + grow * slot_bytes > budget) {
			grow /= 2;
		}
		if (grow > 0) {
			_cluster_stream_resize(s, st->slot_count + grow);
			print_verbose(vformat("Cluster LOD streaming: pool %d grown to %d slots, all pools %.1f MiB.", st->id, st->slot_count, cluster_stream_pool_bytes / 1048576.0));
		}
	}
	if (!st->free_slots.is_empty()) {
		const uint32_t slot = st->free_slots[st->free_slots.size() - 1];
		st->free_slots.resize(st->free_slots.size() - 1);
		return slot;
	}
	// Evict the least recently used page that no resident page refines.
	uint32_t best = CS::NONE;
	for (uint32_t p = st->pinned_count; p < st->pages.size(); p++) {
		const CS::Page &page = st->pages[p];
		if (page.slot != CS::NONE && page.resident_dependents == 0 && page.last_used + UNUSED_FRAMES < p_frame && (best == CS::NONE || page.last_used < st->pages[best].last_used)) {
			best = p;
		}
	}
	if (best == CS::NONE) {
		return CS::NONE;
	}
	CS::Page &page = st->pages[best];
	const uint32_t slot = page.slot;
	page.slot = CS::NONE;
	for (uint32_t d = 0; d < page.dep_count; d++) {
		st->pages[st->page_deps[page.dep_from + d]].resident_dependents--;
	}
	st->table_dirty = true;
	return slot;
}

bool MeshStorage::_cluster_stream_install(Mesh::Surface &s, uint32_t p_page, uint64_t p_frame, uint32_t &r_budget) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	st->pages[p_page].last_used = p_frame; // Also keeps it while the pages refining it come in.
	if (st->pages[p_page].slot != CS::NONE) {
		return true;
	}
	// The coarser pages first: a page only becomes resident after the ones it refines.
	for (uint32_t d = 0; d < st->pages[p_page].dep_count; d++) {
		if (!_cluster_stream_install(s, st->page_deps[st->pages[p_page].dep_from + d], p_frame, r_budget)) {
			return false;
		}
	}
	if (r_budget == 0) {
		return false;
	}
	const uint32_t slot = _cluster_stream_alloc_slot(s, p_frame);
	if (slot == CS::NONE) {
		return false;
	}
	_cluster_stream_upload(s, p_page, slot);
	CS::Page &page = st->pages[p_page];
	page.slot = slot;
	for (uint32_t d = 0; d < page.dep_count; d++) {
		st->pages[st->page_deps[page.dep_from + d]].resident_dependents++;
	}
	st->table_dirty = true;
	r_budget--;
	return true;
}

void MeshStorage::_cluster_stream_process(Mesh::Surface &s, uint64_t p_frame, uint32_t &r_budget) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	st->has_readback = false;
	const uint32_t page_count = st->pages.size();
	if (uint32_t(st->readback.size()) < page_count * 2 * sizeof(uint32_t)) {
		return;
	}
	const uint32_t *d = reinterpret_cast<const uint32_t *>(st->readback.ptr());
	struct Request {
		uint32_t page;
		float priority;
		bool operator<(const Request &p_other) const { return priority > p_other.priority; }
	};
	LocalVector<Request> requests;
	for (uint32_t p = 0; p < page_count; p++) {
		if (d[p * 2 + 1]) {
			st->pages[p].last_used = p_frame;
		}
		if (d[p * 2] && st->pages[p].slot == CS::NONE) {
			Request r;
			r.page = p;
			memcpy(&r.priority, &d[p * 2], sizeof(float));
			requests.push_back(r);
		}
	}
	st->readback = Vector<uint8_t>();
	requests.sort();
	for (const Request &r : requests) {
		if (r_budget == 0 || !_cluster_stream_install(s, r.page, p_frame, r_budget)) {
			break;
		}
	}
}

void MeshStorage::_cluster_stream_readback(const Vector<uint8_t> &p_data, uint64_t p_id) {
	HashMap<uint64_t, Mesh::Surface *>::Iterator it = cluster_streams.find(p_id);
	if (!it) {
		return; // Freed meanwhile.
	}
	ClusterStream *st = it->value->cluster_lod->stream;
	st->readback = p_data;
	st->has_readback = true;
	st->readback_pending = false;
}

static void _cluster_stream_readback_callback(const Vector<uint8_t> &p_data, uint64_t p_id) {
	RendererRD::MeshStorage::get_singleton()->cluster_lod_stream_readback(p_data, p_id);
}

void MeshStorage::cluster_lod_stream_readback(const Vector<uint8_t> &p_data, uint64_t p_id) {
	_cluster_stream_readback(p_data, p_id);
}

void MeshStorage::mesh_cluster_lod_disable_streaming(RID p_mesh) {
	Mesh *mesh = mesh_owner.get_or_null(p_mesh);
	if (!mesh || mesh->cluster_stream_disabled) {
		return;
	}
	mesh->cluster_stream_disabled = true;
	for (uint32_t i = 0; i < mesh->surface_count; i++) {
		Mesh::Surface &s = *mesh->surfaces[i];
		if (s.cluster_lod && s.cluster_lod->stream) {
			// Set again from the data in RAM: the surface gets its own buffers back, the clusters stay.
			const RenderingServerTypes::SurfaceData original = s.cluster_lod->stream->original;
			_mesh_surface_set_cluster_lod(mesh, i, original.cluster_indices, original.cluster_info, original.cluster_bounds, &original);
		}
	}
}

uint64_t MeshStorage::mesh_surface_cluster_lod_stream_touch(void *p_surface) {
	Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
	if (!s->cluster_lod || !s->cluster_lod->stream) {
		return 0;
	}
	s->cluster_lod->stream->last_request_frame = RSG::rasterizer->get_frame_number();
	return s->cluster_lod->stream_version;
}

void MeshStorage::mesh_surface_cluster_lod_stream_dispatched(void *p_surface) {
	Mesh::Surface *s = reinterpret_cast<Mesh::Surface *>(p_surface);
	if (s->cluster_lod && s->cluster_lod->stream) {
		s->cluster_lod->stream->dispatched = true;
	}
}

void MeshStorage::cluster_lod_streams_update() {
	if (cluster_streams.is_empty()) {
		return;
	}
	const uint64_t frame = RSG::rasterizer->get_frame_number();
	if (frame == cluster_stream_frame) {
		return;
	}
	cluster_stream_frame = frame;
	uint32_t budget = INSTALLS_PER_FRAME;
	for (KeyValue<uint64_t, Mesh::Surface *> &E : cluster_streams) {
		Mesh::Surface &s = *E.value;
		ClusterStream *st = s.cluster_lod->stream;
		if (st->has_readback) {
			_cluster_stream_process(s, frame, budget);
		}
		if (st->dispatched && !st->readback_pending) {
			// Requests of the cuts made since the last read (read after they ran, then cleared).
			st->dispatched = false;
			st->readback_pending = true;
			const uint32_t size = st->pages.size() * 2 * sizeof(uint32_t);
			RD::get_singleton()->buffer_get_data_async(s.cluster_lod->stream_requests, callable_mp_static(&_cluster_stream_readback_callback).bind(st->id), 0, size);
			RD::get_singleton()->buffer_clear(s.cluster_lod->stream_requests, 0, size);
		}
		const uint32_t min_slots = MIN(uint32_t(st->pages.size()), st->pinned_count + MIN_EXTRA_SLOTS);
		if (st->slot_count > min_slots && frame > st->last_request_frame + IDLE_FRAMES) {
			_cluster_stream_resize(s, min_slots); // Not drawn for a while: give the memory back.
		}
		if ((frame + st->id) % REFRESH_FRAMES == 0) {
			s.cluster_lod->stream_version++; // Every view remakes its cut and reports the pages it uses.
		}
		if (st->table_dirty) {
			st->table_dirty = false;
			LocalVector<uint32_t> table;
			table.resize(st->pages.size());
			for (uint32_t p = 0; p < st->pages.size(); p++) {
				table[p] = st->pages[p].slot;
			}
			RD::get_singleton()->buffer_update(s.cluster_lod->stream_page_table, 0, table.size() * sizeof(uint32_t), table.ptr());
			s.cluster_lod->stream_version++;
		}
	}
}
