// Hair depth into the scene depth when that is a storage capable R32F texture (Forward+ with MSAA: the resolved
// depth). One thread per pixel.
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer FrameBuf { Frame fr; };
layout(r32f, set = 0, binding = 1) uniform restrict readonly image2D hair_depth_img;
layout(r32f, set = 0, binding = 2) uniform restrict image2D depth_img;

void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, fr.size.xy))) {
		return;
	}
	float d = imageLoad(hair_depth_img, p).r;
	if (d > 0.0) {
		imageStore(depth_img, p, vec4(max(d, imageLoad(depth_img, p).r)));
	}
}
