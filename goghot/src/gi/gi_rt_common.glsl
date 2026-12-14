// World tracer (hardware ray tracing) shared declarations: set 0 bindings and payloads.
// Prepended after gi_common.glsl and gi_cache.glsl (CACHE_BINDING 9).
layout(set = 0, binding = 1) uniform accelerationStructureEXT tlas;
layout(set = 0, binding = 2, std430) restrict readonly buffer Probes { Probe probes[]; };
layout(set = 0, binding = 3, std430) restrict buffer Rays { vec4 rays[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer Counter { uint counter[4]; };

struct Geo {
	uint index_base; // into indices[]
	uint vertex_base; // into normals[] / uvs[]
	uint texture; // albedo texture slot, 0xFFFFFFFF = none
	uint alpha_scissor; // float bits, < 0 = opaque
	vec4 albedo; // rgb linear albedo (times the texture), w: 1 = double sided
	vec4 emission; // linear radiance; w: 2 = front faces only (back faces never hit, any hit)
	uint emission_texture; // texture slot, 0xFFFFFFFF = none
	uint emission_multiply; // 1: emission * texture, 0: emission + texture * energy
	float emission_energy;
	float opacity; // alpha blended materials: rays pass with probability 1 - opacity (any hit)
};
layout(set = 0, binding = 5, std430) restrict readonly buffer Geos { Geo geos[]; };
layout(set = 0, binding = 6, std430) restrict readonly buffer Normals { vec4 normals[]; };
layout(set = 0, binding = 7, std430) restrict readonly buffer Indices { uint indices[]; };

struct Light {
	vec4 vec_type; // xyz: direction light travels (directional) or position (omni / spot); w: 0 dir, 1 omni, 2 spot
	vec4 color_range; // rgb: linear color * energy; w: range
	vec4 params; // x: attenuation exponent, y: casts shadow, z: spot cone exponent (1 / spot_angle_attenuation)
	vec4 spot; // xyz: spot direction (area: emission direction), w: cos of the cone half angle
	vec4 area_a; // area: xyz half width vector
	vec4 area_b; // area: xyz half height vector
};
layout(set = 0, binding = 8, std430) restrict readonly buffer Lights { Light lights[]; };
layout(set = 0, binding = 10, std430) restrict writeonly buffer FogRays { vec4 fog_rays[]; };
struct ReflRay {
	vec4 origin; // xyz world origin, w: -1 no ray, 0 needs world trace, 1 resolved
	vec4 dir; // xyz world direction, w: pixel index
	vec4 radiance;
};
layout(set = 0, binding = 11, std430) restrict buffer ReflRays { ReflRay refl[]; };
layout(set = 0, binding = 12, std430) restrict readonly buffer UVs { vec2 uvs[]; };
layout(set = 0, binding = 13) uniform texture2D textures[128];
layout(set = 0, binding = 14) uniform sampler texture_sampler;
layout(set = 0, binding = 15, std430) restrict readonly buffer RayDirs { vec4 ray_dirs[]; }; // gi_ray_sample.glsl
layout(set = 0, binding = 16, std430) restrict buffer AORays { AORay ao_rays[]; }; // gi_ao_prep.glsl
layout(set = 0, binding = 17, std430) restrict buffer RayHits { vec4 ray_hits[]; }; // ReSTIR hit records, emissive light samples
layout(set = 0, binding = 18, std430) restrict buffer VisRays { VisRay vis_rays[]; }; // ReSTIR spatial visibility
// Launch mode (x: 0 main launch, 1 ReSTIR spatial visibility rays, 2 visibility rays of other effects, 3 radiance rays of
// other effects), set before each launch. Not a push
// constant: every shader of the pipeline (the shadow miss is a separate one) must share its layout.
layout(set = 0, binding = 19, std430) restrict readonly buffer LaunchMode { uvec4 launch_mode; };
// Emissive triangles (world_tracer.cpp _update_emissive): header x = count; p0.w = power CDF, e1.w = geo
// row bits, e2.w = triangle index bits (bit 31: e1 / e2 swapped so that e1 x e2 faces the front).
struct EmTri {
	vec4 p0;
	vec4 e1;
	vec4 e2;
};
layout(set = 0, binding = 20, std430) restrict readonly buffer Emissive {
	uvec4 em_head;
	EmTri em_tris[];
};
// Per geo row: emissive light sampling pdf per unit area (0 = not sampled).
layout(set = 0, binding = 21, std430) restrict readonly buffer EmDensity { float em_density[]; };

// Texture coordinate and albedo texture lookup at a hit (closest and any hit).
vec2 hit_uv(Geo g, uint prim, vec2 bary) {
	uint base = g.index_base + prim * 3u;
	return uvs[indices[base] + g.vertex_base] * (1.0 - bary.x - bary.y) + uvs[indices[base + 1u] + g.vertex_base] * bary.x + uvs[indices[base + 2u] + g.vertex_base] * bary.y;
}

vec4 sample_albedo(Geo g, vec2 uv) {
	if (g.texture == 0xFFFFFFFFu) {
		return vec4(1.0);
	}
	return textureLod(sampler2D(textures[nonuniformEXT(g.texture)], texture_sampler), uv, 0.0);
}

struct HitPayload {
	vec3 normal; // world, shading normal
	float t; // < 0: miss
	vec3 albedo;
	float backface;
	vec3 emission;
	float two_sided; // 1: double sided material (foliage cards): light through it (gi_rt_raygen.glsl)
	// Glass (alpha blended) passed on the way, any hit: transmittance rgb, w = distance. GI rays keep the
	// two nearest (the raygen applies those in front of the closest hit: any hits come in no order);
	// shadow rays (same payload type, t: 1 = light reached) multiply everything into glass0.
	vec4 glass0;
	vec4 glass1;
	float light_pdf; // solid angle pdf of emissive light sampling for this hit (0: not an emitter)
};
// Must match gi_rt_shadow_miss.glsl (the shadow payload is a HitPayload too: the any hit shader is shared).
