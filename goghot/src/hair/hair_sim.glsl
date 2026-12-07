// Guide strand dynamics. One thread per guide strand, its points solved root to tip.
// Verlet integration (gravity, air damping), then per point: global shape (pull toward the animated pose),
// local shape (the animated bend relative to the parent segment), sphere / capsule colliders, and the length
// constraint as dynamic follow the leader (Müller et al. 2012: the length correction of the child is fed back
// into the parent's velocity as damping). Roots follow the animated pose. The animated pose (`target`) is the
// xform pass output; the density splat (xform pass again) and the child strands follow the simulated guides.
layout(local_size_x = 64) in;

layout(push_constant, std430) uniform Push {
	uint hair;
	uint strands;
	uint flags; // SIM_STEP: advance the simulation this frame, SIM_RESET: start from the animated pose
	uint colliders;
} pc;

#define SIM_STEP 1u
#define SIM_RESET 2u
#define TELEPORT_DIST 1.0 // m: a root that jumps farther restarts its strand from the animated pose

layout(set = 0, binding = 0, std430) restrict readonly buffer Params { HairParams hairs[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer GuideStrands { uvec2 guide_strands[]; }; // first point, count
layout(set = 0, binding = 2, std430) restrict readonly buffer Target { vec4 target[]; }; // animated pose (world), w: width
layout(set = 0, binding = 3, std430) restrict buffer WorldPoints { vec4 sim_pos[]; }; // simulated guide points, w: width
layout(set = 0, binding = 4, std430) restrict buffer SimPrev { vec4 sim_prev[]; }; // last step's positions
layout(set = 0, binding = 5, std430) restrict readonly buffer Colliders { vec4 colliders[]; }; // per collider: a.xyz radius, b.xyz

// Shortest arc rotation taking unit vector a to unit vector b, applied to v.
vec3 rotate_arc(vec3 a, vec3 b, vec3 v) {
	float c = dot(a, b);
	if (c > 0.99999) {
		return v;
	}
	vec3 axis = cross(a, b);
	if (c < -0.9999) {
		return -v; // opposite: any half turn (rare: a segment folded back)
	}
	// Rodrigues with sin = |axis|, cos = c.
	return v * c + cross(axis, v) + axis * (dot(axis, v) / (1.0 + c));
}

// Pushes p out of the colliders. A collider never pushes a point farther out than its animated pose (`rest`):
// hair groomed inside a collider (a collider larger than the scalp) stays where it was groomed.
vec3 collide(vec3 p, vec3 rest, float r_point) {
	for (uint k = 0u; k < pc.colliders; k++) {
		vec4 a = colliders[k * 2u];
		vec3 b = colliders[k * 2u + 1u].xyz;
		vec3 ab = b - a.xyz;
		float len2 = dot(ab, ab);
		float t = len2 > 1e-10 ? clamp(dot(p - a.xyz, ab) / len2, 0.0, 1.0) : 0.0;
		vec3 c = a.xyz + ab * t;
		vec3 d = p - c;
		float tr = len2 > 1e-10 ? clamp(dot(rest - a.xyz, ab) / len2, 0.0, 1.0) : 0.0;
		float r = min(a.w + r_point, distance(rest, a.xyz + ab * tr));
		float dd = dot(d, d);
		if (dd < r * r) {
			p = c + (dd > 1e-12 ? d * inversesqrt(dd) : vec3(0.0, 1.0, 0.0)) * r;
		}
	}
	return p;
}

void main() {
	uint s = gl_GlobalInvocationID.x;
	if (s >= pc.strands) {
		return;
	}
	HairParams h = hairs[pc.hair];
	uvec2 gs = guide_strands[s];
	uint a = gs.x;
	uint n = gs.y;
	vec4 t_root = target[a];
	bool reset = (pc.flags & SIM_RESET) != 0u || distance(sim_pos[a].xyz, t_root.xyz) > TELEPORT_DIST;
	bool step = (pc.flags & SIM_STEP) != 0u && !reset;
	float dt = h.sim0.w;
	vec3 g = h.sim0.xyz * dt * dt;
	// Per step strengths, independent of the frame rate (given per 1/60 s).
	float steps = dt * 60.0;
	float k_global = 1.0 - pow(1.0 - h.sim1.x, steps);
	float k_local = 1.0 - pow(1.0 - h.sim1.y, steps);
	float keep_v = pow(1.0 - h.sim1.z, steps) * h.sim1.w; // time corrected Verlet: last displacement * dt / last dt
	const float FTL_DAMPING = 0.9;

	// Root: animated.
	vec3 parent = step || reset ? t_root.xyz : sim_pos[a].xyz;
	if (step || reset) {
		sim_prev[a] = vec4(reset ? t_root.xyz : sim_pos[a].xyz, 0.0);
	}
	sim_pos[a] = vec4(parent, t_root.w);
	vec3 grand = parent;
	vec3 parent_old = parent;
	vec3 parent_shift = vec3(0.0);
	vec4 t0 = t_root; // animated pose of the parent, grandparent
	vec3 t_grand = t_root.xyz;
	for (uint i = a + 1u; i < a + n; i++) {
		vec4 t1 = target[i];
		vec3 x = sim_pos[i].xyz;
		vec3 out_p = x;
		if (reset) {
			out_p = t1.xyz;
			sim_prev[i] = vec4(out_p, 0.0);
		} else if (step) {
			vec3 p = x + (x - sim_prev[i].xyz) * keep_v + g;
			vec3 p_free = p;
			float rest = distance(t0.xyz, t1.xyz);
			// Global shape: stronger at the root, fading toward the tip.
			float along = float(i - a) / float(n - 1u);
			p = mix(p, t1.xyz, k_global * (1.0 - 0.75 * along));
			p_free = p; // the global pull counts as velocity (it is what holds the hair up against gravity)
			// Local shape: the animated segment, rotated with how the parent segment turned.
			vec3 seg = t1.xyz - t0.xyz;
			if (i >= a + 2u) {
				vec3 pr = t0.xyz - t_grand;
				vec3 pc_ = parent - grand;
				if (dot(pr, pr) > 1e-14 && dot(pc_, pc_) > 1e-14) {
					seg = rotate_arc(normalize(pr), normalize(pc_), seg);
				}
			}
			// The first segment keeps the root direction (the strand leaves the scalp at its groomed angle).
			p = mix(p, parent + seg, i == a + 1u ? 1.0 : k_local);
			// The local pull moves the point without adding velocity (as velocity it rings like a spring along the
			// strand).
			vec3 shift = p - p_free;
			p = collide(p, t1.xyz, 0.5 * t1.w);
			// Length: follow the leader.
			vec3 d = p - parent;
			float dl = length(d);
			out_p = parent + (dl > 1e-9 ? d / dl : normalize(seg + vec3(0.0, 1e-9, 0.0))) * rest;
			// DFTL: the parent's velocity takes the child's correction (damped).
			if (i >= a + 2u) {
				sim_prev[i - 1u] = vec4(parent_old + parent_shift + FTL_DAMPING * (out_p - p), 0.0);
			}
			parent_old = x;
			parent_shift = shift;
		}
		sim_pos[i] = vec4(out_p, t1.w);
		grand = parent;
		parent = out_p;
		t_grand = t0.xyz;
		t0 = t1;
	}
	if (step) {
		sim_prev[a + n - 1u] = vec4(parent_old + parent_shift, 0.0);
	}
}
