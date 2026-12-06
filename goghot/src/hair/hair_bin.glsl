// Write every visible segment into the lists of the tiles its bounds touch. One thread per segment (all hairs).
layout(local_size_x = 64) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer FrameBuf { Frame fr; };
layout(set = 0, binding = 1, std430) restrict readonly buffer Segs { Seg segs[]; };
layout(set = 0, binding = 2, std430) restrict buffer TileCursor { uint tile_cursor[]; };
layout(set = 0, binding = 3, std430) restrict writeonly buffer TileEntries { uint entries[]; };

void main() {
	uint j = gl_GlobalInvocationID.x;
	if (j >= fr.caps.y) {
		return;
	}
	Seg s = segs[j];
	uint flags = uint(unpackHalf2x16(s.c.y).y);
	if ((flags & SEG_CULLED) != 0u) {
		return;
	}
	vec2 lo = min(s.a.xy, s.b.xy) - (max(s.a.w, s.b.w) * 0.5 + 1.0);
	vec2 hi = max(s.a.xy, s.b.xy) + (max(s.a.w, s.b.w) * 0.5 + 1.0);
	ivec2 t0 = clamp(ivec2(floor(lo / float(TILE))), ivec2(0), fr.size.zw - 1);
	ivec2 t1 = clamp(ivec2(floor(hi / float(TILE))), ivec2(0), fr.size.zw - 1);
	for (int y = t0.y; y <= t1.y; y++) {
		for (int x = t0.x; x <= t1.x; x++) {
			if (!seg_touches_tile(s.a, s.b, ivec2(x, y))) {
				continue;
			}
			uint slot = atomicAdd(tile_cursor[y * fr.size.z + x], 1u);
			if (slot < fr.caps.x) {
				entries[slot] = j;
			}
		}
	}
}
