/**************************************************************************/
/*  cluster_lod_import_plugin.cpp                                         */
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

#include "cluster_lod_import_plugin.h"

#include "../mesh_cluster_lod.h"

#include "core/io/resource_saver.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"

void ClusterLODImportPlugin::get_import_options(const String &p_path, List<ResourceImporter::ImportOption> *r_options) {
	r_options->push_back(ResourceImporter::ImportOption(PropertyInfo(Variant::BOOL, "cluster_lod/enabled"), false));
	r_options->push_back(ResourceImporter::ImportOption(PropertyInfo(Variant::INT, "cluster_lod/min_triangles", PROPERTY_HINT_RANGE, "256,1000000,1,or_greater"), 20000));
}

void ClusterLODImportPlugin::post_process(Node *p_scene, const HashMap<StringName, Variant> &p_options) {
	if (!p_options.has("cluster_lod/enabled") || !bool(p_options["cluster_lod/enabled"])) {
		return;
	}
	const int min_triangles = p_options.has("cluster_lod/min_triangles") ? int(p_options["cluster_lod/min_triangles"]) : 20000;

	HashSet<ObjectID> done;
	TypedArray<Node> nodes = p_scene->find_children("*", "MeshInstance3D", true, false);
	for (int i = 0; i < nodes.size(); i++) {
		MeshInstance3D *mi = Object::cast_to<MeshInstance3D>(nodes[i]);
		Ref<ArrayMesh> mesh;
		if (mi) {
			mesh = mi->get_mesh();
		}
		if (mesh.is_null() || done.has(mesh->get_instance_id())) {
			continue;
		}
		done.insert(mesh->get_instance_id());
		bool changed = false;
		int with_clusters = 0;
		for (int s = 0; s < mesh->get_surface_count(); s++) {
			if (mesh->surface_get_primitive_type(s) != Mesh::PRIMITIVE_TRIANGLES || mesh->surface_get_array_index_len(s) / 3 < min_triangles) {
				continue;
			}
			Ref<MeshClusterLOD> lod = MeshClusterLOD::build(mesh, s);
			if (lod.is_valid()) {
				lod->apply(mesh);
				changed = true;
				with_clusters++;
			}
		}
		// Depth and shadow passes draw the clusters, not the separate shadow mesh: with every surface
		// clustered it would only take memory (a full-detail copy of the positions and indices).
		if (with_clusters == mesh->get_surface_count() && mesh->get_shadow_mesh().is_valid()) {
			mesh->set_shadow_mesh(Ref<ArrayMesh>());
		}
		// Meshes saved to their own files were written before post-processing.
		if (changed && mesh->get_path().is_resource_file()) {
			ResourceSaver::save(mesh, mesh->get_path());
		}
	}
}
