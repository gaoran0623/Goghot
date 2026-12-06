// Full screen draws of the hair results into the scene targets (the source is prefixed with #version and the
// MODE_* define).
// MODE_DEPTH / MODE_DEPTH_VELOCITY: the hair depth (NDC, reverse Z; 0 = no hair) where the hair is mostly opaque,
// so transparent objects, depth of field and TAA see it; with its motion vector into the velocity target.
// MODE_COMPOSITE: the hair color (premultiplied rgb, transmittance) blended over a multisampled color target
// (blend: src * 1 + dst * src alpha).
#ifdef MODE_COMPOSITE
layout(set = 0, binding = 0) uniform sampler2D hair_color_tex;
layout(location = 0) out vec4 frag_color;

void main() {
	vec4 c = texelFetch(hair_color_tex, ivec2(gl_FragCoord.xy), 0);
	if (c.a >= 1.0) {
		discard;
	}
	frag_color = c;
}
#else
layout(set = 0, binding = 0) uniform sampler2D hair_depth_tex;
#ifdef MODE_DEPTH_VELOCITY
layout(set = 0, binding = 1) uniform sampler2D hair_velocity_tex;
layout(location = 0) out vec4 frag_velocity;
#endif

void main() {
	ivec2 pix = ivec2(gl_FragCoord.xy);
	float d = texelFetch(hair_depth_tex, pix, 0).r;
	if (d <= 0.0) {
		discard;
	}
	gl_FragDepth = d;
#ifdef MODE_DEPTH_VELOCITY
	frag_velocity = vec4(texelFetch(hair_velocity_tex, pix, 0).rg, 0.0, 0.0);
#endif
}
#endif
