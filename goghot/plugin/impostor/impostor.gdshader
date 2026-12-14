shader_type spatial;
// Goghot octahedral impostor (made by GoghotImpostorBaker / the "Bake Impostor" inspector button).
// A camera-facing quad: the three atlas frames nearest to the view direction (hemi-octahedral grid,
// frames x frames views over the upper hemisphere) are reprojected onto the quad and blended, with
// the baked normals lit as usual. In the shadow pass (orthographic) it faces the light, so far shadows
// have the right outline. Card: a 1x1 QuadMesh, or (baked strips) GoghotImpostorBaker.strip_mesh(): 8
// horizontal strips whose edges follow the outline of the three blended views, so the transparent
// surroundings are never shaded. The instance transform is the original object's transform.
// Set custom_aabb on the instance (the vertices move in the shader).
render_mode cull_disabled, world_vertex_coords;

uniform sampler2D albedo_atlas : source_color, filter_linear_mipmap, repeat_disable;
uniform sampler2D normal_depth_atlas : filter_linear_mipmap, repeat_disable;
uniform int frames = 8;
uniform vec3 center_local;
uniform float radius_local = 1.0;
uniform float alpha_cut : hint_range(0.0, 1.0) = 0.5;
uniform float roughness : hint_range(0.0, 1.0) = 0.9;
uniform float specular : hint_range(0.0, 1.0) = 0.2;
uniform float transmission : hint_range(0.0, 1.0) = 0.0;
// Silhouette strips: x = view index (j * frames + i), y = strip from the top; R/G = left/right edge (0..1).
uniform bool use_strips = false;
uniform sampler2D strip_edges : filter_nearest, repeat_disable;

varying flat ivec2 f0;
varying flat ivec2 f1;
varying flat ivec2 f2;
varying flat vec3 fw;
varying vec2 uv0;
varying vec2 uv1;
varying vec2 uv2;

vec2 hemi_encode(vec3 d) {
	d /= abs(d.x) + abs(d.y) + abs(d.z);
	return vec2(d.x + d.z, d.x - d.z);
}

vec3 hemi_decode(vec2 e) {
	vec2 p = vec2(e.x + e.y, e.x - e.y) * 0.5;
	return normalize(vec3(p.x, 1.0 - abs(p.x) - abs(p.y), p.y));
}

vec3 oct_decode(vec2 e) {
	e = e * 2.0 - 1.0;
	vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0) {
		n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	return normalize(n);
}

// Same basis as the baker's capture camera for the view direction d.
void frame_basis(vec3 d, out vec3 r, out vec3 u) {
	vec3 up = abs(d.y) > 0.999 ? vec3(0.0, 0.0, -1.0) : vec3(0.0, 1.0, 0.0);
	r = normalize(cross(up, d));
	u = cross(d, r);
}

// Where the ray (p + t*dir) crosses the plane of frame g, in that frame's 0..1 UV.
vec2 frame_uv(ivec2 g, vec3 p, vec3 dir) {
	vec3 d = hemi_decode(vec2(g) / float(frames - 1) * 2.0 - 1.0);
	vec3 r;
	vec3 u;
	frame_basis(d, r, u);
	float t = -dot(p, d) / min(dot(dir, d), -1e-4);
	vec3 x = p + dir * t;
	return vec2(dot(x, r), -dot(x, u)) / radius_local * 0.5 + 0.5;
}

void vertex() {
	vec3 c = (MODEL_MATRIX * vec4(center_local, 1.0)).xyz;
	float s = length(MODEL_MATRIX[0].xyz);
	bool ortho = PROJECTION_MATRIX[3][3] > 0.5;
	vec3 to_cam = ortho ? normalize(INV_VIEW_MATRIX[2].xyz) : normalize(CAMERA_POSITION_WORLD - c);
	vec3 r;
	vec3 u;
	frame_basis(to_cam, r, u);

	// The three atlas views around the view direction (object space).
	mat3 inv = inverse(mat3(MODEL_MATRIX));
	vec3 v = inv * to_cam;
	v.y = max(v.y, 0.0);
	v = length(v) > 1e-5 ? normalize(v) : vec3(0.0, 1.0, 0.0);
	vec2 g = (hemi_encode(v) * 0.5 + 0.5) * float(frames - 1);
	vec2 b = min(floor(g), float(frames - 2));
	vec2 f = g - b;
	ivec2 ib = ivec2(b);
	if (f.x + f.y < 1.0) {
		f0 = ib;
		fw = vec3(1.0 - f.x - f.y, f.x, f.y);
	} else {
		f0 = ib + ivec2(1);
		fw = vec3(f.x + f.y - 1.0, 1.0 - f.y, 1.0 - f.x);
	}
	f1 = ib + ivec2(1, 0);
	f2 = ib + ivec2(0, 1);

	vec2 card = UV;
	if (use_strips) {
		// This vertex's strip, cut to the union of the three views' edges in that row. Above ~30 degrees
		// the views turn against each other around the view axis and their rows no longer line up with
		// the card's: widen back to the full card between 25 and 35 degrees.
		int k = int(UV2.x + 0.5);
		vec2 e0 = texelFetch(strip_edges, ivec2(f0.y * frames + f0.x, k), 0).rg;
		vec2 e1 = texelFetch(strip_edges, ivec2(f1.y * frames + f1.x, k), 0).rg;
		vec2 e2 = texelFetch(strip_edges, ivec2(f2.y * frames + f2.x, k), 0).rg;
		float left = min(e0.x, min(e1.x, e2.x));
		float right = max(e0.y, max(e1.y, e2.y));
		float wide = smoothstep(0.42, 0.57, v.y); // sin 25 deg .. sin 35 deg
		left = mix(left, 0.0, wide);
		right = mix(right, 1.0, wide);
		card.x = left < right ? mix(left, right, UV.x) : 0.5; // empty row: collapsed, nothing drawn
	}
	vec2 q = vec2(card.x - 0.5, 0.5 - card.y) * 2.0;
	vec3 pw = c + (r * q.x + u * q.y) * radius_local * s;
	VERTEX = pw;
	NORMAL = to_cam;
	TANGENT = r;
	BINORMAL = u;

	vec3 p = inv * (pw - c);
	vec3 dir = ortho ? -v : normalize(inv * (pw - CAMERA_POSITION_WORLD));
	uv0 = frame_uv(f0, p, dir);
	uv1 = frame_uv(f1, p, dir);
	uv2 = frame_uv(f2, p, dir);
}

void sample_frame(ivec2 g, vec2 uv, float w, inout vec4 col, inout vec4 nd) {
	if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))) || w <= 0.0) {
		return;
	}
	vec2 a = (vec2(g) + uv) / float(frames);
	col += texture(albedo_atlas, a) * w;
	nd += texture(normal_depth_atlas, a) * w;
}

void fragment() {
	vec4 col = vec4(0.0);
	vec4 nd = vec4(0.0);
	sample_frame(f0, uv0, fw.x, col, nd);
	sample_frame(f1, uv1, fw.y, col, nd);
	sample_frame(f2, uv2, fw.z, col, nd);
	// Transparent texels are black: colour and normal are coverage-weighted, divide it back out.
	ALBEDO = col.rgb / max(col.a, 1e-3);
	ALPHA = col.a;
	ALPHA_SCISSOR_THRESHOLD = alpha_cut;
	vec3 n = oct_decode(nd.rg / max(nd.a, 1e-3));
	NORMAL = normalize((VIEW_MATRIX * vec4(normalize(mat3(MODEL_MATRIX) * n), 0.0)).xyz);
	ROUGHNESS = roughness;
	SPECULAR = specular;
	BACKLIGHT = ALBEDO * transmission;
}
