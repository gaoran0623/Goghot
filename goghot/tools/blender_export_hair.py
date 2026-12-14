# Export Blender hair curves (Curves objects, evaluated: geometry nodes / modifiers applied) to the GHAIR1 binary
# read by GoghotHairData.load_ghair. Points are written in world space (meters, Blender Z-up; the loader converts
# to Y-up), widths are the curve radius * 2 (or --width when the curves have no radius).
#
#   blender -b scene.blend --python blender_export_hair.py -- --object "Hair" --out hair.ghair [--width 0.00008]
#
# Format: b"GHAIR1", uint32 strands, uint32 points, int32 offsets[strands + 1], float32 xyz[points],
# float32 width[points] (little endian).
import struct
import sys

import bpy


def main():
    argv = sys.argv[sys.argv.index("--") + 1 :] if "--" in sys.argv else []
    args = {"--object": None, "--out": None, "--width": "0"}
    for i in range(0, len(argv) - 1, 2):
        args[argv[i]] = argv[i + 1]
    obj = bpy.data.objects.get(args["--object"]) if args["--object"] else None
    if obj is None or obj.type != "CURVES":
        names = [o.name for o in bpy.data.objects if o.type == "CURVES"]
        raise SystemExit("--object must name a Curves object; found: %s" % names)
    if not args["--out"]:
        raise SystemExit("--out is required")
    fixed_width = float(args["--width"])

    dg = bpy.context.evaluated_depsgraph_get()
    ev = obj.evaluated_get(dg)
    curves = ev.data
    mw = ev.matrix_world
    n_points = len(curves.points)
    pos = [0.0] * (n_points * 3)
    curves.attributes["position"].data.foreach_get("vector", pos)
    radius = None
    if fixed_width <= 0.0 and "radius" in curves.attributes:
        radius = [0.0] * n_points
        curves.attributes["radius"].data.foreach_get("value", radius)
    scale = mw.to_scale()
    s = (abs(scale.x) + abs(scale.y) + abs(scale.z)) / 3.0

    offsets = [c.first_point_index for c in curves.curves] + [n_points]
    # Keep curves with at least two points.
    keep = [i for i in range(len(curves.curves)) if offsets[i + 1] - offsets[i] >= 2]
    out_offsets = [0]
    out_pos = []
    out_w = []
    for i in keep:
        for p in range(offsets[i], offsets[i + 1]):
            v = mw @ __import__("mathutils").Vector(pos[p * 3 : p * 3 + 3])
            out_pos += [v.x, v.y, v.z]
            out_w.append(fixed_width if radius is None else 2.0 * radius[p] * s)
        out_offsets.append(len(out_w))

    with open(args["--out"], "wb") as f:
        f.write(b"GHAIR1")
        f.write(struct.pack("<II", len(keep), len(out_w)))
        f.write(struct.pack("<%di" % len(out_offsets), *out_offsets))
        f.write(struct.pack("<%df" % len(out_pos), *out_pos))
        f.write(struct.pack("<%df" % len(out_w), *out_w))
    widths = sorted(out_w)
    print("GHAIR exported %d strands, %d points to %s (width median %.6f m)" % (len(keep), len(out_w), args["--out"], widths[len(widths) // 2] if widths else 0.0))


main()
