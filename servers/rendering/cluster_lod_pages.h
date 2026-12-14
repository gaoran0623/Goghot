/**************************************************************************/
/*  cluster_lod_pages.h                                                   */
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

#pragma once

#include "core/io/file_access.h"
#include "core/object/ref_counted.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/rendering_server_types.h"

// A cluster LOD surface split into pages for streaming: the DAG's groups packed coarse first into pages of at
// most SLOT_VERTICES vertices and SLOT_INDICES indices, each page with its own vertices, so a page can be
// uploaded to any slot of a pool. Built from a surface (kept in memory, or written to a file at import) and
// read page by page; the full surface data can be rebuilt from it.
//
// File / memory layout (little endian):
//   header (HEADER_SIZE bytes), page table, page dependencies, per cluster (page, source page, first index),
//   page data (per page: positions, normals, attributes of its vertices, then its indices as uint16, page-local,
//   padded to 4 bytes), per page its vertices' numbers in the surface, the surface's mesh LODs.
class ClusterLODPages : public RefCounted {
public:
	static constexpr uint32_t SLOT_VERTICES = 3072;
	static constexpr uint32_t SLOT_INDICES = 12288; // Also in cluster_lod_cut.glsl.
	static constexpr uint32_t NONE = 0xFFFFFFFF;
	static constexpr uint64_t MIN_BYTES = 4 * 1024 * 1024; // Smaller surfaces are not paged.

	struct Page {
		uint32_t vertex_count = 0;
		uint32_t index_count = 0;
		uint32_t dep_from = 0; // In deps: the coarser pages this one refines.
		uint32_t dep_count = 0;
		uint64_t offset = 0; // Of its data.
	};
	struct Cluster {
		uint32_t page = 0;
		uint32_t source_page = NONE; // Page of the finer group the cluster replaces.
		uint32_t first = 0; // First index within the page.
	};

	uint64_t format = 0;
	uint32_t primitive = 0;
	uint32_t vertex_count = 0; // Of the surface.
	uint32_t index_count = 0;
	uint32_t vertex_stride = 0;
	uint32_t normal_stride = 0;
	uint32_t attrib_stride = 0;
	uint32_t pinned_count = 0; // Pages 0..pinned_count-1: the roots and the coarsest pages, always resident.
	LocalVector<Page> pages;
	LocalVector<uint32_t> deps;
	LocalVector<Cluster> clusters;

private:
	static constexpr uint32_t MAGIC = 0x504C4347; // "GCLP"
	static constexpr uint32_t VERSION = 1;
	static constexpr uint32_t HEADER_SIZE = 80;

	String path; // Read from this file, or from memory.
	Vector<uint8_t> memory;
	uint64_t page_vertices_offset = 0;
	uint64_t lods_offset = 0;
	uint32_t lod_count = 0;
	uint64_t file_size = 0;

	Error _parse(const uint8_t *p_header, uint64_t p_size, const Ref<FileAccess> &p_file);

public:
	// Surfaces worth paging: large static triangle surfaces with a cluster LOD.
	static bool is_pageable(const RenderingServerTypes::SurfaceData &p_surface);
	// The whole paged form of the surface (as written to a file).
	static Error build(const RenderingServerTypes::SurfaceData &p_surface, Vector<uint8_t> &r_data);

	Error open_file(const String &p_path);
	Error open_memory(const Vector<uint8_t> &p_data);
	bool is_file() const { return !path.is_empty(); }
	const String &get_path() const { return path; }
	uint64_t get_page_size(uint32_t p_page) const;

	// Reads a page's data. With a file, p_file is reused between calls (opened when null or another file).
	Error read_page(uint32_t p_page, Vector<uint8_t> &r_data, Ref<FileAccess> &r_file) const;
	// Views into a page's data.
	const uint8_t *page_normals(const uint8_t *p_data, uint32_t p_page) const { return p_data + uint64_t(pages[p_page].vertex_count) * vertex_stride; }
	const uint8_t *page_attributes(const uint8_t *p_data, uint32_t p_page) const { return p_data + uint64_t(pages[p_page].vertex_count) * (vertex_stride + normal_stride); }
	const uint16_t *page_indices(const uint8_t *p_data, uint32_t p_page) const { return reinterpret_cast<const uint16_t *>(p_data + uint64_t(pages[p_page].vertex_count) * (vertex_stride + normal_stride + attrib_stride)); }

	// Fills the vertex, attribute and index data, mesh LODs and cluster indices of r_surface (which has the
	// surface's format, AABB, UV scale and cluster info / bounds).
	Error rebuild(RenderingServerTypes::SurfaceData &r_surface) const;
};
