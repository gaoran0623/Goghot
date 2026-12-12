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
#include "servers/rendering/rendering_server.h"

using namespace RendererRD;

namespace {

constexpr uint32_t REFRESH_FRAMES = 32; // Cuts are remade this often, so every view reports the pages it uses.
constexpr uint32_t UNUSED_FRAMES = 2 * REFRESH_FRAMES; // Pages no view used for this long can be evicted.
constexpr uint32_t IDLE_FRAMES = 600; // A surface no view drew for this long goes back to its pinned pages.
constexpr uint32_t INSTALLS_PER_FRAME = 64; // Pages, for all surfaces.
constexpr uint32_t MIN_EXTRA_SLOTS = 16;
constexpr uint32_t MAX_READS = 64; // Page reads queued or running, for all surfaces.
constexpr uint32_t MAX_LOADED = 256; // Pages read and waiting for a slot, per surface.

} // namespace

bool MeshStorage::_cluster_stream_setup(Mesh *p_mesh, Mesh::Surface &s, const Ref<ClusterLODPages> &p_pages, const LocalVector<int> &p_order, Vector<uint8_t> &r_clusters) {
	typedef ClusterStream CS;
	const ClusterLODPages &src = **p_pages;
	const int cluster_count = s.cluster_lod->cluster_count;
	ERR_FAIL_COND_V(int(src.clusters.size()) != cluster_count || src.format != s.format, false);
	const int32_t *info = s.cluster_lod->info.ptr();
	const float *bounds = s.cluster_lod->bounds.ptr();
	const uint32_t pinned = src.pinned_count;
	for (int i = 0; i < cluster_count; i++) {
		ERR_FAIL_COND_V(src.clusters[i].first + uint32_t(info[i * 4 + 1]) > src.pages[src.clusters[i].page].index_count, false);
	}

	// The pinned pages: uploaded now, and the surface's own indices and mesh LODs are cuts of them.
	LocalVector<Vector<uint8_t>> pinned_data;
	pinned_data.resize(pinned);
	{
		Ref<FileAccess> f;
		for (uint32_t p = 0; p < pinned; p++) {
			ERR_FAIL_COND_V(src.read_page(p, pinned_data[p], f) != OK, false);
		}
	}
	auto add_cluster = [&](int p_cluster, LocalVector<uint32_t> &r_indices) {
		const ClusterLODPages::Cluster &cl = src.clusters[p_cluster];
		const uint16_t *pi = src.page_indices(pinned_data[cl.page].ptr(), cl.page) + cl.first;
		for (int j = 0; j < info[p_cluster * 4 + 1]; j++) {
			r_indices.push_back(cl.page * CS::SLOT_VERTICES + pi[j]);
		}
	};

	// The surface's own indices: the finest cut of the pinned pages (drawn where clusters are not).
	LocalVector<uint32_t> fallback;
	float fallback_error = 0.0;
	for (int i = 0; i < cluster_count; i++) {
		const ClusterLODPages::Cluster &cl = src.clusters[i];
		if (cl.page < pinned && (cl.source_page == CS::NONE || cl.source_page >= pinned)) {
			add_cluster(i, fallback);
			fallback_error = MAX(fallback_error, bounds[i * 16 + 4]);
		}
	}
	ERR_FAIL_COND_V(fallback.is_empty(), false);
	// Coarser cuts of the pinned pages at doubling errors: the surface's mesh LODs, so instances far enough
	// away draw one of them (one draw, no cut to pick), as surfaces that are not streamed do.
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
				complete = src.clusters[i].page < pinned;
				if (complete) {
					add_cluster(i, cut);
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
		const ClusterLODPages::Cluster &cl = src.clusters[p_order[j]];
		memcpy(&c[j * 16 + 14], &cl.first, sizeof(uint32_t));
		cp[j * 2 + 0] = cl.page;
		cp[j * 2 + 1] = cl.source_page;
	}

	ClusterStream *st = memnew(ClusterStream);
	st->id = cluster_stream_next_id++;
	st->source = p_pages;
	st->vertex_stride = src.vertex_stride;
	st->normal_stride = src.normal_stride;
	st->attrib_stride = src.attrib_stride;
	st->pages.resize(src.pages.size());
	st->pinned_count = pinned;

	// The surface's buffers become the pools.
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
		const ClusterLODPages::Page &page = src.pages[p];
		for (uint32_t d = 0; d < page.dep_count; d++) {
			st->pages[src.deps[page.dep_from + d]].resident_dependents++;
		}
		_cluster_stream_upload(s, p, p, pinned_data[p].ptr());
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
	print_verbose(vformat("Cluster LOD streaming: %d pages, %d pinned (%d of %d triangles), pool %.1f MiB, %s.", st->pages.size(), pinned, fallback.size() / 3, src.index_count / 3, st->pool_bytes / 1048576.0, src.is_file() ? "from " + src.get_path() : String("in RAM")));
	return true;
}

RenderingServerTypes::SurfaceData MeshStorage::_cluster_stream_rebuild(const Mesh::Surface &s) const {
	RenderingServerTypes::SurfaceData d;
	d.format = s.format;
	d.primitive = s.primitive;
	d.aabb = s.aabb;
	d.uv_scale = s.uv_scale;
	d.cluster_info = s.cluster_lod->info;
	d.cluster_bounds = s.cluster_lod->bounds;
	ERR_FAIL_COND_V(s.cluster_lod->stream->source->rebuild(d) != OK, RenderingServerTypes::SurfaceData());
	return d;
}

void MeshStorage::_cluster_stream_free(Mesh::Surface &s, bool p_restore, const RenderingServerTypes::SurfaceData *p_data) {
	ClusterStream *st = s.cluster_lod->stream;
	if (!st) {
		return;
	}
	RenderingServerTypes::SurfaceData rebuilt;
	if (p_restore && !p_data) {
		rebuilt = _cluster_stream_rebuild(s);
		p_data = &rebuilt;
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
		const RenderingServerTypes::SurfaceData &d = *p_data;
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
			const ClusterLODPages::Page &info = st->source->pages[p];
			for (uint32_t d = 0; d < info.dep_count; d++) {
				st->pages[st->source->deps[info.dep_from + d]].resident_dependents++;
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

void MeshStorage::_cluster_stream_upload(Mesh::Surface &s, uint32_t p_page, uint32_t p_slot, const uint8_t *p_data) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	const ClusterLODPages &src = **st->source;
	const ClusterLODPages::Page &page = src.pages[p_page];
	const uint32_t vs = st->vertex_stride;
	const uint32_t ns = st->normal_stride;
	const uint32_t as = st->attrib_stride;
	const uint32_t n = page.vertex_count;
	RD::get_singleton()->buffer_update(s.vertex_buffer, uint64_t(p_slot) * CS::SLOT_VERTICES * vs, n * vs, p_data);
	if (ns) {
		RD::get_singleton()->buffer_update(s.vertex_buffer, uint64_t(s.vertex_count) * vs + uint64_t(p_slot) * CS::SLOT_VERTICES * ns, n * ns, src.page_normals(p_data, p_page));
	}
	if (as) {
		RD::get_singleton()->buffer_update(s.attribute_buffer, uint64_t(p_slot) * CS::SLOT_VERTICES * as, n * as, src.page_attributes(p_data, p_page));
	}
	LocalVector<uint32_t> indices;
	indices.resize(page.index_count);
	const uint16_t *local = src.page_indices(p_data, p_page);
	const uint32_t base = p_slot * CS::SLOT_VERTICES;
	for (uint32_t j = 0; j < page.index_count; j++) {
		indices[j] = base + local[j];
	}
	RD::get_singleton()->buffer_update(s.cluster_lod->index_buffer, uint64_t(p_slot) * CS::SLOT_INDICES * sizeof(uint32_t), page.index_count * sizeof(uint32_t), indices.ptr());
}

void MeshStorage::_cluster_io_thread(void *p_userdata) {
	ClusterStreamIO *io = static_cast<ClusterStreamIO *>(p_userdata);
	Ref<FileAccess> file;
	while (true) {
		io->semaphore.wait();
		if (io->exit.is_set()) {
			break;
		}
		ClusterStreamIO::Request request;
		{
			MutexLock lock(io->mutex);
			if (io->request_from >= io->requests.size()) {
				continue;
			}
			request = io->requests[io->request_from++];
			if (io->request_from == io->requests.size()) {
				io->requests.clear();
				io->request_from = 0;
			}
		}
		ClusterStreamIO::Result result;
		result.id = request.id;
		result.page = request.page;
		if (request.source->read_page(request.page, result.data, file) != OK) {
			result.data = Vector<uint8_t>(); // Read again when asked again.
		}
		MutexLock lock(io->mutex);
		io->results.push_back(result);
	}
}

void MeshStorage::_cluster_stream_read(Mesh::Surface &s, uint32_t p_page) {
	ClusterStream *st = s.cluster_lod->stream;
	if (st->pages[p_page].reading || st->loaded.has(p_page)) {
		return;
	}
	if (!cluster_io) {
		cluster_io = memnew(ClusterStreamIO);
		cluster_io->thread.start(&MeshStorage::_cluster_io_thread, cluster_io);
	}
	MutexLock lock(cluster_io->mutex);
	if (cluster_io->in_flight >= MAX_READS) {
		return;
	}
	cluster_io->in_flight++;
	ClusterStreamIO::Request request;
	request.id = st->id;
	request.page = p_page;
	request.source = st->source;
	cluster_io->requests.push_back(request);
	st->pages[p_page].reading = true;
	cluster_io->semaphore.post();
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
	const ClusterLODPages::Page &info = st->source->pages[best];
	for (uint32_t d = 0; d < info.dep_count; d++) {
		st->pages[st->source->deps[info.dep_from + d]].resident_dependents--;
	}
	st->table_dirty = true;
	return slot;
}

bool MeshStorage::_cluster_stream_install(Mesh::Surface &s, uint32_t p_page, uint64_t p_frame, uint32_t &r_budget) {
	typedef ClusterStream CS;
	ClusterStream *st = s.cluster_lod->stream;
	const ClusterLODPages &src = **st->source;
	st->pages[p_page].last_used = p_frame; // Also keeps it while the pages refining it come in.
	if (st->pages[p_page].slot != CS::NONE) {
		return true;
	}
	// The coarser pages first: a page only becomes resident after the ones it refines.
	const ClusterLODPages::Page &info = src.pages[p_page];
	bool deps_resident = true;
	for (uint32_t d = 0; d < info.dep_count; d++) {
		if (!_cluster_stream_install(s, src.deps[info.dep_from + d], p_frame, r_budget)) {
			deps_resident = false; // Keep going: their reads can run together.
		}
	}
	// The page's data: read from the file on the worker thread, or from RAM.
	HashMap<uint32_t, Vector<uint8_t>>::Iterator loaded = st->loaded.find(p_page);
	Vector<uint8_t> data;
	if (loaded) {
		data = loaded->value;
	} else if (src.is_file()) {
		_cluster_stream_read(s, p_page);
		return false;
	}
	if (!deps_resident || r_budget == 0) {
		return false;
	}
	if (!loaded) {
		Ref<FileAccess> none;
		ERR_FAIL_COND_V(src.read_page(p_page, data, none) != OK, false);
	}
	const uint32_t slot = _cluster_stream_alloc_slot(s, p_frame);
	if (slot == CS::NONE) {
		return false;
	}
	_cluster_stream_upload(s, p_page, slot, data.ptr());
	if (loaded) {
		st->loaded.remove(loaded);
	}
	CS::Page &page = st->pages[p_page];
	page.slot = slot;
	for (uint32_t d = 0; d < info.dep_count; d++) {
		st->pages[src.deps[info.dep_from + d]].resident_dependents++;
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
		if (r_budget == 0) {
			break;
		}
		// Pages not read yet are queued for reading (and installed when read): go on with the next.
		if (!_cluster_stream_install(s, r.page, p_frame, r_budget) && !st->source->is_file()) {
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
			// Set again from its pages made whole: the surface gets its own buffers back, the clusters stay.
			const RenderingServerTypes::SurfaceData original = _cluster_stream_rebuild(s);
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
	if (cluster_io) {
		// Pages read since the last frame.
		LocalVector<ClusterStreamIO::Result> results;
		{
			MutexLock lock(cluster_io->mutex);
			results = cluster_io->results;
			cluster_io->results.clear();
			cluster_io->in_flight -= results.size();
		}
		for (ClusterStreamIO::Result &r : results) {
			HashMap<uint64_t, Mesh::Surface *>::Iterator it = cluster_streams.find(r.id);
			if (!it) {
				continue; // Freed meanwhile.
			}
			ClusterStream *st = it->value->cluster_lod->stream;
			st->pages[r.page].reading = false;
			if (!r.data.is_empty() && st->loaded.size() < MAX_LOADED) {
				st->loaded.insert(r.page, r.data);
			}
		}
	}
	for (KeyValue<uint64_t, Mesh::Surface *> &E : cluster_streams) {
		Mesh::Surface &s = *E.value;
		ClusterStream *st = s.cluster_lod->stream;
		if (!st->loaded.is_empty()) {
			// Install what was read, coarse first (a page waits for the pages it refines).
			LocalVector<uint32_t> ready;
			for (const KeyValue<uint32_t, Vector<uint8_t>> &L : st->loaded) {
				ready.push_back(L.key);
			}
			ready.sort();
			for (uint32_t p : ready) {
				if (budget == 0) {
					break;
				}
				_cluster_stream_install(s, p, frame, budget);
			}
		}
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
			st->loaded.clear();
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
