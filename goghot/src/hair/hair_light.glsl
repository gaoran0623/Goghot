// Per strand point lighting (lighting is separate from rasterization: the raster interpolates these colors).
// Direct light: Marschner R / TT / TRT lobes (Karis 2016 approximations) + a multiple scattering term,
// shadowed by the fibers between the point and the light (voxel density march -> fibers crossed).
// Ambient: sky SH irradiance, occluded by the fibers toward the outside of the hair.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint pad0, pad1, pad2;
} pc;

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer FrameBuf { Frame fr; };
layout(set = 0, binding = 2, std430) restrict readonly buffer PointInfo { uint pinfo[]; };
layout(set = 0, binding = 3, std430) restrict readonly buffer WorldPoints { vec4 world_pts[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer Density { uint density[]; };
layout(set = 0, binding = 5, std430) restrict writeonly buffer Lit { uvec2 lit[]; }; // packed half rgb
layout(set = 0, binding = 6, std430) restrict readonly buffer VisRays { vec4 vis_rays[]; }; // origin, dir (w: light passed)

float fibers_toward(vec3 p, vec3 dir, HairParams h) {
	float vs = h.vox_origin.w;
	float n = 0.0;
	vec3 q = p + dir * vs; // skip the point's own voxel
	for (int s = 0; s < 2 * VOX; s++) {
		ivec3 v = voxel_of(q, h);
		if (!voxel_inside(v)) {
			break;
		}
		n += float(density[voxel_index(v)]) / DENSITY_SCALE;
		q += dir * vs;
	}
	return n;
}

float hair_g(float b, float theta) {
	return exp(-0.5 * theta * theta / (b * b)) / (sqrt(2.0 * PI) * b);
}

float hair_f(float cos_theta) {
	const float n = 1.55;
	const float f0 = (1.0 - n) * (1.0 - n) / ((1.0 + n) * (1.0 + n));
	float x = 1.0 - cos_theta;
	return f0 + (1.0 - f0) * x * x * x * x * x;
}

// Karis, "Physically Based Hair Shading in Unreal" (2016). T: fiber tangent, V: toward the eye, L: toward the light.
vec3 marschner(vec3 base, float roughness, vec3 T, vec3 V, vec3 L) {
	float sin_l = clamp(dot(T, L), -1.0, 1.0);
	float sin_v = clamp(dot(T, V), -1.0, 1.0);
	float cos_d = cos(0.5 * abs(asin(sin_v) - asin(sin_l)));
	vec3 lp = L - sin_l * T;
	vec3 vp = V - sin_v * T;
	float cos_phi = dot(lp, vp) * inversesqrt(dot(lp, lp) * dot(vp, vp) + 1e-4);
	float cos_half_phi = sqrt(clamp(0.5 + 0.5 * cos_phi, 0.0, 1.0));
	float n_prime = 1.19 / cos_d + 0.36 * cos_d;
	const float shift = 0.035;
	float r2 = roughness * roughness;
	vec3 b = vec3(r2, r2 * 0.5, r2 * 2.0);
	b = max(b, vec3(0.002));
	vec3 s = vec3(0.0);
	{ // R
		float sa = sin(-2.0 * shift);
		float ca = cos(-2.0 * shift);
		float shift_r = 2.0 * sa * (ca * cos_half_phi * sqrt(1.0 - sin_v * sin_v) + sa * sin_v);
		float mp = hair_g(b.x * sqrt(2.0) * cos_half_phi, sin_l + sin_v - shift_r);
		float np = 0.25 * cos_half_phi;
		float fp = hair_f(sqrt(clamp(0.5 + 0.5 * dot(L, V), 0.0, 1.0)));
		s += vec3(mp * np * fp);
	}
	{ // TT
		float mp = hair_g(b.y, sin_l + sin_v - shift);
		float a = 1.0 / n_prime;
		float hh = cos_half_phi * (1.0 + a * (0.6 - 0.8 * cos_phi));
		float f = hair_f(cos_d * sqrt(clamp(1.0 - hh * hh, 0.0, 1.0)));
		float fp = (1.0 - f) * (1.0 - f);
		vec3 tp = pow(max(base, vec3(1e-4)), vec3(0.5 * sqrt(1.0 - hh * hh * a * a) / cos_d));
		float np = exp(-3.65 * cos_phi - 3.98);
		s += mp * np * fp * tp;
	}
	{ // TRT
		float mp = hair_g(b.z, sin_l + sin_v - 4.0 * shift);
		float f = hair_f(cos_d * 0.5);
		float fp = (1.0 - f) * (1.0 - f) * f;
		vec3 tp = pow(max(base, vec3(1e-4)), vec3(0.8 / cos_d));
		float np = exp(17.0 * cos_phi - 16.78);
		s += mp * np * fp * tp;
	}
	return s;
}

vec3 sh_irradiance(vec3 n, HairParams h) {
	// Radiance SH -> irradiance (cosine lobe convolution), / PI for a Lambert-like response.
	const float c0 = 0.886227, c1 = 1.023328, c2 = 0.858086, c3 = 0.247708, c4 = 0.429043;
	vec3 e = c0 * h.sh[0].rgb;
	e += c1 * (h.sh[1].rgb * n.y + h.sh[2].rgb * n.z + h.sh[3].rgb * n.x);
	e += c2 * (h.sh[4].rgb * n.x * n.y + h.sh[5].rgb * n.y * n.z + h.sh[7].rgb * n.x * n.z);
	e += c3 * h.sh[6].rgb * (3.0 * n.z * n.z - 1.0);
	e += c4 * h.sh[8].rgb * (n.x * n.x - n.y * n.y);
	return max(e, vec3(0.0)) / PI;
}

void main() {
	HairParams h = hairs[pc.hair];
	uint i = gl_GlobalInvocationID.x;
	if (i >= h.info.x) {
		return;
	}
	uint info = pinfo[i];
	if (lod_fade(info, h) <= 0.0) {
		return;
	}
	vec3 p = world_pts[i].xyz;
	vec3 prev = (info & PINFO_FIRST) != 0u ? p : world_pts[i - 1].xyz;
	vec3 next = (info & PINFO_LAST) != 0u ? p : world_pts[i + 1].xyz;
	vec3 T = next - prev;
	T = dot(T, T) > 1e-14 ? normalize(T) : vec3(0.0, 1.0, 0.0);
	vec3 V = normalize(fr.cam_pos.xyz - p);
	vec3 base = h.base_color.rgb;
	float roughness = h.base_color.w;
	float sigma = h.shape.y;
	// Toward the outside of the hair volume: away from the voxel grid center.
	vec3 center = h.vox_origin.xyz + vec3(0.5 * VOX) * h.vox_origin.w;
	vec3 out_dir = p - center;
	out_dir = dot(out_dir, out_dir) > 1e-10 ? normalize(out_dir) : vec3(0.0, 1.0, 0.0);
	vec3 color = vec3(0.0);

	if (h.sun_dir.w > 0.0) {
		vec3 L = normalize(h.sun_dir.xyz);
		float n = fibers_toward(p, L, h);
		// The scene's shadow (head, body, buildings), traced by Goghot GI.
		float scene_vis = 1.0;
		if ((h.info.w & HAIR_SCENE_SHADOW) != 0u) {
			float v = vis_rays[i * 2u + 1u].w;
			scene_vis = v < 0.0 ? 1.0 : v;
		}
		// Single scattering: only light that crossed no fiber; multiple scattering: forward scattered through
		// the fibers, tinted by the fiber color each crossing (dual scattering's global term, simplified).
		float direct_t = exp(-sigma * n);
		vec3 ms_t = exp(-sigma * 0.35 * n) * pow(max(base, vec3(1e-3)), vec3(0.5 * n * sigma));
		vec3 spec = marschner(base, roughness, T, V, L);
		// Diffuse-like multiple scattering inside the hair (Kajiya-Kay wrap on the fiber).
		float kajiya = sqrt(max(1.0 - dot(T, L) * dot(T, L), 0.0));
		vec3 diffuse = base * kajiya * (1.0 / PI);
		color += h.sun_color.rgb * scene_vis * (spec * direct_t + diffuse * ms_t);
	}
	if ((h.info.w & 1u) != 0u) {
		float n = fibers_toward(p, out_dir, h);
		float occ = mix(1.0, exp(-sigma * 0.5 * n), h.shape.z);
		vec3 e = sh_irradiance(normalize(out_dir + V), h);
		color += e * (base + 0.04) * occ; // diffuse-like + a faint sheen
	}
	uint dbg = h.info.w >> 8;
	if (dbg != 0u && h.sun_dir.w > 0.0) {
		vec3 L = normalize(h.sun_dir.xyz);
		float n = fibers_toward(p, L, h);
		color = dbg == 1u ? vec3(exp(-sigma * n)) : dbg == 2u ? marschner(base, roughness, T, V, L) * h.sun_color.rgb : vec3(n * 0.05);
	}
	lit[i] = uvec2(packHalf2x16(color.rg), packHalf2x16(vec2(color.b, 0.0)));
}
