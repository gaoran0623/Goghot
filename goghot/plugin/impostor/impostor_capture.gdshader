shader_type spatial;
// Goghot impostor baking: draws a mesh surface unlit into the capture viewport.
// mode 0: albedo (linear in, sRGB out, like any colour). mode 1: octahedral normal (RG) + depth (B),
// pre-converted so the viewport's linear->sRGB output stores the raw values.
render_mode unshaded, cull_disabled, shadows_disabled, fog_disabled;

uniform int mode = 0;
uniform vec4 albedo_color : source_color = vec4(1.0);
uniform sampler2D albedo_texture : source_color, filter_linear_mipmap, repeat_enable;
uniform bool use_texture = false;
uniform bool use_vertex_color = false;
uniform float alpha_cut = 0.0; // 0: opaque
uniform vec3 uv_scale = vec3(1.0);
uniform vec3 uv_offset = vec3(0.0);
uniform vec3 bake_center;      // capture space (the baked object's space)
uniform float bake_radius = 1.0;
uniform vec3 view_dir = vec3(0.0, 0.0, 1.0); // from the centre toward the capture camera

varying vec3 n_obj;
varying vec3 p_obj;

vec2 oct_encode(vec3 n) {
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	vec2 e = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return e * 0.5 + 0.5;
}

vec3 srgb_to_linear(vec3 c) {
	return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}

void vertex() {
	UV = UV * uv_scale.xy + uv_offset.xy;
	n_obj = (MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz;
	p_obj = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
}

void fragment() {
	vec4 c = albedo_color;
	if (use_texture) {
		c *= texture(albedo_texture, UV);
	}
	if (use_vertex_color) {
		c *= COLOR;
	}
	if (alpha_cut > 0.0 && c.a < alpha_cut) {
		discard;
	}
	if (mode == 0) {
		ALBEDO = c.rgb;
	} else {
		vec3 n = normalize(n_obj) * (FRONT_FACING ? 1.0 : -1.0);
		float d = clamp(dot(p_obj - bake_center, view_dir) / bake_radius * 0.5 + 0.5, 0.0, 1.0);
		ALBEDO = srgb_to_linear(vec3(oct_encode(n), d));
	}
}
