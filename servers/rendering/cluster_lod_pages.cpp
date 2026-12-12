/**************************************************************************/
/*  cluster_lod_pages.cpp                                                 */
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

#include "cluster_lod_pages.h"

#include "core/templates/hash_map.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/sort_array.h"
#include "servers/rendering/rendering_server.h"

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

uint64_t align4(uint64_t p_size) {
	return (p_size + 3) & ~uint64_t(3);
}

struct Writer {
	uint8_t *ptr = nullptr;
	uint64_t pos = 0;
	void u32(uint32_t p_value) {
		memcpy(ptr + pos, &p_value, 4);
		pos += 4;
	}
	void u64(uint64_t p_value) {
		memcpy(ptr + pos, &p_value, 8);
		pos += 8;
	}
	void bytes(const void *p_data, uint64_t p_size) {
		if (p_size) {
			memcpy(ptr + pos, p_data, p_size);
		}
		pos += p_size;
	}
};

uint32_t read_u32(const uint8_t *p_ptr) {
	uint32_t v;
	memcpy(&v, p_ptr, 4);
	return v;
}

uint64_t read_u64(const uint8_t *p_ptr) {
	uint64_t v;
	memcpy(&v, p_ptr, 8);
	return v;
}

} // namespace

bool ClusterLODPages::is_pageable(const RenderingServerTypes::SurfaceData &p_surface) {
	return p_surface.primitive == RSE::PRIMITIVE_TRIANGLES && !p_surface.cluster_info.is_empty() && !p_surface.cluster_indices.is_empty() &&
			p_surface.skin_data.is_empty() && p_surface.blend_shape_data.is_empty() && !(p_surface.format & RSE::ARRAY_FORMAT_BONES) &&
			uint64_t(p_surface.vertex_data.size()) + p_surface.attribute_data.size() + uint64_t(p_surface.cluster_indices.size()) * sizeof(int32_t) >= MIN_BYTES;
}

Error ClusterLODPages::build(const RenderingServerTypes::SurfaceData &p_surface, Vector<uint8_t> &r_data) {
	const int cluster_count = p_surface.cluster_info.size() / 4;
	ERR_FAIL_COND_V(cluster_count == 0 || p_surface.cluster_bounds.size() != cluster_count * 16, ERR_INVALID_DATA);
	const int32_t *info = p_surface.cluster_info.ptr();
	const float *bounds = p_surface.cluster_bounds.ptr();
	const int32_t *indices = p_surface.cluster_indices.ptr();
	const uint32_t vertex_count = p_surface.vertex_count;

	uint32_t offsets[RSE::ARRAY_MAX];
	uint32_t vs, ns, as, ss;
	RS::get_singleton()->mesh_surface_make_offsets_from_format(p_surface.format, vertex_count, p_surface.index_count, offsets, vs, ns, as, ss);
	ERR_FAIL_COND_V(uint64_t(p_surface.vertex_data.size()) != uint64_t(vs + ns) * vertex_count, ERR_INVALID_DATA);
	ERR_FAIL_COND_V(uint64_t(p_surface.attribute_data.size()) != uint64_t(as) * vertex_count, ERR_INVALID_DATA);
	for (int i = 0; i < cluster_count; i++) {
		ERR_FAIL_COND_V(info[i * 4 + 0] < 0 || info[i * 4 + 1] < 0 || info[i * 4 + 0] + info[i * 4 + 1] > p_surface.cluster_indices.size(), ERR_INVALID_DATA);
	}
	for (int i = 0; i < p_surface.cluster_indices.size(); i++) {
		ERR_FAIL_COND_V(uint32_t(indices[i]) >= vertex_count, ERR_INVALID_DATA);
	}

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
	AABB box;
	for (int i = 0; i < cluster_count; i++) {
		if (info[i * 4 + 3] >= 0) {
			group_by_parent.insert(make_sphere_key(bounds + i * 16 + 5, bounds[i * 16 + 9]), info[i * 4 + 3]);
		}
		const Vector3 center(bounds[i * 16], bounds[i * 16 + 1], bounds[i * 16 + 2]);
		if (i == 0) {
			box = AABB(center, Vector3());
		} else {
			box.expand_to(center);
		}
	}
	LocalVector<int> source_of;
	source_of.resize(cluster_count);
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
			LocalVector<int> &unit_deps = units[source_of[i]].deps;
			if (!unit_deps.has(unit_of[i])) {
				unit_deps.push_back(unit_of[i]);
			}
		}
	}
	LocalVector<int> unit_order;
	unit_order.resize(unit_count);
	for (int u = 0; u < unit_count; u++) {
		ERR_FAIL_COND_V(units[u].clusters.is_empty() || units[u].index_count > SLOT_INDICES, ERR_INVALID_DATA);
		unit_order[u] = u;
	}
	SortArray<int, UnitOrder> sorter;
	sorter.compare.units = units.ptr();
	sorter.sort(unit_order.ptr(), unit_count);

	// Pack units into pages, each page with its own vertices.
	LocalVector<Page> pages;
	LocalVector<uint32_t> page_vertices; // Surface vertex of each page vertex.
	LocalVector<uint32_t> page_vertex_from;
	LocalVector<uint16_t> page_indices; // Page-local.
	LocalVector<uint32_t> page_index_from;
	LocalVector<uint32_t> page_mark; // Per vertex: the page that has it.
	page_mark.resize(vertex_count);
	LocalVector<uint32_t> unit_mark; // Per vertex: the unit last counted.
	unit_mark.resize(vertex_count);
	LocalVector<uint32_t> local_of;
	local_of.resize(vertex_count);
	for (uint32_t v = 0; v < vertex_count; v++) {
		page_mark[v] = NONE;
		unit_mark[v] = NONE;
	}
	LocalVector<uint32_t> page_of_unit;
	page_of_unit.resize(unit_count);
	LocalVector<Cluster> cluster_records;
	cluster_records.resize(cluster_count);
	LocalVector<uint8_t> page_has_root;
	uint32_t total_indices = 0;
	for (int k = 0; k < unit_count; k++) {
		const int u = unit_order[k];
		const Unit &unit = units[u];
		uint32_t new_vertices = 0;
		uint32_t unit_vertices = 0;
		const uint32_t current = pages.is_empty() ? NONE : pages.size() - 1;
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
		ERR_FAIL_COND_V_MSG(unit_vertices > SLOT_VERTICES, ERR_INVALID_DATA, "Cluster LOD group has too many vertices to page.");
		if (current == NONE || pages[current].vertex_count + new_vertices > SLOT_VERTICES || pages[current].index_count + unit.index_count > SLOT_INDICES) {
			pages.push_back(Page());
			page_vertex_from.push_back(page_vertices.size());
			page_index_from.push_back(page_indices.size());
			page_has_root.push_back(0);
		}
		const uint32_t p = pages.size() - 1;
		Page &page = pages[p];
		page_of_unit[u] = p;
		if (unit.root) {
			page_has_root[p] = 1;
		}
		for (int c : unit.clusters) {
			cluster_records[c].page = p;
			cluster_records[c].first = page.index_count;
			const int32_t *ci = indices + info[c * 4 + 0];
			for (int j = 0; j < info[c * 4 + 1]; j++) {
				const uint32_t v = ci[j];
				if (page_mark[v] != p) {
					page_mark[v] = p;
					local_of[v] = page.vertex_count++;
					page_vertices.push_back(v);
				}
				page_indices.push_back(uint16_t(local_of[v]));
			}
			page.index_count += info[c * 4 + 1];
		}
		total_indices += unit.index_count;
	}
	for (int i = 0; i < cluster_count; i++) {
		cluster_records[i].source_page = source_of[i] >= 0 ? page_of_unit[source_of[i]] : NONE;
	}

	// Page dependencies: the pages of the coarser units its groups refine.
	LocalVector<uint32_t> page_deps;
	{
		LocalVector<LocalVector<int>> units_of_page;
		units_of_page.resize(pages.size());
		for (int u = 0; u < unit_count; u++) {
			units_of_page[page_of_unit[u]].push_back(u);
		}
		LocalVector<uint32_t> dep_mark;
		dep_mark.resize(pages.size());
		for (uint32_t p = 0; p < pages.size(); p++) {
			dep_mark[p] = NONE;
		}
		for (uint32_t p = 0; p < pages.size(); p++) {
			Page &page = pages[p];
			page.dep_from = page_deps.size();
			for (int u : units_of_page[p]) {
				for (int d : units[u].deps) {
					const uint32_t dp = page_of_unit[d];
					if (dp != p && dep_mark[dp] != p) {
						ERR_FAIL_COND_V(dp > p, ERR_BUG); // Packed coarse first.
						dep_mark[dp] = p;
						page_deps.push_back(dp);
					}
				}
			}
			page.dep_count = page_deps.size() - page.dep_from;
		}
	}

	// Pinned: the pages with roots and the coarsest pages up to 1/64 of the data (any prefix is closed under dependencies).
	uint32_t pinned = 0;
	uint32_t pinned_indices = 0;
	while (pinned < pages.size() && (page_has_root[pinned] || pinned_indices + pages[pinned].index_count <= total_indices / 64)) {
		pinned_indices += pages[pinned].index_count;
		pinned++;
	}
	pinned = MAX(pinned, 1u);

	// Layout.
	uint64_t pos = HEADER_SIZE + uint64_t(pages.size()) * 24 + uint64_t(page_deps.size()) * 4 + uint64_t(cluster_count) * 12;
	for (Page &page : pages) {
		page.offset = pos;
		pos += align4(uint64_t(page.vertex_count) * (vs + ns + as) + uint64_t(page.index_count) * sizeof(uint16_t));
	}
	const uint64_t vertices_offset = pos;
	pos += uint64_t(page_vertices.size()) * 4;
	const uint64_t lods_at = pos;
	for (const RenderingServerTypes::SurfaceData::LOD &lod : p_surface.lods) {
		pos += 8 + align4(lod.index_data.size());
	}
	ERR_FAIL_COND_V(r_data.resize_initialized(pos) != OK, ERR_OUT_OF_MEMORY);

	Writer w;
	w.ptr = r_data.ptrw();
	w.u32(MAGIC);
	w.u32(VERSION);
	w.u64(p_surface.format);
	w.u32(p_surface.primitive);
	w.u32(vertex_count);
	w.u32(p_surface.index_count);
	w.u32(vs);
	w.u32(ns);
	w.u32(as);
	w.u32(pages.size());
	w.u32(pinned);
	w.u32(cluster_count);
	w.u32(page_deps.size());
	w.u32(p_surface.lods.size());
	w.u32(0);
	w.u64(vertices_offset);
	w.u64(lods_at);
	CRASH_COND(w.pos != HEADER_SIZE);
	for (const Page &page : pages) {
		w.u32(page.vertex_count);
		w.u32(page.index_count);
		w.u32(page.dep_from);
		w.u32(page.dep_count);
		w.u64(page.offset);
	}
	w.bytes(page_deps.ptr(), page_deps.size() * 4);
	for (const Cluster &c : cluster_records) {
		w.u32(c.page);
		w.u32(c.source_page);
		w.u32(c.first);
	}
	const uint8_t *vertex_data = p_surface.vertex_data.ptr();
	const uint8_t *normal_data = vertex_data + uint64_t(vertex_count) * vs;
	const uint8_t *attrib_data = p_surface.attribute_data.ptr();
	for (uint32_t p = 0; p < pages.size(); p++) {
		const Page &page = pages[p];
		CRASH_COND(w.pos != page.offset);
		const uint32_t *verts = page_vertices.ptr() + page_vertex_from[p];
		for (uint32_t j = 0; j < page.vertex_count; j++) {
			w.bytes(vertex_data + uint64_t(verts[j]) * vs, vs);
		}
		for (uint32_t j = 0; j < page.vertex_count && ns; j++) {
			w.bytes(normal_data + uint64_t(verts[j]) * ns, ns);
		}
		for (uint32_t j = 0; j < page.vertex_count && as; j++) {
			w.bytes(attrib_data + uint64_t(verts[j]) * as, as);
		}
		w.bytes(page_indices.ptr() + page_index_from[p], page.index_count * sizeof(uint16_t));
		w.pos = align4(w.pos);
	}
	w.bytes(page_vertices.ptr(), page_vertices.size() * 4);
	for (const RenderingServerTypes::SurfaceData::LOD &lod : p_surface.lods) {
		uint32_t edge;
		memcpy(&edge, &lod.edge_length, 4);
		w.u32(edge);
		w.u32(lod.index_data.size());
		w.bytes(lod.index_data.ptr(), lod.index_data.size());
		w.pos = align4(w.pos);
	}
	CRASH_COND(w.pos != pos);
	return OK;
}

Error ClusterLODPages::_parse(const uint8_t *p_header, uint64_t p_size, const Ref<FileAccess> &p_file) {
	ERR_FAIL_COND_V(p_size < HEADER_SIZE || read_u32(p_header) != MAGIC, ERR_FILE_UNRECOGNIZED);
	ERR_FAIL_COND_V(read_u32(p_header + 4) != VERSION, ERR_FILE_UNRECOGNIZED);
	format = read_u64(p_header + 8);
	primitive = read_u32(p_header + 16);
	vertex_count = read_u32(p_header + 20);
	index_count = read_u32(p_header + 24);
	vertex_stride = read_u32(p_header + 28);
	normal_stride = read_u32(p_header + 32);
	attrib_stride = read_u32(p_header + 36);
	const uint32_t page_count = read_u32(p_header + 40);
	pinned_count = read_u32(p_header + 44);
	const uint32_t cluster_count = read_u32(p_header + 48);
	const uint32_t dep_count = read_u32(p_header + 52);
	lod_count = read_u32(p_header + 56);
	page_vertices_offset = read_u64(p_header + 64);
	lods_offset = read_u64(p_header + 72);
	file_size = p_size;

	const uint64_t tables = uint64_t(page_count) * 24 + uint64_t(dep_count) * 4 + uint64_t(cluster_count) * 12;
	ERR_FAIL_COND_V(page_count == 0 || pinned_count == 0 || pinned_count > page_count || HEADER_SIZE + tables > p_size, ERR_FILE_CORRUPT);
	Vector<uint8_t> table_data;
	const uint8_t *t;
	if (p_file.is_valid()) {
		table_data.resize(tables);
		p_file->seek(HEADER_SIZE);
		ERR_FAIL_COND_V(p_file->get_buffer(table_data.ptrw(), tables) != tables, ERR_FILE_CORRUPT);
		t = table_data.ptr();
	} else {
		t = p_header + HEADER_SIZE;
	}
	pages.resize(page_count);
	for (uint32_t p = 0; p < page_count; p++) {
		Page &page = pages[p];
		page.vertex_count = read_u32(t);
		page.index_count = read_u32(t + 4);
		page.dep_from = read_u32(t + 8);
		page.dep_count = read_u32(t + 12);
		page.offset = read_u64(t + 16);
		t += 24;
		ERR_FAIL_COND_V(page.vertex_count > SLOT_VERTICES || page.index_count > SLOT_INDICES || uint64_t(page.dep_from) + page.dep_count > dep_count || page.offset + get_page_size(p) > p_size, ERR_FILE_CORRUPT);
	}
	deps.resize(dep_count);
	for (uint32_t d = 0; d < dep_count; d++) {
		deps[d] = read_u32(t);
		t += 4;
		ERR_FAIL_COND_V(deps[d] >= page_count, ERR_FILE_CORRUPT);
	}
	clusters.resize(cluster_count);
	for (uint32_t c = 0; c < cluster_count; c++) {
		Cluster &cluster = clusters[c];
		cluster.page = read_u32(t);
		cluster.source_page = read_u32(t + 4);
		cluster.first = read_u32(t + 8);
		t += 12;
		ERR_FAIL_COND_V(cluster.page >= page_count || (cluster.source_page != NONE && cluster.source_page >= page_count) || cluster.first > pages[cluster.page].index_count, ERR_FILE_CORRUPT);
	}
	return OK;
}

Error ClusterLODPages::open_file(const String &p_path) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ);
	ERR_FAIL_COND_V_MSG(f.is_null(), ERR_FILE_CANT_OPEN, vformat("Cannot open cluster LOD pages '%s'.", p_path));
	uint8_t header[HEADER_SIZE];
	ERR_FAIL_COND_V(f->get_buffer(header, HEADER_SIZE) != HEADER_SIZE, ERR_FILE_CORRUPT);
	path = p_path;
	memory = Vector<uint8_t>();
	return _parse(header, f->get_length(), f);
}

Error ClusterLODPages::open_memory(const Vector<uint8_t> &p_data) {
	path = String();
	memory = p_data;
	return _parse(memory.ptr(), memory.size(), Ref<FileAccess>());
}

uint64_t ClusterLODPages::get_page_size(uint32_t p_page) const {
	const Page &page = pages[p_page];
	return uint64_t(page.vertex_count) * (vertex_stride + normal_stride + attrib_stride) + uint64_t(page.index_count) * sizeof(uint16_t);
}

Error ClusterLODPages::read_page(uint32_t p_page, Vector<uint8_t> &r_data, Ref<FileAccess> &r_file) const {
	ERR_FAIL_UNSIGNED_INDEX_V(p_page, pages.size(), ERR_INVALID_PARAMETER);
	const uint64_t size = get_page_size(p_page);
	r_data.resize(size);
	if (!is_file()) {
		memcpy(r_data.ptrw(), memory.ptr() + pages[p_page].offset, size);
		return OK;
	}
	if (r_file.is_null() || r_file->get_path() != path) {
		r_file = FileAccess::open(path, FileAccess::READ);
		ERR_FAIL_COND_V_MSG(r_file.is_null(), ERR_FILE_CANT_OPEN, vformat("Cannot open cluster LOD pages '%s'.", path));
	}
	r_file->seek(pages[p_page].offset);
	ERR_FAIL_COND_V(r_file->get_buffer(r_data.ptrw(), size) != size, ERR_FILE_CORRUPT);
	return OK;
}

Error ClusterLODPages::rebuild(RenderingServerTypes::SurfaceData &r_surface) const {
	Vector<uint8_t> file_data;
	const uint8_t *data = memory.ptr();
	if (is_file()) {
		Error err;
		file_data = FileAccess::get_file_as_bytes(path, &err);
		ERR_FAIL_COND_V_MSG(err != OK || uint64_t(file_data.size()) != file_size, ERR_FILE_CORRUPT, vformat("Cannot read cluster LOD pages '%s'.", path));
		data = file_data.ptr();
	}
	const int cluster_count = r_surface.cluster_info.size() / 4;
	ERR_FAIL_COND_V(uint32_t(cluster_count) != clusters.size(), ERR_INVALID_DATA);
	ERR_FAIL_COND_V(page_vertices_offset > file_size || lods_offset > file_size, ERR_FILE_CORRUPT);

	r_surface.format = format;
	r_surface.primitive = RSE::PrimitiveType(primitive);
	r_surface.vertex_count = vertex_count;
	const uint32_t vs = vertex_stride;
	const uint32_t ns = normal_stride;
	const uint32_t as = attrib_stride;
	r_surface.vertex_data.resize_initialized(uint64_t(vertex_count) * (vs + ns));
	r_surface.attribute_data.resize_initialized(uint64_t(vertex_count) * as);
	uint8_t *vertex_data = r_surface.vertex_data.ptrw();
	uint8_t *normal_data = vertex_data + uint64_t(vertex_count) * vs;
	uint8_t *attrib_data = r_surface.attribute_data.ptrw();

	// Vertices, and per page its vertices' numbers in the surface.
	LocalVector<uint32_t> page_vertex_from;
	page_vertex_from.resize(pages.size());
	uint64_t total_vertices = 0;
	for (uint32_t p = 0; p < pages.size(); p++) {
		page_vertex_from[p] = total_vertices;
		total_vertices += pages[p].vertex_count;
	}
	ERR_FAIL_COND_V(page_vertices_offset + total_vertices * 4 > file_size, ERR_FILE_CORRUPT);
	const uint8_t *vertex_numbers = data + page_vertices_offset;
	for (uint32_t p = 0; p < pages.size(); p++) {
		const Page &page = pages[p];
		const uint8_t *src = data + page.offset;
		for (uint32_t j = 0; j < page.vertex_count; j++) {
			const uint32_t v = read_u32(vertex_numbers + (uint64_t(page_vertex_from[p]) + j) * 4);
			ERR_FAIL_COND_V(v >= vertex_count, ERR_FILE_CORRUPT);
			memcpy(vertex_data + uint64_t(v) * vs, src + uint64_t(j) * vs, vs);
			if (ns) {
				memcpy(normal_data + uint64_t(v) * ns, page_normals(src, p) + uint64_t(j) * ns, ns);
			}
			if (as) {
				memcpy(attrib_data + uint64_t(v) * as, page_attributes(src, p) + uint64_t(j) * as, as);
			}
		}
	}

	// Cluster indices (at the offsets of the cluster info) and the surface's indices (the finest clusters).
	const int32_t *info = r_surface.cluster_info.ptr();
	int64_t cluster_index_count = 0;
	for (int c = 0; c < cluster_count; c++) {
		cluster_index_count = MAX(cluster_index_count, int64_t(info[c * 4 + 0]) + info[c * 4 + 1]);
	}
	r_surface.cluster_indices.resize(cluster_index_count);
	int32_t *ci = r_surface.cluster_indices.ptrw();
	LocalVector<uint32_t> surface_indices;
	for (int c = 0; c < cluster_count; c++) {
		const Cluster &cluster = clusters[c];
		const Page &page = pages[cluster.page];
		ERR_FAIL_COND_V(info[c * 4 + 0] < 0 || cluster.first + uint32_t(info[c * 4 + 1]) > page.index_count, ERR_FILE_CORRUPT);
		const uint16_t *local = page_indices(data + page.offset, cluster.page) + cluster.first;
		for (int j = 0; j < info[c * 4 + 1]; j++) {
			ERR_FAIL_COND_V(local[j] >= page.vertex_count, ERR_FILE_CORRUPT);
			const uint32_t v = read_u32(vertex_numbers + (uint64_t(page_vertex_from[cluster.page]) + local[j]) * 4);
			ci[info[c * 4 + 0] + j] = v;
			if (info[c * 4 + 2] == 0) {
				surface_indices.push_back(v);
			}
		}
	}
	const bool is_index_16 = vertex_count <= 65536 && vertex_count > 0;
	r_surface.index_count = surface_indices.size();
	r_surface.index_data.resize(surface_indices.size() * (is_index_16 ? 2 : 4));
	if (is_index_16) {
		uint16_t *w = reinterpret_cast<uint16_t *>(r_surface.index_data.ptrw());
		for (uint32_t i = 0; i < surface_indices.size(); i++) {
			w[i] = surface_indices[i];
		}
	} else {
		memcpy(r_surface.index_data.ptrw(), surface_indices.ptr(), surface_indices.size() * 4);
	}

	// Mesh LODs.
	r_surface.lods.clear();
	uint64_t pos = lods_offset;
	for (uint32_t l = 0; l < lod_count; l++) {
		ERR_FAIL_COND_V(pos + 8 > file_size, ERR_FILE_CORRUPT);
		RenderingServerTypes::SurfaceData::LOD lod;
		const uint32_t edge = read_u32(data + pos);
		memcpy(&lod.edge_length, &edge, 4);
		const uint32_t size = read_u32(data + pos + 4);
		ERR_FAIL_COND_V(pos + 8 + size > file_size, ERR_FILE_CORRUPT);
		lod.index_data.resize(size);
		memcpy(lod.index_data.ptrw(), data + pos + 8, size);
		r_surface.lods.push_back(lod);
		pos += 8 + align4(size);
	}
	return OK;
}
