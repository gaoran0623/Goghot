// Goghot strand hair: shared declarations. Prepended to every hair_*.glsl pass at shader creation.
// Layouts must match GoghotHairEffect (hair.cpp).
#version 450

#define VOX 64 // hair density voxel grid (per hair, world aligned, covers the hair bounds)
#define TILE 8 // raster tile (pixels); one workgroup per tile
#define SUN_RAY_OFFSET 0.005 // m: sun shadow rays start this far toward the light (off the scalp)
#define HAIR_SCENE_SHADOW 2u // info.w: the scene's sun shadow on the hair is traced (hair_sun_rays.glsl)
#define HAIR_GI_PROBES 4u // info.w: ambient from the hair's GI probes (hair_probe_*.glsl) instead of the sky SH
#define HAIR_SCALP 8u // info.w: guide strands follow their root triangle on a scalp mesh (hair_scalp.glsl)
#define PROBE_RES 4 // GI probes per axis over the hair's voxel grid
#define PROBE_RAYS 64 // rays per probe per frame
#define SHADOW_TEX_WIDTH 4096 // texels per row of the shadow proxy point texture
#define MAX_TILES_PER_SEG 256
#define DENSITY_SCALE 4096.0 // fixed point of the voxel density
#define MAX_HAIR_LIGHTS 4 // local lights (omni / spot / area) per hair, the strongest at the hair
#define HAIR_LIGHT_OMNI 0.0
#define HAIR_LIGHT_SPOT 1.0
#define HAIR_LIGHT_AREA 2.0

struct HairParams {
	mat4 xform; // hair local -> world
	vec4 vox_origin; // xyz: world position of voxel (0,0,0) corner, w: voxel size (m)
	vec4 base_color; // linear rgb, w: roughness
	vec4 sun_dir; // xyz: direction toward the light (world), w: 1 = has light
	vec4 sun_color; // rgb: light radiance scale (same units as the scene lights), w: local light count
	vec4 shape; // x: fiber opacity, y: shadow density (extinction per fiber crossed), z: ambient occlusion strength, w: width scale
	vec4 lod; // x: strand rank threshold (kept fraction * 256), y: width factor of the kept strands
	uvec4 info; // x: points, y: segments, z: first global segment, w: bit 0 has SH, bits 8+: debug view (1 sun transmittance, 2 sun specular, 3 fibers to sun)
	vec4 sh[9]; // sky radiance L2 SH (linear, world), when info.w
	mat4 scalp_xform; // scalp mesh space -> world (HAIR_SCALP)
	vec4 sim0; // xyz: gravity (m/s^2), w: time step (s) (hair_sim.glsl)
	vec4 sim1; // x: global shape stiffness, y: local shape stiffness, z: damping (per 1/60 s), w: dt / last dt
	// Local lights, 4 vec4 each: position, 1 / range | color (scene light units), decay | shining direction, - |
	// spot cos angle, spot attenuation, type (HAIR_LIGHT_*), -.
	vec4 lights[MAX_HAIR_LIGHTS * 4];
};

struct Frame {
	mat4 view_proj; // world -> clip (Godot: NDC xy in -1..1 with uv = ndc * 0.5 + 0.5, reverse Z)
	mat4 view; // world -> view
	mat4 inv_proj; // NDC (xy, reverse Z depth) -> view
	mat4 vp_nojitter; // view_proj without the TAA jitter (motion vectors)
	mat4 prev_vp_nojitter; // the same, previous frame
	vec4 depth_params; // proj[2][2], proj[3][2], proj[2][3], proj[3][3]: linear depth -> NDC depth
	vec4 cam_pos; // xyz world camera position
	ivec4 size; // x, y: internal size, z, w: tiles x, y
	uvec4 caps; // x: tile entry capacity, y: total segments, z: FRAME_* flags
};

#define FRAME_VELOCITY 1u // write motion vectors where the hair is mostly opaque
#define FRAME_DEFERRED 2u // multisampled target: write the hair color (rgb, transmittance) for a later blend draw

// Screen segment (prep pass output). a / b: pixel xy, linear view depth, fiber width in pixels.
// c: packed half colors: x = A.rg, y = A.b | flags, z = B.rg, w = B.b | 0.
struct Seg {
	vec4 a;
	vec4 b;
	uvec4 c;
	vec4 m; // motion vectors (previous uv - current uv, Godot's convention) at A (xy) and B (zw)
};

#define SEG_FIRST 1u // first segment of its strand: keep the cap at A
#define SEG_LAST 2u // last segment: keep the cap at B
#define SEG_CULLED 4u

#define PINFO_FIRST 0x10000u
#define PINFO_LAST 0x20000u
#define PINFO_T_MASK 0xFFFFu // position along the strand, 0..65535
#define PINFO_RANK_SHIFT 24 // bits 24..31: random strand rank for the distance LOD

const float PI = 3.14159265359;

// Does the segment (with its half width + the 1 px filter) touch the tile? Distance from the tile center
// to the segment against the tile's half diagonal.
bool seg_touches_tile(vec4 a, vec4 b, ivec2 tile) {
	vec2 c = (vec2(tile) + 0.5) * float(TILE);
	vec2 ab = b.xy - a.xy;
	float len2 = dot(ab, ab);
	float t = len2 > 1e-8 ? clamp(dot(c - a.xy, ab) / len2, 0.0, 1.0) : 0.0;
	float d = length(c - (a.xy + ab * t));
	return d <= 0.7072 * float(TILE) + 0.5 * max(a.w, b.w) + 1.0;
}

ivec3 voxel_of(vec3 world, HairParams h) {
	return ivec3(floor((world - h.vox_origin.xyz) / h.vox_origin.w));
}

// Distance LOD: strands are kept in random rank order; the last one fades out (its width) as the threshold
// passes it. 0 = dropped.
float lod_fade(uint info, HairParams h) {
	return clamp(h.lod.x - float(info >> PINFO_RANK_SHIFT), 0.0, 1.0);
}

bool voxel_inside(ivec3 v) {
	return all(greaterThanEqual(v, ivec3(0))) && all(lessThan(v, ivec3(VOX)));
}

uint voxel_index(ivec3 v) {
	return uint(v.x + VOX * (v.y + VOX * v.z));
}

// GI probe p (0..PROBE_RES^3-1): world center.
vec3 probe_center(uint p, HairParams h) {
	uvec3 c = uvec3(p % uint(PROBE_RES), (p / uint(PROBE_RES)) % uint(PROBE_RES), p / uint(PROBE_RES * PROBE_RES));
	float cell = float(VOX) * h.vox_origin.w / float(PROBE_RES);
	return h.vox_origin.xyz + (vec3(c) + 0.5) * cell;
}
