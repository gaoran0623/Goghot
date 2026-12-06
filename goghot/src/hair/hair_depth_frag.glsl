#version 450
// Writes the hair depth (NDC, reverse Z; 0 = no hair) where the hair is mostly opaque, so transparent objects,
// depth of field and TAA see it.
layout(set = 0, binding = 0) uniform sampler2D hair_depth_tex;

void main() {
	float d = texelFetch(hair_depth_tex, ivec2(gl_FragCoord.xy), 0).r;
	if (d <= 0.0) {
		discard;
	}
	gl_FragDepth = d;
}
