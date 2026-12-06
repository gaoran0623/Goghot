// Strand points for the shadow proxy (GoghotHair's shadow-only mesh): world position + drawn width (0 = dropped
// by the distance LOD) into a texture its vertex shader reads. One thread per point.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint points;
	uint pad0, pad1;
} pc;

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer PointInfo { uint pinfo[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer WorldPoints { vec4 world_pts[]; };
layout(rgba32f, set = 0, binding = 3) uniform restrict writeonly image2D shadow_pts;

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= pc.points) {
		return;
	}
	HairParams h = hairs[pc.hair];
	float fade = lod_fade(pinfo[i], h);
	vec4 p = world_pts[i];
	imageStore(shadow_pts, ivec2(i % SHADOW_TEX_WIDTH, i / SHADOW_TEX_WIDTH), vec4(p.xyz, fade > 0.0 ? p.w * h.lod.y * fade : 0.0));
}
