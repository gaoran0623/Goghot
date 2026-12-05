/**************************************************************************/
/*  mesh_cluster_lod.h                                                    */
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

#include "core/io/resource.h"

class Mesh;

// Cluster LOD hierarchy (DAG) of one mesh surface, for virtual geometry.
//
// Level 0 splits the surface into clusters of at most max_triangles triangles. Each next level groups
// neighbouring clusters, simplifies every group to about half its triangles with the group's outer
// border locked, and splits the result into new clusters. Every level indexes the surface's own
// vertex array (simplification only drops vertices), so a cut through the hierarchy is an index list.
//
// Per cluster: its own error and sphere (of the group that produced it; level 0: 0 and its bounds)
// and its parent error and sphere (of the group it was simplified in; roots: never coarser). Errors
// grow and spheres enclose their children going up, so for any view exactly one cluster along each
// path is chosen and the cut has no cracks: a cluster is drawn when
//   projected(own) <= threshold < projected(parent), projected(e, sphere) = e / (distance to sphere).
class MeshClusterLOD : public Resource {
	GDCLASS(MeshClusterLOD, Resource);

public:
	// cluster_bounds: own sphere xyz r, own error, parent sphere xyz r, parent error,
	// normal cone axis xyz + cutoff (cos), 2 unused.
	static constexpr int BOUNDS_STRIDE = 16;
	// cluster_info: first index, index count, level, group (-1: root, never simplified further).
	static constexpr int INFO_STRIDE = 4;
	static constexpr float ROOT_ERROR = 3.0e38f;

private:
	int surface = 0;
	int vertex_count = 0;
	int level_count = 0;
	PackedInt32Array indices;
	PackedInt32Array cluster_info;
	PackedFloat32Array cluster_bounds;

protected:
	static void _bind_methods();

public:
	static Ref<MeshClusterLOD> build(const Ref<Mesh> &p_mesh, int p_surface, int p_max_triangles = 128);

	// Indices of the cut for a view position (mesh space) and an error threshold (error / distance:
	// about the size of the allowed error in radians).
	PackedInt32Array get_cut(const Vector3 &p_view_position, float p_threshold) const;
	int get_cluster_count() const;
	// Hands the hierarchy to the renderer for the mesh's surface (Forward+ then draws a per-instance cut).
	void apply(const Ref<Mesh> &p_mesh) const;
	int get_level_triangle_count(int p_level) const;

	// Edges used by exactly one triangle, vertices at the same position counted as one (crack check).
	static int count_open_edges(const PackedVector3Array &p_vertices, const PackedInt32Array &p_indices);

	void set_surface(int p_surface);
	int get_surface() const;
	void set_vertex_count(int p_count);
	int get_vertex_count() const;
	void set_level_count(int p_count);
	int get_level_count() const;
	void set_indices(const PackedInt32Array &p_indices);
	PackedInt32Array get_indices() const;
	void set_cluster_info(const PackedInt32Array &p_info);
	PackedInt32Array get_cluster_info() const;
	void set_cluster_bounds(const PackedFloat32Array &p_bounds);
	PackedFloat32Array get_cluster_bounds() const;
};
