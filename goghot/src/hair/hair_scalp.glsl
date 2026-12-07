// Scalp binding: the frame of each guide strand's root triangle on the (skinned) scalp mesh this frame.
// Positions come from Godot's deformed vertex buffer of the scalp instance (3 floats per vertex, mesh space)
// or its rest positions. One thread per guide strand.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint strands;
	uint pad0, pad1;
} pc;

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer ScalpPositions { float scalp[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer StrandTris { uvec4 strand_tris[]; }; // xyz: vertices
layout(set = 0, binding = 3, std430) restrict writeonly buffer StrandFrames { mat4 strand_frames[]; };

vec3 scalp_vertex(uint v, HairParams h) {
	return (h.scalp_xform * vec4(scalp[v * 3u], scalp[v * 3u + 1u], scalp[v * 3u + 2u], 1.0)).xyz;
}

void main() {
	uint s = gl_GlobalInvocationID.x;
	if (s >= pc.strands) {
		return;
	}
	HairParams h = hairs[pc.hair];
	uvec4 t = strand_tris[s];
	vec3 a = scalp_vertex(t.x, h);
	vec3 b = scalp_vertex(t.y, h);
	vec3 c = scalp_vertex(t.z, h);
	// Same construction as GoghotHair::_bind_scalp (hair.cpp).
	vec3 T = normalize(b - a);
	vec3 N = normalize(cross(b - a, c - a));
	vec3 B = cross(N, T);
	strand_frames[s] = mat4(vec4(T, 0.0), vec4(B, 0.0), vec4(N, 0.0), vec4((a + b + c) / 3.0, 1.0));
}
