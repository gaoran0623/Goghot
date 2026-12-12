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

#include "../cluster_lod_page_file.h"
#include "../mesh_cluster_lod.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "servers/rendering/cluster_lod_pages.h"
#include "servers/rendering/rendering_server.h"

#include "core/io/resource_saver.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"

void ClusterLODImportPlugin::get_import_options(const String &p_path, List<ResourceImporter::ImportOption> *r_options) {
	r_options->push_back(ResourceImporter::ImportOption(PropertyInfo(Variant::BOOL, "cluster_lod/enabled"), false));
	r_options->push_back(ResourceImporter::ImportOption(PropertyInfo(Variant::INT, "cluster_lod/min_triangles", PROPERTY_HINT_RANGE, "256,1000000,1,or_greater"), 20000));
}

void ClusterLODImportPlugin::_write_pages(const Ref<ArrayMesh> &p_mesh, int p_surface) {
	// Large surfaces are saved as a page file the renderer streams from; the mesh refers to it and is saved
	// without the data. Named by content, so unchanged surfaces keep their file across imports.
	const RenderingServerTypes::SurfaceData data = RS::get_singleton()->mesh_get_surface(p_mesh->get_rid(), p_surface);
	if (!ClusterLODPages::is_pageable(data)) {
		return;
	}
	Vector<uint8_t> bytes;
	ERR_FAIL_COND(ClusterLODPages::build(data, bytes) != OK);
	const String dir = ProjectSettings::get_singleton()->get_imported_files_path().path_join("cluster_pages");
	unsigned char hash[16];
	ERR_FAIL_COND(CryptoCore::md5(bytes.ptr(), bytes.size(), hash) != OK);
	const String path = dir.path_join(String::hex_encode_buffer(hash, 16) + ".clpages");
	if (!FileAccess::exists(path)) {
		DirAccess::make_dir_recursive_absolute(dir);
		Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
		ERR_FAIL_COND_MSG(f.is_null(), vformat("Cannot write cluster LOD pages to '%s'.", path));
		f->store_buffer(bytes.ptr(), bytes.size());
	}
	Ref<ClusterLODPageFile> file;
	file.instantiate();
	file->set_path(path, true);
	p_mesh->surface_set_cluster_pages(p_surface, file, data);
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
				_write_pages(mesh, s);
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

void ClusterLODExportPlugin::_export_begin(const HashSet<String> &p_features, bool p_debug, const String &p_path, int p_flags) {
	exported.clear();
}

void ClusterLODExportPlugin::_export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features) {
	List<String> deps;
	ResourceLoader::get_dependencies(p_path, &deps);
	for (const String &dep : deps) {
		const String path = ResourceUID::ensure_path(dep.get_slice("::", 0));
		if (path.get_extension().to_lower() != "clpages" || exported.has(path)) {
			continue;
		}
		exported.insert(path);
		Error err;
		const Vector<uint8_t> data = FileAccess::get_file_as_bytes(path, &err);
		ERR_CONTINUE_MSG(err != OK, vformat("Cannot read cluster LOD pages '%s' for export.", path));
		add_file(path, data, false);
	}
}
