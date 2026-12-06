// Exclusive prefix sum of the tile counts -> tile list offsets (and the bin pass cursors). One workgroup.
layout(local_size_x = 1024) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer FrameBuf { Frame fr; };
layout(set = 0, binding = 1, std430) restrict readonly buffer TileCount { uint tile_count[]; };
layout(set = 0, binding = 2, std430) restrict writeonly buffer TileOffset { uint tile_offset[]; };
layout(set = 0, binding = 3, std430) restrict writeonly buffer TileCursor { uint tile_cursor[]; };

shared uint sums[1024];

void main() {
	uint tiles = uint(fr.size.z * fr.size.w);
	uint per = (tiles + 1023u) / 1024u;
	uint t = gl_LocalInvocationID.x;
	uint begin = t * per;
	uint end = min(begin + per, tiles);
	uint local_sum = 0u;
	for (uint k = begin; k < end; k++) {
		local_sum += tile_count[k];
	}
	sums[t] = local_sum;
	barrier();
	for (uint off = 1u; off < 1024u; off <<= 1) {
		uint v = t >= off ? sums[t - off] : 0u;
		barrier();
		sums[t] += v;
		barrier();
	}
	uint run = sums[t] - local_sum; // exclusive
	for (uint k = begin; k < end; k++) {
		tile_offset[k] = run;
		tile_cursor[k] = run;
		run += tile_count[k];
	}
}
