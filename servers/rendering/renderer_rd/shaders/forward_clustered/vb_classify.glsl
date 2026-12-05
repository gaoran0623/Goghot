#[vertex]

#version 450

#VERSION_DEFINES

void main() {
	vec2 pos = vec2(float((gl_VertexIndex & 1) << 2), float((gl_VertexIndex & 2) << 1)) - 1.0;
	gl_Position = vec4(pos, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

// Instance index + 1 of each deferred-lit pixel, 0 elsewhere (written by the G-buffer pass).
layout(set = 0, binding = 0) uniform usampler2D instance_buffer;

// Writes the instance into the material depth: the lighting pass draws each instance at this depth
// with an EQUAL test, so the hardware depth test rejects every other pixel before shading.
void main() {
	uint instance = texelFetch(instance_buffer, ivec2(gl_FragCoord.xy), 0).r;
	if (instance == 0u) {
		discard;
	}
	gl_FragDepth = float(instance) / 65535.0;
}
