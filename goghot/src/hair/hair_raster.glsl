// Software raster of the strand segments + composite over the scene. One workgroup per 16x16 tile, one thread
// per pixel; the tile's segments are streamed through shared memory. Coverage is analytic (distance from the
// pixel center to the fiber, box filtered for sub-pixel fibers), so thin fibers fade instead of breaking up.
// Order independent transparency: multi-layer alpha blending (Salvi & Vaidyanathan 2014), LAYERS nearest
// fragments kept in depth order per pixel, farther ones merged into the last layer.
layout(local_size_x = TILE, local_size_y = TILE) in;

#define LAYERS 6

layout(set = 0, binding = 0, std430) restrict readonly buffer FrameBuf { Frame fr; };
layout(set = 0, binding = 1, std430) restrict readonly buffer Segs { Seg segs[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer TileCount { uint tile_count[]; };
layout(set = 0, binding = 3, std430) restrict readonly buffer TileOffset { uint tile_offset[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer TileEntries { uint entries[]; };
layout(set = 0, binding = 5) uniform sampler2D depth_tex;
layout(rgba16f, set = 0, binding = 6) uniform restrict image2D color_img; // scene color, or the hair color (FRAME_DEFERRED)
layout(r32f, set = 0, binding = 7) uniform restrict writeonly image2D hair_depth_img; // NDC depth, 0 = none
layout(rg16f, set = 0, binding = 8) uniform restrict writeonly image2D velocity_img;

// Batch of the tile's segments, pre-digested for the per pixel test.
struct LineSeg {
	vec4 p; // a.xy, ab.xy
	vec4 q; // 1 / |ab|^2, width at a, width delta, flags
	vec2 z; // depth at a, depth delta
	uint idx; // segment index (colors are fetched on a hit)
	uint pad;
};
shared LineSeg batch[TILE * TILE];

void main() {
	uint tile = gl_WorkGroupID.y * uint(fr.size.z) + gl_WorkGroupID.x;
	uint count = tile_count[tile];
	if (count == 0u) {
		return;
	}
	uint first = tile_offset[tile];
	count = min(count, fr.caps.x > first ? fr.caps.x - first : 0u);

	ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
	bool inside = all(lessThan(pix, fr.size.xy));
	vec2 P = vec2(pix) + 0.5;
	float scene_depth = 1e30;
	if (inside) {
		float d = texelFetch(depth_tex, pix, 0).r;
		vec4 vp = fr.inv_proj * vec4(P / vec2(fr.size.xy) * 2.0 - 1.0, d, 1.0);
		scene_depth = d <= 0.0 ? 1e30 : -vp.z / vp.w; // depth 0 = far plane / sky (reverse Z)
	}

	// Layers sorted near to far; empty layers have z = 1e30, alpha 0. Constant indices only (registers).
	float lz[LAYERS];
	float la[LAYERS];
	vec3 lc[LAYERS]; // premultiplied
	vec2 lm[LAYERS]; // motion vectors
	for (int k = 0; k < LAYERS; k++) {
		lz[k] = 1e30;
		la[k] = 0.0;
		lc[k] = vec3(0.0);
		lm[k] = vec2(0.0);
	}
	bool any_hit = false;

	uint lid = gl_LocalInvocationIndex;
	for (uint base = 0u; base < count; base += uint(TILE * TILE)) {
		barrier();
		if (base + lid < count) {
			uint idx = entries[first + base + lid];
			Seg s = segs[idx];
			vec2 ab = s.b.xy - s.a.xy;
			float len2 = dot(ab, ab);
			LineSeg l;
			l.p = vec4(s.a.xy, ab);
			l.q = vec4(len2 > 1e-8 ? 1.0 / len2 : 0.0, s.a.w, s.b.w - s.a.w, unpackHalf2x16(s.c.y).y);
			l.z = vec2(s.a.z, s.b.z - s.a.z);
			l.idx = idx;
			l.pad = 0u;
			batch[lid] = l;
		}
		barrier();
		uint m = min(uint(TILE * TILE), count - base);
		if (!inside) {
			continue;
		}
		for (uint q = 0u; q < m; q++) {
			LineSeg l = batch[q];
			vec2 ap = P - l.p.xy;
			float t_raw = dot(ap, l.p.zw) * l.q.x;
			uint flags = uint(l.q.w);
			// Half open segments: the joint between two segments belongs to one of them only.
			if ((t_raw < 0.0 && (flags & SEG_FIRST) == 0u) || (t_raw >= 1.0 && (flags & SEG_LAST) == 0u)) {
				continue;
			}
			float t = clamp(t_raw, 0.0, 1.0);
			vec2 dv = ap - l.p.zw * t;
			float d = length(dv);
			float w = l.q.y + l.q.z * t;
			float cov = w < 1.0 ? w * max(1.0 - d, 0.0) : clamp(0.5 * (w + 1.0) - d, 0.0, 1.0);
			float z = l.z.x + l.z.y * t;
			if (cov <= 0.0 || z >= scene_depth) {
				continue;
			}
			uvec4 sc = segs[l.idx].c;
			vec4 sm = segs[l.idx].m;
			vec2 mv = mix(sm.xy, sm.zw, t);
			vec2 b_b = unpackHalf2x16(sc.w);
			float alpha = cov * b_b.y;
			vec3 ca = vec3(unpackHalf2x16(sc.x), unpackHalf2x16(sc.y).x);
			vec3 cb = vec3(unpackHalf2x16(sc.z), b_b.x);
			vec3 c = mix(ca, cb, t) * alpha;
			any_hit = true;
			// Carry the fragment through the sorted layers (swap where it is nearer), then merge what falls off
			// the end into the last layer: multi-layer alpha blending.
			for (int k = 0; k < LAYERS; k++) {
				if (z < lz[k]) {
					float tz = lz[k];
					float ta = la[k];
					vec3 tc = lc[k];
					vec2 tm = lm[k];
					lz[k] = z;
					la[k] = alpha;
					lc[k] = c;
					lm[k] = mv;
					z = tz;
					alpha = ta;
					c = tc;
					mv = tm;
				}
			}
			lc[LAYERS - 1] += (1.0 - la[LAYERS - 1]) * c;
			la[LAYERS - 1] = 1.0 - (1.0 - la[LAYERS - 1]) * (1.0 - alpha);
		}
	}
	if (!inside || !any_hit) {
		return;
	}
	vec3 acc = vec3(0.0);
	float trans = 1.0;
	float solid_z = -1.0; // depth / motion of the layer where the hair becomes mostly opaque
	vec2 solid_m = vec2(0.0);
	for (int k = 0; k < LAYERS; k++) {
		acc += trans * lc[k];
		trans *= 1.0 - la[k];
		if (solid_z < 0.0 && trans <= 0.5 && lz[k] < 1e29) {
			solid_z = lz[k];
			solid_m = lm[k];
		}
	}
	if (solid_z > 0.0) {
		vec4 dp = fr.depth_params;
		imageStore(hair_depth_img, pix, vec4((-dp.x * solid_z + dp.y) / (-dp.z * solid_z + dp.w)));
		if ((fr.caps.z & FRAME_VELOCITY) != 0u) {
			imageStore(velocity_img, pix, vec4(solid_m, 0.0, 0.0));
		}
	}
	if ((fr.caps.z & FRAME_DEFERRED) != 0u) {
		imageStore(color_img, pix, vec4(acc, trans));
		return;
	}
	vec4 scene = imageLoad(color_img, pix);
	imageStore(color_img, pix, vec4(scene.rgb * trans + acc, scene.a));
}
