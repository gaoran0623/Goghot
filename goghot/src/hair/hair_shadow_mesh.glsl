// Godot shading language (not GLSL): material of GoghotHair's shadow-only proxy mesh. Each strand segment is a
// quad (UV.x: index of its first point, UV.y: corner 0..3) expanded in the light's view from the point texture
// written by the hair effect. Fibers thinner than a shadow map texel are widened to one texel and dithered by
// their coverage, so the shadow map filtering turns many thin fibers into a partial shadow.
shader_type spatial;
render_mode skip_vertex_transform, cull_disabled, unshaded, shadows_disabled;

uniform highp sampler2D points : filter_nearest; // xyz: world position, w: width (0 = not drawn)
uniform float opacity = 1.0;
const int TEX_WIDTH = 4096;

varying float coverage;
varying float seed;

vec4 point_at(int i) {
	return texelFetch(points, ivec2(i % TEX_WIDTH, i / TEX_WIDTH), 0);
}

void vertex() {
	int i = int(UV.x + 0.5);
	int corner = int(UV.y + 0.5);
	vec4 a = point_at(i);
	vec4 b = point_at(i + 1);
	float end = float(corner >> 1);
	float side = (corner & 1) == 0 ? -1.0 : 1.0;
	vec3 va = (VIEW_MATRIX * vec4(a.xyz, 1.0)).xyz;
	vec3 vb = (VIEW_MATRIX * vec4(b.xyz, 1.0)).xyz;
	vec3 vp = mix(va, vb, end);
	float w = mix(a.w, b.w, end);
	vec2 t = vb.xy - va.xy;
	vec2 perp = dot(t, t) > 1e-20 ? normalize(vec2(-t.y, t.x)) : vec2(1.0, 0.0);
	// Shadow map texel size at this point (orthographic: clip w = 1; perspective: grows with depth).
	float clip_w = abs((PROJECTION_MATRIX * vec4(vp, 1.0)).w);
	float texel = 2.0 * clip_w / max(abs(PROJECTION_MATRIX[0][0]) * VIEWPORT_SIZE.x, 1e-6);
	float drawn = max(w, texel);
	coverage = (a.w > 0.0 && b.w > 0.0) ? opacity * w / drawn : 0.0;
	if (coverage <= 0.0) {
		drawn = 0.0;
	}
	seed = fract(float(i) * 0.6180339887);
	vp.xy += perp * (side * 0.5 * drawn);
	VERTEX = vp;
	NORMAL = vec3(0.0, 0.0, 1.0);
}

void fragment() {
	// Interleaved gradient noise, offset per segment so overlapping fibers do not cut the same pixels.
	vec2 f = FRAGCOORD.xy + seed * vec2(37.0, 17.0);
	float noise = fract(52.9829189 * fract(dot(f, vec2(0.06711056, 0.00583715))));
	if (coverage <= noise) {
		discard;
	}
	ALBEDO = vec3(0.0);
}
