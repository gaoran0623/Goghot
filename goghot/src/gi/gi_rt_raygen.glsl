// World tracer ray generation: one invocation per probe ray left unresolved by the screen trace.
// Hit radiance = emission + albedo * (direct + indirect). Direct is always traced fresh (shadow
// rays). Indirect comes from one cosine bounce ray whose hit is shaded the same way, using the
// radiance cache only for its own indirect term (infinite bounces build up over frames). The cache
// stores incident indirect radiance per cell; a mature cell replaces the noisy single sample.
// Back faces return black (the ray started inside geometry or passed through a wall gap).
layout(location = 0) rayPayloadEXT HitPayload hit;
layout(location = 1) rayPayloadEXT HitPayload shadow; // t: 1 = light reached; glass0.rgb: glass transmittance
// Transmittance of the glass in front of the last trace_hit's hit (all of it on a miss).
vec3 hit_glass = vec3(1.0);

float omni_attenuation(float dist, float range, float decay) {
	float nd = dist / max(range, 1e-4);
	nd *= nd;
	nd *= nd;
	nd = max(1.0 - nd, 0.0);
	nd *= nd;
	return nd * pow(max(dist, 1e-4), -decay);
}

// Area light (type 3): one random point q on the rectangle (seed), its single sample estimate of
// the rectangle's irradiance: radiance * cos_light * area / d^2 (times Godot's distance window at the
// closest point). Returns false when p is behind the light. L / dist point to q (shadow ray target).
bool area_light_sample(Light l, vec3 p, uint seed, out vec3 L, out float dist, out float atten) {
	vec3 c = l.vec_type.xyz;
	vec3 e = l.spot.xyz;
	atten = 0.0;
	L = vec3(0.0, 1.0, 0.0);
	dist = 1.0;
	if (dot(p - c, e) <= 0.0) {
		return false;
	}
	float ha = length(l.area_a.xyz), hb = length(l.area_b.xyz);
	vec3 ua = l.area_a.xyz / max(ha, 1e-6), ub = l.area_b.xyz / max(hb, 1e-6);
	vec3 rel = p - c;
	vec3 closest = c + ua * clamp(dot(rel, ua), -ha, ha) + ub * clamp(dot(rel, ub), -hb, hb);
	float dc = max(distance(p, closest), 1e-4);
	float window = omni_attenuation(dc, l.color_range.w, l.params.x) * dc * dc;
	vec3 q = c + l.area_a.xyz * (hash_f(seed) * 2.0 - 1.0) + l.area_b.xyz * (hash_f(seed + 1u) * 2.0 - 1.0);
	vec3 d = q - p;
	dist = max(length(d), 1e-4);
	L = d / dist;
	float cos_l = dot(-L, e);
	if (cos_l <= 0.0) {
		return false;
	}
	atten = window * cos_l * (4.0 * ha * hb) / (dist * dist);
	return true;
}

// Omni / spot distance attenuation (Godot's), times Godot's spot cone falloff for spots.
float light_attenuation(Light l, vec3 L, float dist) {
	float a = omni_attenuation(dist, l.color_range.w, l.params.x);
	if (l.vec_type.w > 1.5) {
		float scos = max(dot(-L, l.spot.xyz), l.spot.w);
		float rim = max(1e-4, (1.0 - scos) / max(1.0 - l.spot.w, 1e-6));
		a *= 1.0 - pow(rim, l.params.z);
	}
	return a;
}

// Light reaching o along d up to tmax: 0 blocked, else the transmittance of the glass in between.
vec3 trace_shadow(vec3 o, vec3 d, float tmax) {
	if (!(tmax > 0.0)) {
		return vec3(1.0); // light closer than the ray offset (or NaN): nothing in between; tmax must be >= 0 (VUID-RuntimeSpirv-OpTraceRayKHR-06356)
	}
	shadow.t = 0.0;
	shadow.glass0 = vec4(1.0);
	traceRayEXT(tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
			0x02, 0, 1, 1, o, 0.0, d, tmax, 1); // shadow casters only
	return shadow.t * shadow.glass0.rgb;
}

float trace_visible(vec3 o, vec3 d, float tmax) {
	vec3 v = trace_shadow(o, d, tmax);
	return (v.r + v.g + v.b) * (1.0 / 3.0);
}

vec3 direct_light(vec3 p, vec3 n) {
	vec3 sum = vec3(0.0);
	vec3 o = p + n * max(0.002, length(p - fr.view_to_world[3].xyz) * 1e-4);
	for (int i = 0; i < fr.light_count; i++) {
		Light l = lights[i];
		vec3 L;
		float dist;
		float atten = 1.0;
		if (l.vec_type.w < 0.5) {
			L = -l.vec_type.xyz;
			dist = 1e5;
		} else if (l.vec_type.w > 2.5) {
			uint seed = hash_u(floatBitsToUint(p.x) ^ hash_u(floatBitsToUint(p.y) ^ hash_u(floatBitsToUint(p.z)))) + uint(fr.frame) * 7919u + uint(i) * 104729u;
			if (!area_light_sample(l, p, seed, L, dist, atten)) {
				continue;
			}
		} else {
			vec3 d = l.vec_type.xyz - p;
			dist = length(d);
			L = d / max(dist, 1e-5);
			atten = light_attenuation(l, L, dist);
		}
		float ndl = dot(n, L);
		if (ndl <= 0.0 || atten <= 0.0) {
			continue;
		}
		vec3 vis = l.params.y > 0.5 ? trace_shadow(o, L, dist - 0.01) : vec3(1.0);
		sum += l.color_range.rgb * (ndl * atten * vis);
	}
	return sum;
}

bool trace_hit(vec3 o, vec3 d) {
	hit.t = -1.0;
	hit.two_sided = 0.0;
	hit.glass0 = vec4(1.0, 1.0, 1.0, 1e30);
	hit.glass1 = vec4(1.0, 1.0, 1.0, 1e30);
	traceRayEXT(tlas, gl_RayFlagsNoneEXT, 0xFF, 0, 1, 0, o, 0.0, d, 1e5, 0); // opacity comes from instance flags
	float end = hit.t >= 0.0 ? hit.t : 1e31;
	hit_glass = (hit.glass0.w < end ? hit.glass0.rgb : vec3(1.0)) * (hit.glass1.w < end ? hit.glass1.rgb : vec3(1.0));
	return hit.t >= 0.0;
}

// Thin double sided surfaces (leaves, grass cards, curtains) let part of the light that reaches their
// back side through: a backlit canopy glows instead of staying black on its shaded side (Lumen's two
// sided foliage). Fraction of the back side's direct light transmitted (diffusely, tinted by albedo).
const float TWO_SIDED_TRANSMISSION = 0.4;

vec3 surface_direct(vec3 p, vec3 n, float two_sided) {
	vec3 d = direct_light(p, n);
	if (two_sided > 0.5) {
		d += TWO_SIDED_TRANSMISSION * direct_light(p, -n);
	}
	return d;
}

vec3 cosine_dir(vec3 n, vec2 u) {
	vec3 t = normalize(abs(n.y) < 0.99 ? cross(n, vec3(0, 1, 0)) : cross(n, vec3(1, 0, 0)));
	vec3 b = cross(n, t);
	float r = sqrt(u.x);
	float phi = 2.0 * PI * u.y;
	return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(0.0, 1.0 - u.x)));
}

// Radiance along a ray: miss -> sky, back face -> black, hit -> emission + albedo * (fresh direct +
// cached indirect). No extra bounce ray (used by fog and reflection rays).
vec3 shade_simple(vec3 origin, vec3 dir) {
	if (!trace_hit(origin, dir)) {
		return hit_glass * sky_radiance(dir);
	}
	if (hit.backface > 0.5) {
		return vec3(0.0);
	}
	vec3 glass = hit_glass;
	vec3 p = origin + dir * hit.t;
	vec3 nrm = hit.normal;
	vec3 albedo = hit.albedo;
	vec3 emission = hit.emission;
	float two_sided = hit.two_sided;
	vec4 c;
	vec3 ind = cache_lookup(p, nrm, c) ? c.rgb : vec3(0.0);
	return glass * (emission + albedo * (surface_direct(p, nrm, two_sided) + ind));
}

// Fog GI volume ray: uniform sphere direction from a jittered point in the voxel. Hits are shaded
// with fresh direct light + cached indirect (no extra bounce ray); misses see the sky.
void fog_ray(uint i) {
	uint rpv = uint(max(fr.fog_grid.y, 1));
	uint voxel = i / rpv;
	uint n = uint(fr.fog_grid.x);
	if (voxel >= n * n * n) {
		return;
	}
	uvec3 v = uvec3(voxel % n, (voxel / n) % n, voxel / (n * n));
	uint seed = i * 2654435761u + uint(fr.frame) * 40503u;
	vec3 jitter = vec3(hash_f(seed), hash_f(seed + 1u), hash_f(seed + 2u));
	vec3 origin = fr.fog_origin.xyz + (vec3(v) + jitter) * fr.fog_origin.w;
	float z = hash_f(seed + 3u) * 2.0 - 1.0;
	float phi = 2.0 * PI * hash_f(seed + 4u);
	vec3 dir = vec3(sqrt(max(0.0, 1.0 - z * z)) * vec2(cos(phi), sin(phi)), z);
	fog_rays[i] = vec4(shade_simple(origin, dir), 1.0);
}

// Reflection ray left unresolved by the screen trace (gi_refl_trace.glsl).
void refl_ray(uint i) {
	if (i >= uint(fr.refl_grid.x * fr.refl_grid.y) || refl[i].origin.w != 0.0) {
		return;
	}
	refl[i].radiance = vec4(shade_simple(refl[i].origin.xyz, refl[i].dir.xyz), 1.0);
	refl[i].origin.w = 1.0;
}

// Short-range AO ray: visibility only (shadow casters), up to its length.
void ao_ray(uint i) {
	if (i >= uint(fr.ao_grid.x * fr.ao_grid.y)) {
		return;
	}
	AORay r = ao_rays[i];
	if (r.o.w <= 0.0) {
		return;
	}
	ao_rays[i].d.w = trace_visible(r.o.xyz, r.d.xyz, r.o.w);
}

// ReSTIR spatial reuse: is the neighbour's sample visible from this probe? (shadow casters, like the
// direct light visibility)
void vis_ray(uint i) {
	VisRay v = vis_rays[i];
	if (v.o.w < 0.0) {
		return;
	}
	float len = v.o.w == 0.0 ? 1e5 : v.o.w;
	float vis = trace_visible(v.o.xyz, v.d.xyz, len);
	vis_rays[i].d.w = launch_mode.x == 2u ? vis : (vis > 0.5 ? 1.0 : 0.0); // 2: fraction (glass)
}

// Radiance ray of another effect (strand hair probes), in the VisRay buffer: o.xyz / d.xyz in, o.w < 0 skips;
// out: o = (radiance, 2 if it hit a back face (origin inside geometry) else 1).
void radiance_ray(uint i) {
	VisRay v = vis_rays[i];
	if (v.o.w < 0.0) {
		return;
	}
	vec3 rad = shade_simple(v.o.xyz, v.d.xyz);
	vis_rays[i].o = vec4(rad, (hit.t >= 0.0 && hit.backface > 0.5) ? 2.0 : 1.0);
}

void main() {
	uint ray_index = gl_LaunchIDEXT.x;
	if (launch_mode.x == 1u || launch_mode.x == 2u) {
		vis_ray(ray_index);
		return;
	}
	if (launch_mode.x == 3u) {
		radiance_ray(ray_index);
		return;
	}
	if (fr.ao_grid.z != 0 && ray_index >= uint(fr.ao_grid.w)) {
		ao_ray(ray_index - uint(fr.ao_grid.w));
		return;
	}
	if (fr.refl_grid.z != 0 && ray_index >= uint(fr.refl_grid.w)) {
		refl_ray(ray_index - uint(fr.refl_grid.w));
		return;
	}
	if (ray_index >= uint(fr.fog_grid.w)) {
		if (fr.fog_grid.z != 0) {
			fog_ray(ray_index - uint(fr.fog_grid.w));
		}
		return;
	}
	uint probe_index = ray_index / 32u;
	uint lane = ray_index % 32u;
	uint total = uint(fr.probe_grid.x * fr.probe_grid.y) + min(counter[0], uint(fr.max_adaptive));
	if (probe_index >= total || rays[ray_index].w != 0.0) {
		return; // no ray, or already resolved by the screen trace
	}
	Probe pr = probes[probe_index];
	mat3 v2w = mat3(fr.view_to_world);
	vec3 origin = (fr.view_to_world * vec4(probe_ray_origin(pr), 1.0)).xyz;
	vec3 dir = normalize(v2w * ray_dirs[ray_index].xyz);

	vec3 radiance = sky_radiance(dir);
	vec4 hit0 = vec4(dir, 2.0); // ReSTIR hit record: miss = sky direction
	vec4 hit1 = vec4(0.0);
	bool primary_hit = trace_hit(origin, dir);
	vec3 primary_glass = hit_glass;
	radiance *= primary_glass;
	if (primary_hit) {
		if (hit.backface > 0.5) {
			radiance = vec3(0.0);
			hit0 = vec4(0.0);
		} else {
			vec3 p = origin + dir * hit.t;
			vec3 n = hit.normal;
			hit0 = vec4(p, 1.0);
			hit1 = vec4(n, 0.0);
			vec3 albedo = hit.albedo;
			vec3 emission = hit.emission;
			vec3 direct = surface_direct(p, n, hit.two_sided);

			// Indirect at p: one cosine bounce ray. Its hit radiance is computed with fresh direct light
			// (shadow rays) plus the cached indirect there, so light changes show up in the first two
			// bounces immediately; only higher bounces go through the cache's temporal accumulation.
			uint seed = ray_index * 9176u + uint(fr.frame) * 26699u;
			vec3 d2 = cosine_dir(n, vec2(hash_f(seed), hash_f(seed + 7u)));
			vec3 o2 = p + n * max(0.002, hit.t * 1e-4);
			bool bounce_hit = trace_hit(o2, d2);
			vec3 incoming = hit_glass * sky_radiance(d2);
			if (bounce_hit) {
				if (hit.backface > 0.5) {
					incoming = vec3(0.0);
				} else {
					vec3 p2 = o2 + d2 * hit.t;
					vec3 n2 = hit.normal;
					vec3 a2 = hit.albedo;
					vec3 e2 = hit.emission;
					float ts2 = hit.two_sided;
					vec4 c2;
					vec3 ind2 = cache_lookup(p2, n2, c2) ? c2.rgb : vec3(0.0);
					incoming = hit_glass * (e2 + a2 * (surface_direct(p2, n2, ts2) + ind2));
				}
			}
			// Cache stores incident indirect radiance (cosine-weighted mean = indirect irradiance / PI).
			cache_insert(p, n, incoming);
			vec3 indirect = incoming;
			vec4 c;
			if (cache_lookup(p, n, c) && c.w >= float(fr.cache_mature_frames)) {
				indirect = c.rgb; // smoothed
			}
			radiance = primary_glass * (emission + albedo * (direct + indirect));
		}
	}
	rays[ray_index] = vec4(radiance, 1.0);
	ray_hits[ray_index * 2u] = hit0;
	ray_hits[ray_index * 2u + 1u] = hit1;
}
