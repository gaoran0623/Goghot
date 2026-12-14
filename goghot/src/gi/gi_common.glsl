// Goghot screen probe GI: shared declarations. Every GI pass is COMMON + its own body.
// Frame UBO layout must match FrameUBO in screen_probe_gi.cpp (std140).
// No #version here: the C++ side prepends it (and #extension lines for ray tracing stages).

layout(set = 0, binding = 0, std140) uniform Frame {
	mat4 proj; // current view -> clip (Vulkan corrected: reverse Z, flipped Y)
	mat4 inv_proj;
	mat4 cur_to_prev_view; // current view space -> previous view space
	mat4 prev_proj;
	ivec2 size; // internal resolution
	ivec2 probe_grid; // uniform probes (one per spacing^2 tile)
	ivec2 adaptive_grid; // sub-tiles (spacing/2) that may get an adaptive probe
	int spacing;
	int frame;
	vec4 sky; // rgb: linear sky radiance used for rays that leave the screen
	int rays; // rays per probe (<= 32)
	int max_adaptive;
	int hzb_levels;
	int debug_mode; // 0 normal, 1 no temporal, 2 no spatial filter
	float thickness; // relative (fraction of linear depth) surface thickness for screen traces
	float max_distance; // view-space ray length
	float plane_threshold; // relative plane distance for probe/pixel similarity
	float normal_power;
	float temporal_max_frames;
	float near;
	int has_history;
	int max_steps;
	int has_velocity; // engine motion vectors bound (object_motion)
	float response_sigma; // temporal-variance response threshold (0 = off)
	float response_min_frames; // history length floor when responding to change
	int jitter; // 1 = jitter probe positions per frame (0 for debugging)
	mat4 view_to_world; // camera transform
	int light_count;
	int cache_mask; // radiance cache entries - 1 (power of two)
	int rt_enabled; // world tracer available and scene present
	int cache_mature_frames; // cached radiance is returned instead of a fresh sample once this old
	float cache_min_cell; // radiance cache cell size at distance 0 (m)
	float cache_cell_scale; // cell size grows with distance * scale
	float cache_max_frames; // temporal accumulation cap of cache entries
	int guide_enabled; // lighting importance sampling of probe rays (gi_ray_sample.glsl)
	ivec4 fog_grid; // x: voxels per axis, y: rays per voxel, z: enabled, w: probe ray count (fog rays follow)
	vec4 fog_origin; // xyz: world position of voxel (0,0,0) min corner, w: voxel size
	ivec4 fog_shift; // xyz: voxel offset of this volume in the previous one
	float fog_max_frames;
	float filter_widen_frames; // probe filter grows to 5x5 where the pixel history is shorter (0 = off)
	int directional; // directional probes: L1 SH per probe, evaluated per pixel normal in the resolve
	float firefly_ratio; // probe filter: radiance above this x the 3x3 median is spread over 7x7 (0 = off)
	ivec4 refl_grid; // xy: half resolution size, z: enabled, w: launch index where reflection rays start
	vec4 refl_params; // x: max traced roughness, y/z: history frames at roughness 0 / max, w: normal power
	vec4 vox_origin[3]; // tier B clipmap cascades: xyz world min corner, w voxel size
	ivec4 vox_params; // x: voxels per axis, y: cascades, z: tier B active, w: bounce rays per voxel face
	vec4 sky_sh[9]; // L2 spherical harmonics of the sky radiance (linear, world space), used when sky.w > 0.5
	ivec4 ao_grid; // short-range AO: xy half resolution size, z enabled (tier A), w launch index where AO rays start
	vec4 ao_params; // x strength (0 = off), y ray length in probe spacings, z stable frames, w max history frames
	vec4 filter_params; // x: firefly_clamp (probe radiance above this x the 3x3 median is dropped, 0 = off),
	// y: ReSTIR active (tier A), z: ReSTIR history cap (x candidates per reservoir per frame),
	// w: ReSTIR spatial reuse active
	ivec4 nee_params; // x: emissive light sampling active (tier A, emitters present), y: samples per probe
}
fr;

// Emissive light samples of the probes, in the ray hit record buffer after the rays' records: 2 vec4 per
// sample (rgb: radiance / pdf, MIS weighted, w 1 = valid; view-space direction).
uint nee_record(uint probe, uint s) {
	return (uint(fr.probe_grid.x * fr.probe_grid.y + fr.max_adaptive) * 32u + probe * uint(fr.nee_params.y) + s) * 2u;
}

// Sky radiance seen along world direction d: the SH sky when set (Panorama / Procedural skies), else
// the uniform sky color. Low frequency on purpose: the sun is traced as a light, not as sky.
vec3 sky_radiance(vec3 d) {
	if (fr.sky.w < 0.5) {
		return fr.sky.rgb;
	}
	vec3 r = fr.sky_sh[0].rgb * 0.282095 +
			fr.sky_sh[1].rgb * (0.488603 * d.y) + fr.sky_sh[2].rgb * (0.488603 * d.z) + fr.sky_sh[3].rgb * (0.488603 * d.x) +
			fr.sky_sh[4].rgb * (1.092548 * d.x * d.y) + fr.sky_sh[5].rgb * (1.092548 * d.y * d.z) +
			fr.sky_sh[6].rgb * (0.315392 * (3.0 * d.z * d.z - 1.0)) + fr.sky_sh[7].rgb * (1.092548 * d.x * d.z) +
			fr.sky_sh[8].rgb * (0.546274 * (d.x * d.x - d.y * d.y));
	return max(r, vec3(0.0));
}

// Tier B clipmaps are addressed toroidally: voxel v (0..N-1 from the cascade's min corner) of cascade c
// is stored at texel ((cell + v) mod N), z offset by c * N, cell = the min corner in voxel units. A
// scrolled clipmap keeps the voxels it still covers where they are; only the newly entered slabs are
// rebuilt (and their light history stays valid).
ivec3 vox_cell(int c) {
	return ivec3(round(fr.vox_origin[c].xyz / fr.vox_origin[c].w));
}

ivec3 vox_wrap(ivec3 a) {
	int N = fr.vox_params.x;
	return a - N * ivec3(floor(vec3(a) / float(N)));
}

ivec3 vox_tex(int c, ivec3 v) {
	ivec3 w = vox_wrap(v + vox_cell(c));
	return ivec3(w.xy, w.z + c * fr.vox_params.x);
}

// Inverse of vox_tex: cascade and cascade-local voxel of texel t.
ivec3 vox_local(ivec3 t, out int c) {
	int N = fr.vox_params.x;
	c = t.z / N;
	return vox_wrap(ivec3(t.xy, t.z - c * N) - vox_cell(c));
}

struct Probe {
	vec4 pos; // view-space position, w = 1 valid / 0 invalid
	vec4 normal; // view-space normal, w = pixel index (x + y * width)
};

const float PI = 3.14159265359;

vec3 view_from_depth(vec2 uv, float depth) {
	vec4 p = fr.inv_proj * vec4(uv * 2.0 - 1.0, depth, 1.0);
	return p.xyz / p.w;
}

float linear_depth_from_ndc(vec2 uv, float depth) {
	return -view_from_depth(uv, depth).z;
}

vec3 decode_normal(vec4 nr) {
	return normalize(nr.xyz * 2.0 - 1.0);
}

uint hash_u(uint x) {
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

float hash_f(uint x) {
	return float(hash_u(x) >> 8) * (1.0 / 16777216.0);
}

// Lighting importance sampling (Lumen-style guiding). A probe's hemisphere is split into GUIDE_BINS
// bins of equal cosine-weighted solid angle: GUIDE_RINGS bins in u.x = sin^2(theta) times
// GUIDE_SECTORS in phi, around the WORLD normal (so the bins of a surface do not change when the camera
// turns). Each frame the gather pass stores the mean luminance seen per bin (GUIDE_STRIDE vec4 per
// probe: the bins, world normal + valid, world position), blended over frames (GUIDE_BLEND); the
// next frame's probe at the same surface draws half its rays from that distribution (bright
// directions such as a sunlit floor seen from a ceiling, or a small window, get more rays), half
// cosine distributed. The estimator weight of a ray is 1 / (0.5 + 0.5 * GUIDE_BINS * q_bin) (balance
// heuristic of the two halves), so the result stays unbiased and a wrong guide only costs variance.
const uint GUIDE_RINGS = 4u;
const uint GUIDE_SECTORS = 8u;
const uint GUIDE_BINS = GUIDE_RINGS * GUIDE_SECTORS;
const uint GUIDE_VEC4 = GUIDE_BINS / 4u;
const uint GUIDE_STRIDE = GUIDE_VEC4 + 2u; // vec4s per probe in the guide buffers
const uint MAPPED_STRIDE = GUIDE_VEC4 + 1u; // vec4s per probe in the mapped guide: bins + (0, valid, 0, 0)
const float GUIDE_BLEND = 0.25; // weight of this frame's bin mean in the guide
// (64 bins and a 0.1 blend were tried: no measurable gain on the bench or on a cell lit through window
// slits, at a higher cost)

void probe_world_frame(vec3 nw, out vec3 t, out vec3 b) {
	t = normalize(abs(nw.y) < 0.99 ? cross(nw, vec3(0, 1, 0)) : cross(nw, vec3(1, 0, 0)));
	b = cross(nw, t);
}

vec3 dir_from_u(vec2 u, vec3 nw, vec3 t, vec3 b) {
	float r = sqrt(u.x);
	float phi = 2.0 * PI * u.y;
	return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + nw * sqrt(max(0.0, 1.0 - u.x)));
}

// Bin of a world direction d in the frame (nw, t, b): inverse of dir_from_u.
uint guide_bin(vec3 d, vec3 nw, vec3 t, vec3 b) {
	float c = clamp(dot(d, nw), 0.0, 1.0);
	float ux = 1.0 - c * c;
	float uy = atan(dot(d, b), dot(d, t)) / (2.0 * PI);
	uy = uy < 0.0 ? uy + 1.0 : uy;
	uint ix = min(uint(ux * float(GUIDE_RINGS)), GUIDE_RINGS - 1u);
	uint iy = min(uint(uy * float(GUIDE_SECTORS)), GUIDE_SECTORS - 1u);
	return ix + GUIDE_RINGS * iy;
}

// Directional probes. Besides its irradiance at its own normal (radiance[], unbiased), each probe keeps an
// L1 spherical harmonic fit of the light arriving over its hemisphere (view space; 3 vec4 per probe, one
// per colour channel: x = band 0, yzw = band 1 along view x, y, z). The resolve scales a probe's value by
// sh_irradiance(pixel normal) / sh_irradiance(probe normal), so a pixel whose normal differs from the
// probe's (normal maps, curved surfaces, corners) gets the directional change while the probe's own
// normal keeps the exact value. SH from hemisphere rays: radiance / pdf with the probe-normal cosine
// clamped (grazing rays would otherwise dominate the variance), a small bias in exchange for stability.
const uint SH_STRIDE = 3u;
const float SH_Y0 = 0.282095;
const float SH_Y1 = 0.488603;

// Cosine-convolved (irradiance) evaluation of one channel's L1 coefficients for normal n.
float sh_irradiance(vec4 c, vec3 n) {
	return 0.886227 * c.x + 1.023327 * dot(c.yzw, n); // pi * Y0, (2 pi / 3) * Y1
}

vec3 sh_directional_ratio(vec4 r, vec4 g, vec4 b, vec3 n_probe, vec3 n) {
	vec3 at_probe = vec3(sh_irradiance(r, n_probe), sh_irradiance(g, n_probe), sh_irradiance(b, n_probe));
	vec3 at_pixel = vec3(sh_irradiance(r, n), sh_irradiance(g, n), sh_irradiance(b, n));
	vec3 ratio;
	for (int c = 0; c < 3; c++) {
		ratio[c] = at_probe[c] > 1e-6 ? clamp(max(at_pixel[c], 0.0) / at_probe[c], 0.25, 4.0) : 1.0;
	}
	return ratio;
}

// Short-range AO ray (gi_ao_prep.glsl -> world tracer -> gi_ao_temporal.glsl).
struct AORay {
	vec4 o; // xyz world origin, w ray length (0: no ray this frame)
	vec4 d; // xyz world direction, w visibility written by the world tracer (-1: not traced)
};

// Full resolution pixel an AO half-resolution texel samples this frame (rotates through its 2x2 block).
ivec2 ao_pixel(ivec2 hp) {
	ivec2 off = ivec2(fr.frame & 1, (fr.frame >> 1) & 1);
	return min(hp * 2 + off, fr.size - 1);
}

// Objects moving relative to the camera (characters, rigid bodies, doors): the reprojection above follows the
// camera only. Where this frame's motion vectors (uv offset to the previous frame, written by the depth pre-pass;
// (-1, -1) where it drew nothing) differ from it by more than a pixel, puv is replaced by them and true is
// returned: that history is checked against the current depth and normal (the surface moved with the object)
// and kept for at most MOVING_MAX_FRAMES (its lighting changes as it moves).
const float MOVING_MAX_FRAMES = 8.0;
bool object_motion(sampler2D vel_tex, vec2 uv, inout vec2 puv) {
	if (fr.has_velocity == 0) {
		return false;
	}
	vec2 v = textureLod(vel_tex, uv, 0.0).xy;
	if (v.x < -0.5 || length((v - (puv - uv)) * vec2(fr.size)) < 1.0) {
		return false;
	}
	puv = uv + v;
	return true;
}

// AO history (r = AO, g = frames) at the reprojected position of view point p, validated like the GI
// history (previous linear depth and normal); (1, 0) when there is none.
vec2 ao_history(vec3 p, vec3 n, vec2 uv, sampler2D ao_prev, sampler2D aux_prev, sampler2D vel_tex) {
	if (fr.has_history == 0) {
		return vec2(1.0, 0.0);
	}
	vec4 pv = fr.cur_to_prev_view * vec4(p, 1.0);
	vec4 pc4 = fr.prev_proj * pv;
	if (pc4.w <= 0.0) {
		return vec2(1.0, 0.0);
	}
	vec2 puv = (pc4.xy / pc4.w) * 0.5 + 0.5;
	bool moving = object_motion(vel_tex, uv, puv);
	if (any(lessThan(puv, vec2(0.0))) || any(greaterThanEqual(puv, vec2(1.0)))) {
		return vec2(1.0, 0.0);
	}
	ivec2 ppix = ivec2(puv * vec2(fr.size));
	vec4 aux = texelFetch(aux_prev, ppix, 0);
	vec3 n_prev = moving ? n : normalize(mat3(fr.cur_to_prev_view) * n);
	float lin = moving ? -p.z : -pv.z;
	if (!(aux.w > 0.0 && abs(aux.w - lin) < lin * (moving ? 0.1 : 0.05) && dot(n_prev, aux.xyz) > 0.8)) {
		return vec2(1.0, 0.0);
	}
	vec2 h = texelFetch(ao_prev, min(ppix / 2, fr.ao_grid.xy - 1), 0).rg;
	if (moving) {
		h.g = min(h.g, MOVING_MAX_FRAMES);
	}
	return h.g > 0.0 ? h : vec2(1.0, 0.0);
}

// Probe level ReSTIR (goghot/docs/restir_gi_design.md). Every probe keeps RESTIR_R reservoirs; each
// takes RESTIR_CAND of the probe's fresh rays as candidates (lanes r, r + 8, r + 16, r + 24: all strata)
// and the same reservoir of the previous frame's probe on the same surface, shifted to the new origin
// by reconnection (direction to the stored hit point, Jacobian of the distance and the hit's cosine).
// Target function: luminance of the sample's radiance x cosine at the probe. A sample found once
// (a small window, a crack, a small emitter) keeps being used instead of fading out of the history.
const uint RESTIR_R = 32u;
const uint RESTIR_CAND = 1u;
struct Reservoir {
	vec4 hit; // xyz: world hit point (kind 1) or world direction (kind 2: sky); w: M (candidate count)
	vec4 nrm; // xyz: world normal at the hit; w: W (unbiased contribution weight)
	vec4 rad; // rgb: radiance leaving the hit towards the probe; w: kind (0 none, 1 surface, 2 sky)
};
// Per probe ray hit record (2 vec4 per ray): [0] xyz world hit point or direction, w kind (as above);
// [1] xyz world normal at the hit.

float luminance(vec3 c) {
	return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

// Spatial reuse visibility ray (gi_restir_select.glsl -> world tracer, second launch -> gi_restir_resolve.glsl).
struct VisRay {
	vec4 o; // xyz world origin; w: ray length (< 0: no ray, 0: sky direction)
	vec4 d; // xyz world direction; w: result (-1 not traced, 0 occluded, 1 visible)
};

// Target function of reservoir sample s seen from o_new (its W was relative to o_old): luminance x
// cosine (0 when the reconnection is invalid), the direction from o_new, and the shift's Jacobian.
float restir_target(Reservoir s, vec3 o_old, vec3 o_new, vec3 nw, out vec3 dw, out float jac) {
	jac = 1.0;
	bool ok = true;
	if (s.rad.w > 1.5) {
		dw = s.hit.xyz;
	} else {
		vec3 dn = s.hit.xyz - o_new;
		vec3 dold = s.hit.xyz - o_old;
		float dn2 = dot(dn, dn);
		float do2 = dot(dold, dold);
		ok = dn2 > 1e-8 && do2 > 1e-8;
		dw = ok ? dn * inversesqrt(dn2) : nw;
		float cn = dot(s.nrm.xyz, -dw);
		float co = ok ? dot(s.nrm.xyz, -dold * inversesqrt(do2)) : 0.0;
		ok = ok && cn > 0.0 && co > 0.0;
		jac = ok ? (cn / co) * (do2 / dn2) : 0.0;
		ok = ok && jac > 0.1 && jac < 10.0;
	}
	float cv = dot(dw, nw);
	return (ok && cv > 0.0) ? luminance(s.rad.rgb) * cv : 0.0;
}

vec3 probe_ray_origin(Probe pr) {
	return pr.pos.xyz + pr.normal.xyz * max(-pr.pos.z, fr.near) * 0.002;
}

// Similarity of a sample point to a reference surface (plane + normal).
float plane_weight(vec3 ref_pos, vec3 ref_n, vec3 p) {
	float d = abs(dot(ref_n, p - ref_pos));
	float scale = max(-ref_pos.z, fr.near) * fr.plane_threshold;
	float x = d / scale;
	return exp(-x * x);
}

float normal_weight(vec3 a, vec3 b) {
	return pow(max(dot(a, b), 0.0), fr.normal_power);
}
