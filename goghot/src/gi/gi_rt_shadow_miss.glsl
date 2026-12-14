// Shadow ray miss: the light is visible (times the glass passed on the way, any hit).
struct HitPayload { // gi_rt_common.glsl
	vec3 normal;
	float t;
	vec3 albedo;
	float backface;
	vec3 emission;
	float two_sided;
	vec4 glass0;
	vec4 glass1;
	float light_pdf;
};
layout(location = 1) rayPayloadInEXT HitPayload shadow;
void main() {
	shadow.t = 1.0;
}
