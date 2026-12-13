// GI volume (fog and transparent surfaces): average this frame's rays of each voxel (traced by
// gi_rt_raygen.glsl / gi_voxel_rays.glsl, fog mode; even rays go up, odd rays down) and blend with the
// previous volume. The volume is world aligned and follows the camera in whole voxels; fr.fog_shift is how
// far it moved since last frame, history outside the old volume is dropped. The texture is n x n x 2n:
// z < n holds the mean incident radiance over all directions, z >= n over the upper hemisphere (both
// without direct light). Read by Godot volumetric fog and transparent surfaces via engine patch 3.
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;
layout(set = 0, binding = 1, std430) restrict readonly buffer FogRays { vec4 fog_rays[]; };
layout(set = 0, binding = 2) uniform sampler3D history; // previous volume (nearest)
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image3D volume_out;

vec4 blend(ivec3 v, ivec3 off, vec3 fresh, int n) {
	ivec3 hv = v + fr.fog_shift.xyz;
	vec4 h = vec4(0.0);
	if (fr.has_history != 0 && all(greaterThanEqual(hv, ivec3(0))) && all(lessThan(hv, ivec3(n)))) {
		h = texelFetch(history, hv + off, 0);
	}
	float count = min(h.a + 1.0, fr.fog_max_frames);
	return vec4(mix(h.rgb, fresh, 1.0 / count), count);
}

void main() {
	ivec3 v = ivec3(gl_GlobalInvocationID);
	int n = fr.fog_grid.x;
	if (any(greaterThanEqual(v, ivec3(n)))) {
		return;
	}
	uint voxel = uint(v.x + v.y * n + v.z * n * n);
	int rpv = max(fr.fog_grid.y, 1);
	vec3 sum = vec3(0.0);
	vec3 up = vec3(0.0);
	for (int i = 0; i < rpv; i++) {
		vec3 c = fog_rays[voxel * uint(rpv) + uint(i)].rgb;
		sum += c;
		if ((i & 1) == 0) {
			up += c;
		}
	}
	vec3 mean = sum / float(rpv);
	up /= float((rpv + 1) / 2);
	imageStore(volume_out, v, blend(v, ivec3(0), mean, n));
	imageStore(volume_out, v + ivec3(0, 0, n), blend(v, ivec3(0, 0, n), up, n));
}
