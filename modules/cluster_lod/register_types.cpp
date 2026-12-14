/**************************************************************************/
/*  register_types.cpp                                                    */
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

#include "register_types.h"

#include "cluster_lod_page_file.h"
#include "mesh_cluster_lod.h"

#include "core/object/class_db.h"

#ifdef TOOLS_ENABLED
#include "editor/cluster_lod_import_plugin.h"
#include "editor/editor_node.h"
#include "editor/export/editor_export.h"
#endif

#ifdef TOOLS_ENABLED
static Ref<ClusterLODImportPlugin> import_plugin;

static void _editor_init() {
	Ref<ClusterLODExportPlugin> export_plugin;
	export_plugin.instantiate();
	EditorExport::get_singleton()->add_export_plugin(export_plugin);
}
#endif
static Ref<ResourceFormatLoaderClusterLODPages> page_file_loader;

void initialize_cluster_lod_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		GDREGISTER_CLASS(MeshClusterLOD);
		GDREGISTER_CLASS(ClusterLODPageFile);
		page_file_loader.instantiate();
		ResourceLoader::add_resource_format_loader(page_file_loader);
	}
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		GDREGISTER_INTERNAL_CLASS(ClusterLODImportPlugin);
		import_plugin.instantiate();
		ResourceImporterScene::add_post_importer_plugin(import_plugin);
		EditorNode::add_init_callback(_editor_init);
	}
#endif
}

void uninitialize_cluster_lod_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE && page_file_loader.is_valid()) {
		ResourceLoader::remove_resource_format_loader(page_file_loader);
		page_file_loader.unref();
	}
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR && import_plugin.is_valid()) {
		ResourceImporterScene::remove_post_importer_plugin(import_plugin);
		import_plugin.unref();
	}
#endif
}
