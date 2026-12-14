// Goghot local exposure, pass 2: blur the bilateral grid (3x3x3 tent) and the per-tile means (wide Gaussian,
// sigma ~ 1/6 of the screen width, like UE's blurred luminance). Concatenated after exposure_common.glsl.
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;
void main() {
	ivec3 c = ivec3(gl_GlobalInvocationID.xyz);
	ivec2 gs = le_grid_size();
	if (c.x >= gs.x || c.y >= gs.y || c.z >= LE_SLICES) { return; }
	vec2 acc = vec2(0.0);
	for (int dz = -1; dz <= 1; dz++) {
		int z = c.z + dz;
		if (z < 0 || z >= LE_SLICES) { continue; }
		for (int dy = -1; dy <= 1; dy++) {
			int y = c.y + dy;
			if (y < 0 || y >= gs.y) { continue; }
			for (int dx = -1; dx <= 1; dx++) {
				int x = c.x + dx;
				if (x < 0 || x >= gs.x) { continue; }
				float wt = float((2 - abs(dx)) * (2 - abs(dy)) * (2 - abs(dz)));
				acc += le_grid[(y * gs.x + x) * LE_SLICES + z] * wt;
			}
		}
	}
	le_grid_blur[(c.y * gs.x + c.x) * LE_SLICES + c.z] = acc;
	if (c.z == 0) {
		float sigma = max(float(gs.x) / 6.0, 1.0);
		int r = min(int(ceil(2.0 * sigma)), 16);
		vec2 t = vec2(0.0);
		for (int dy = -r; dy <= r; dy++) {
			int y = c.y + dy;
			if (y < 0 || y >= gs.y) { continue; }
			for (int dx = -r; dx <= r; dx++) {
				int x = c.x + dx;
				if (x < 0 || x >= gs.x) { continue; }
				t += le_tile[y * gs.x + x] * exp(-float(dx * dx + dy * dy) / (2.0 * sigma * sigma));
			}
		}
		le_tile_blur[c.y * gs.x + c.x] = t.y > 1e-4 ? t.x / t.y : log2(params.key);
	}
}
