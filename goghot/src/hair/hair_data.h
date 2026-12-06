#pragma once

#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/core/math.hpp>
#include <godot_cpp/variant/aabb.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>

namespace goghot {

// Strand hair geometry: polylines in the owner's local space.
//   points: all strand points, strand after strand (root first)
//   strand_offsets: first point of each strand, plus one past the last point (size = strands + 1)
//   widths: optional per-point fiber diameter (m); empty = root_width -> tip_width along each strand
class GoghotHairData : public godot::Resource {
	GDCLASS(GoghotHairData, godot::Resource);

	godot::PackedVector3Array points;
	godot::PackedInt32Array strand_offsets;
	godot::PackedFloat32Array widths;
	float root_width = 0.00008f;
	float tip_width = 0.00003f;
	uint64_t version = 1;

protected:
	static void _bind_methods();

public:
	void set_points(const godot::PackedVector3Array &p_points);
	godot::PackedVector3Array get_points() const { return points; }
	void set_strand_offsets(const godot::PackedInt32Array &p_offsets);
	godot::PackedInt32Array get_strand_offsets() const { return strand_offsets; }
	void set_widths(const godot::PackedFloat32Array &p_widths);
	godot::PackedFloat32Array get_widths() const { return widths; }
	void set_root_width(float p_w);
	float get_root_width() const { return root_width; }
	void set_tip_width(float p_w);
	float get_tip_width() const { return tip_width; }

	int get_strand_count() const { return godot::MAX(int(strand_offsets.size()) - 1, 0); }
	int get_point_count() const { return int(points.size()); }
	int get_segment_count() const { return godot::MAX(get_point_count() - get_strand_count(), 0); }
	godot::AABB get_aabb() const;
	uint64_t get_version() const { return version; }
	bool is_valid() const;

	// Loads the binary written by goghot/tools/blender_export_hair.py ("GHAIR1": uint32 strands, uint32 points,
	// int32 offsets[strands + 1], float xyz[points], float width[points]). Blender Z-up is converted to Y-up.
	static godot::Ref<GoghotHairData> load_ghair(const godot::String &p_path);
	// Procedural test hair: a scalp cap on a sphere (center at the origin), strands combed down and back
	// with gravity, some clumping and frizz. Deterministic for a given seed.
	static godot::Ref<GoghotHairData> generate_test(int p_strands, int p_points_per_strand, float p_head_radius, float p_length, int p_seed);
};

} // namespace goghot
