// Project segments to the screen and count them per raster tile. One thread per segment.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint pad0, pad1, pad2; // pad0: 1 = prev_pts holds last frame's positions
} pc;

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer FrameBuf { Frame fr; };
layout(set = 0, binding = 2, std430) restrict readonly buffer SegPoint { uint seg_point[]; }; // first point | flags << 30
layout(set = 0, binding = 3, std430) restrict readonly buffer WorldPoints { vec4 world_pts[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer Lit { uvec2 lit[]; };
layout(set = 0, binding = 5, std430) restrict writeonly buffer Segs { Seg segs[]; };
layout(set = 0, binding = 6, std430) restrict buffer TileCount { uint tile_count[]; };
layout(set = 0, binding = 7, std430) restrict readonly buffer PointInfo { uint pinfo[]; };
layout(set = 0, binding = 8, std430) restrict readonly buffer PrevPoints { vec4 prev_pts[]; }; // last frame's world_pts

vec2 motion(uint i) {
	vec4 c = fr.vp_nojitter * vec4(world_pts[i].xyz, 1.0);
	vec4 p = fr.prev_vp_nojitter * vec4((pc.pad0 != 0u ? prev_pts[i] : world_pts[i]).xyz, 1.0);
	if (c.w <= 1e-4 || p.w <= 1e-4) {
		return vec2(0.0);
	}
	return (p.xy / p.w - c.xy / c.w) * 0.5;
}

bool project(vec4 wp, out vec4 s) {
	vec4 clip = fr.view_proj * vec4(wp.xyz, 1.0);
	if (clip.w <= 1e-4) {
		return false;
	}
	vec2 ndc = clip.xy / clip.w;
	vec2 px = (ndc * 0.5 + 0.5) * vec2(fr.size.xy);
	float depth = -(fr.view * vec4(wp.xyz, 1.0)).z;
	// Pixels per meter at this depth: clip.w scales with depth; view_proj[0][0] is the x focal scale.
	float px_per_m = 0.5 * float(fr.size.x) * length(vec3(fr.view_proj[0][0], fr.view_proj[1][0], fr.view_proj[2][0])) / clip.w;
	s = vec4(px, depth, wp.w * px_per_m);
	return true;
}

void main() {
	HairParams h = hairs[pc.hair];
	uint j = gl_GlobalInvocationID.x;
	if (j >= h.info.y) {
		return;
	}
	uint sp = seg_point[j];
	uint i = sp & 0x3FFFFFFFu;
	uint flags = sp >> 30;
	Seg s;
	float fade = lod_fade(pinfo[i], h);
	bool ok = fade > 0.0 && project(world_pts[i], s.a) && project(world_pts[i + 1], s.b);
	s.a.w *= h.lod.y * fade;
	s.b.w *= h.lod.y * fade;
	vec2 lo = min(s.a.xy, s.b.xy) - (max(s.a.w, s.b.w) * 0.5 + 1.0);
	vec2 hi = max(s.a.xy, s.b.xy) + (max(s.a.w, s.b.w) * 0.5 + 1.0);
	ok = ok && all(lessThan(lo, vec2(fr.size.xy))) && all(greaterThan(hi, vec2(0.0)));
	ivec2 t0 = ivec2(0), t1 = ivec2(-1);
	if (ok) {
		t0 = clamp(ivec2(floor(lo / float(TILE))), ivec2(0), fr.size.zw - 1);
		t1 = clamp(ivec2(floor(hi / float(TILE))), ivec2(0), fr.size.zw - 1);
		ok = (t1.x - t0.x + 1) * (t1.y - t0.y + 1) <= MAX_TILES_PER_SEG;
	}
	if (!ok) {
		flags |= SEG_CULLED;
	}
	uvec2 ca = lit[i];
	uvec2 cb = lit[i + 1];
	vec2 a_b = unpackHalf2x16(ca.y);
	vec2 b_b = unpackHalf2x16(cb.y);
	s.c = uvec4(ca.x, packHalf2x16(vec2(a_b.x, float(flags))), cb.x, packHalf2x16(vec2(b_b.x, h.shape.x)));
	s.m = ok ? vec4(motion(i), motion(i + 1)) : vec4(0.0);
	segs[h.info.z + j] = s;
	if (!ok) {
		return;
	}
	for (int y = t0.y; y <= t1.y; y++) {
		for (int x = t0.x; x <= t1.x; x++) {
			if (seg_touches_tile(s.a, s.b, ivec2(x, y))) {
				atomicAdd(tile_count[y * fr.size.z + x], 1u);
			}
		}
	}
}
