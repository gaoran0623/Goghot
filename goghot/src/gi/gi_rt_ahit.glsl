// World tracer any hit: alpha test for alpha scissor materials; alpha blended ones (glass) are passed
// and tint the ray (only those instances are traced non-opaque; opaque geometry never runs this).
hitAttributeEXT vec2 bary;
rayPayloadInEXT HitPayload hit; // GI ray or shadow ray (gi_rt_raygen.glsl)

void main() {
	Geo g = geos[uint(gl_InstanceCustomIndexEXT) + uint(gl_GeometryIndexEXT)];
	if (g.emission.w > 1.5) { // front faces only (terrain): rays from under the surface pass
		uint base = g.index_base + uint(gl_PrimitiveID) * 3u;
		vec3 n = normals[indices[base] + g.vertex_base].xyz * (1.0 - bary.x - bary.y) + normals[indices[base + 1u] + g.vertex_base].xyz * bary.x + normals[indices[base + 2u] + g.vertex_base].xyz * bary.y;
		if (dot(n, gl_ObjectRayDirectionEXT) > 0.0) {
			ignoreIntersectionEXT;
		}
	}
	float scissor = uintBitsToFloat(g.alpha_scissor);
	if (scissor >= 0.0 && sample_albedo(g, hit_uv(g, uint(gl_PrimitiveID), bary)).a < scissor) {
		ignoreIntersectionEXT;
	}
	if (g.opacity < 1.0) {
		// Glass: the clear part (1 - alpha) lets light through as it is, the colored part filters it by
		// its color, so stained glass throws colored light into a room. Never a hit surface.
		vec4 tex = g.texture != 0xFFFFFFFFu ? sample_albedo(g, hit_uv(g, uint(gl_PrimitiveID), bary)) : vec4(1.0);
		float a = clamp(g.opacity * tex.a, 0.0, 1.0);
		vec3 tr = vec3(1.0 - a) + a * clamp(g.albedo.rgb * tex.rgb, 0.0, 1.0);
		float t = gl_HitTEXT;
		if ((gl_IncomingRayFlagsEXT & gl_RayFlagsTerminateOnFirstHitEXT) != 0u) {
			hit.glass0.rgb *= tr; // shadow ray: all glass up to the light (a blocker ends it anyway)
		} else if (t < hit.glass0.w) {
			// nearest so far; the old nearest becomes the second (a third, farther, one is merged in)
			hit.glass1 = hit.glass1.w < 1e29 ? vec4(hit.glass1.rgb * hit.glass0.rgb, hit.glass0.w) : hit.glass0;
			hit.glass0 = vec4(tr, t);
		} else if (hit.glass1.w > 1e29) {
			hit.glass1 = vec4(tr, t);
		} else {
			hit.glass1 = vec4(hit.glass1.rgb * tr, min(hit.glass1.w, t));
		}
		ignoreIntersectionEXT;
	}
}
