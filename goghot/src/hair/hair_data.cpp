#include "hair_data.h"

#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/random_number_generator.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/math.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <vector>

using namespace godot;

namespace goghot {

void GoghotHairData::set_points(const PackedVector3Array &p_points) {
	points = p_points;
	version++;
	emit_changed();
}

void GoghotHairData::set_strand_offsets(const PackedInt32Array &p_offsets) {
	strand_offsets = p_offsets;
	version++;
	emit_changed();
}

void GoghotHairData::set_widths(const PackedFloat32Array &p_widths) {
	widths = p_widths;
	version++;
	emit_changed();
}

void GoghotHairData::set_root_width(float p_w) {
	root_width = MAX(p_w, 0.0f);
	version++;
	emit_changed();
}

void GoghotHairData::set_tip_width(float p_w) {
	tip_width = MAX(p_w, 0.0f);
	version++;
	emit_changed();
}

bool GoghotHairData::is_valid() const {
	const int s = get_strand_count();
	if (s == 0 || strand_offsets[0] != 0 || strand_offsets[s] != points.size()) {
		return false;
	}
	for (int i = 0; i < s; i++) {
		if (strand_offsets[i + 1] - strand_offsets[i] < 2) {
			return false; // every strand needs a segment (segment index = point index - strand index)
		}
	}
	return widths.is_empty() || widths.size() == points.size();
}

AABB GoghotHairData::get_aabb() const {
	if (points.is_empty()) {
		return AABB();
	}
	AABB box(points[0], Vector3());
	const Vector3 *p = points.ptr();
	for (int64_t i = 1; i < points.size(); i++) {
		box.expand_to(p[i]);
	}
	return box;
}

Ref<GoghotHairData> GoghotHairData::load_ghair(const String &p_path) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ);
	if (f.is_null()) {
		UtilityFunctions::push_error("GoghotHairData: cannot open ", p_path);
		return Ref<GoghotHairData>();
	}
	if (f->get_buffer(6).get_string_from_ascii() != "GHAIR1") {
		UtilityFunctions::push_error("GoghotHairData: not a GHAIR1 file: ", p_path);
		return Ref<GoghotHairData>();
	}
	const uint32_t strands = f->get_32();
	const uint32_t npoints = f->get_32();
	PackedInt32Array offsets;
	offsets.resize(strands + 1);
	PackedByteArray ob = f->get_buffer(int64_t(strands + 1) * 4);
	PackedByteArray pb = f->get_buffer(int64_t(npoints) * 12);
	PackedByteArray wb = f->get_buffer(int64_t(npoints) * 4);
	if (ob.size() != int64_t(strands + 1) * 4 || pb.size() != int64_t(npoints) * 12 || wb.size() != int64_t(npoints) * 4) {
		UtilityFunctions::push_error("GoghotHairData: truncated file: ", p_path);
		return Ref<GoghotHairData>();
	}
	memcpy(offsets.ptrw(), ob.ptr(), ob.size());
	PackedVector3Array pts;
	pts.resize(npoints);
	const float *src = reinterpret_cast<const float *>(pb.ptr());
	Vector3 *dst = pts.ptrw();
	for (uint32_t i = 0; i < npoints; i++) {
		dst[i] = Vector3(src[i * 3 + 0], src[i * 3 + 2], -src[i * 3 + 1]); // Blender Z-up -> Y-up
	}
	PackedFloat32Array w;
	w.resize(npoints);
	memcpy(w.ptrw(), wb.ptr(), wb.size());
	Ref<GoghotHairData> d;
	d.instantiate();
	d->points = pts;
	d->strand_offsets = offsets;
	d->widths = w;
	if (!d->is_valid()) {
		UtilityFunctions::push_error("GoghotHairData: invalid strand layout in ", p_path);
		return Ref<GoghotHairData>();
	}
	return d;
}

Ref<GoghotHairData> GoghotHairData::generate_test(int p_strands, int p_points_per_strand, float p_head_radius, float p_length, int p_seed) {
	const int n = CLAMP(p_points_per_strand, 2, 256);
	const int strands = MAX(p_strands, 1);
	const float r = MAX(p_head_radius, 0.01f);
	Ref<RandomNumberGenerator> rng;
	rng.instantiate();
	rng->set_seed(uint64_t(p_seed));

	// Scalp: the top of the sphere, minus the face (+Z) below the hairline and the sides below the ears.
	auto on_scalp = [](const Vector3 &d) {
		if (d.y < -0.35f) {
			return false;
		}
		if (d.z > 0.35f && d.y < 0.55f) {
			return false; // forehead / face
		}
		return d.y > 0.05f || d.z < -0.2f; // below ear level only at the back
	};
	auto random_root = [&]() {
		for (;;) {
			Vector3 d(rng->randfn(), rng->randfn(), rng->randfn());
			if (d.length_squared() < 1e-6f) {
				continue;
			}
			d.normalize();
			if (on_scalp(d)) {
				return d;
			}
		}
	};

	// Guide strands (clump centers) grown with gravity and kept outside the head.
	const int guides = MAX(strands / 60, 8);
	const float seg = p_length / float(n - 1);
	std::vector<Vector3> guide_pts(size_t(guides) * n);
	std::vector<Vector3> guide_root(guides);
	for (int g = 0; g < guides; g++) {
		const Vector3 d = random_root();
		guide_root[g] = d;
		Vector3 p = d * r;
		// Comb: along the scalp, back and down, lifted a little off it.
		const Vector3 comb(0.0f, -0.35f, -1.0f);
		Vector3 dir = comb - d * d.dot(comb);
		dir = dir.length_squared() > 1e-6f ? (dir.normalized() + d * 0.25f).normalized() : d;
		const float len_scale = 1.0f + 0.15f * float(rng->randfn());
		for (int i = 0; i < n; i++) {
			guide_pts[size_t(g) * n + i] = p;
			dir = (dir + Vector3(0, -0.25f, -0.03f)).normalized();
			p += dir * seg * len_scale;
			const float l = p.length();
			if (l < r * 1.03f) {
				p *= r * 1.03f / l; // stay on the head
				dir = (dir - p.normalized() * dir.dot(p.normalized())).normalized();
			}
		}
	}

	PackedVector3Array pts;
	pts.resize(int64_t(strands) * n);
	PackedInt32Array offsets;
	offsets.resize(strands + 1);
	Vector3 *out = pts.ptrw();
	for (int s = 0; s < strands; s++) {
		offsets.set(s, s * n);
		const Vector3 d = random_root();
		// Nearest guide by root direction.
		int best = 0;
		float best_dot = -2.0f;
		for (int g = 0; g < guides; g++) {
			const float k = guide_root[g].dot(d);
			if (k > best_dot) {
				best_dot = k;
				best = g;
			}
		}
		const Vector3 root_offset = d * r - guide_pts[size_t(best) * n];
		const float clump = 0.6f + 0.35f * rng->randf();
		const Vector3 frizz_dir = Vector3(rng->randfn(), rng->randfn(), rng->randfn()).normalized();
		const float frizz = 0.004f * rng->randf();
		const float phase = rng->randf() * 6.2831853f;
		for (int i = 0; i < n; i++) {
			const float t = float(i) / float(n - 1);
			Vector3 p = guide_pts[size_t(best) * n + i] + root_offset * (1.0f - clump * t * t);
			p += frizz_dir * (frizz * t * Math::sin(phase + t * 18.0f));
			const float l = p.length();
			if (l < r * 1.01f && i > 0) {
				p *= r * 1.01f / l;
			}
			out[s * n + i] = p;
		}
	}
	offsets.set(strands, strands * n);

	Ref<GoghotHairData> data;
	data.instantiate();
	data->points = pts;
	data->strand_offsets = offsets;
	return data;
}

void GoghotHairData::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_points", "points"), &GoghotHairData::set_points);
	ClassDB::bind_method(D_METHOD("get_points"), &GoghotHairData::get_points);
	ClassDB::bind_method(D_METHOD("set_strand_offsets", "offsets"), &GoghotHairData::set_strand_offsets);
	ClassDB::bind_method(D_METHOD("get_strand_offsets"), &GoghotHairData::get_strand_offsets);
	ClassDB::bind_method(D_METHOD("set_widths", "widths"), &GoghotHairData::set_widths);
	ClassDB::bind_method(D_METHOD("get_widths"), &GoghotHairData::get_widths);
	ClassDB::bind_method(D_METHOD("set_root_width", "width"), &GoghotHairData::set_root_width);
	ClassDB::bind_method(D_METHOD("get_root_width"), &GoghotHairData::get_root_width);
	ClassDB::bind_method(D_METHOD("set_tip_width", "width"), &GoghotHairData::set_tip_width);
	ClassDB::bind_method(D_METHOD("get_tip_width"), &GoghotHairData::get_tip_width);
	ClassDB::bind_method(D_METHOD("get_strand_count"), &GoghotHairData::get_strand_count);
	ClassDB::bind_method(D_METHOD("get_point_count"), &GoghotHairData::get_point_count);
	ClassDB::bind_method(D_METHOD("get_aabb"), &GoghotHairData::get_aabb);
	ClassDB::bind_static_method("GoghotHairData", D_METHOD("load_ghair", "path"), &GoghotHairData::load_ghair);
	ClassDB::bind_static_method("GoghotHairData", D_METHOD("generate_test", "strands", "points_per_strand", "head_radius", "length", "seed"), &GoghotHairData::generate_test, DEFVAL(20000), DEFVAL(24), DEFVAL(0.1), DEFVAL(0.35), DEFVAL(1));
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_VECTOR3_ARRAY, "points", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE), "set_points", "get_points");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "strand_offsets", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE), "set_strand_offsets", "get_strand_offsets");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_FLOAT32_ARRAY, "widths", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE), "set_widths", "get_widths");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "root_width", PROPERTY_HINT_RANGE, "0,0.001,0.000001,suffix:m"), "set_root_width", "get_root_width");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tip_width", PROPERTY_HINT_RANGE, "0,0.001,0.000001,suffix:m"), "set_tip_width", "get_tip_width");
}

} // namespace goghot
