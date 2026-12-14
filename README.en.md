# Goghot

[中文](README.md) | **English**

**Goghot is a fork of Godot that aims for fully automatic real-time global illumination close to Unreal's Lumen.** No baking: place the sun, the sky and the lights, light in physical units, and interiors, exteriors and the transitions between them come out right, while the scene moves, objects are added or removed and lights are switched on and off. It is a general solution, not tuned for any particular game: one set of default parameters for every scene.

Based on Godot `master` (4.8-beta). The GI itself lives in a GDExtension ([`goghot/`](goghot/)); the engine only carries a few small, independent patches (see [Engine patches](#engine-patches)).

**About the name:** Goghot is **Godot** plus a pun on **Van Gogh**, whose paintings are known for their light and color, which is what this project is about: light bouncing and coloring a scene naturally.

**Why no pull requests to Godot:** the code of this project was written mostly with the help of AI (Claude), and Godot does not currently accept AI-generated contributions. Some of the engine patches are also specific to Goghot (for example the Goghot GI option in Environment) rather than general upstream features. So Goghot is maintained as a separate fork: rebased onto the latest upstream, with each engine patch kept as its own commit.

## Comparison

Each row, left to right: no GI, Godot's built-in SDFGI, Goghot (tier A, hardware ray tracing), Blender Cycles reference (1024 spp). Top right: [FLIP](https://github.com/NVlabs/flip) error against Cycles, lower is better. 960×540, one set of default parameters, no per-scene tuning.

**Closed Cornell box** (color bleeding; no sky light may leak in)
![Cornell Box](goghot/docs/compare/cornell_box.jpg)

**Room with a single window** (light enters through the window and lights the room through multiple bounces)
![Indoor window](goghot/docs/compare/indoor_window.jpg)

**Sponza atrium** (Crytek Sponza, textured materials, sunlight from above)
![Sponza](goghot/docs/compare/sponza.jpg)

**Many emissive objects** (no lights at all, only emissive materials)
![Emissive](goghot/docs/compare/emissive_many.jpg)

**Walking out through a door** (the camera goes from inside to outside; this frame is outside)
![Door transition](goghot/docs/compare/door_transition.jpg)

**Outdoors, daytime**
![Outdoor day](goghot/docs/compare/outdoor_day.jpg)

**Dense foliage** (alpha-tested leaves; light passes through the gaps)
![Foliage](goghot/docs/compare/foliage.jpg)

**Dusk with volumetric fog**
![Dusk fog](goghot/docs/compare/dusk_fog.jpg)

Mean FLIP over the 3 reference frames of each camera path (static start, moving, end), produced by [`goghot/testbench`](goghot/testbench/) on an RTX 5070:

| Scene | No GI | Godot SDFGI | **Goghot tier A** |
|---|---|---|---|
| cornell_box | 0.739 | 0.633 | **0.054** |
| indoor_window | 0.822 | 0.389 | **0.054** |
| sponza | 0.546 | 0.118 | **0.079** |
| emissive_many | 0.709 | 0.422 | **0.112** |
| door_transition | 0.402 | 0.328 | **0.053** |
| outdoor_day | 0.111 | 0.276 | **0.032** |
| foliage | 0.161 | 0.240 | **0.088** |
| dusk_fog | 0.231 | 0.466 | **0.201** |

Most of the dusk_fog error comes from a brightness difference between Godot's volumetric fog and Cycles: without GI the luminance ratio is already 1.21. The test bench has 17 scenes and can also run tier B (voxels) or compare against Godot's SSIL and VoxelGI (`--gi`).

## Usage

1. Build this fork's engine and the extension in [`goghot/`](goghot/) (see [Building](#building)).
2. Copy `goghot/testbench/addons/goghot/` into your project.
3. **Tick "Goghot GI" in the Environment** of your WorldEnvironment or camera. It sits next to SDFGI; quality is Low, Medium or High (default High).

That is all: no node, no Compositor setup. Views with Goghot GI enabled turn their SDFGI and VoxelGI off and Goghot takes over.

Alternatively, use the `PotatoEaterGI` node (named after Van Gogh's *The Potato Eaters*) for more control: tracer tier, debug views, histogram auto exposure and more. See [`goghot/README.md`](goghot/README.md).

Supported content: MeshInstance3D (static, alpha-tested, skinned, blend shapes), MultiMeshInstance3D, CSG, GridMap; BaseMaterial3D colors, textures, emission, alpha scissor and blending (glass); DirectionalLight3D, OmniLight3D, SpotLight3D, AreaLight3D; Panorama and Procedural skies; physical light units.

## Architecture

A unified final gather with interchangeable world tracers:

- **Screen-space probes**: one per 16×16 pixels, plus adaptive probes where depth or normals change sharply. Each probe traces 32 importance-sampled octahedral rays, followed by temporal and spatial filtering.
- **Trace order**: screen trace (HZB, previous frame color) → world tracer → sky (L2 SH).
- **World tracer** tiers:
  - **Tier A**: hardware ray tracing (Vulkan, BLAS/TLAS). Any-hit for alpha-tested foliage; skinned meshes get BLASes over Godot's skinned vertex buffers.
  - **Tier B**: voxels (clipmap + DDA) for GPUs without ray tracing.
  - **Tier C**: screen space only.
- **World-space radiance cache**: spatial hash (after SHaRC), camera-centered clipmap. It handles multiple bounces, off-screen emission and distant denoising; volumetric fog samples it directly.
- **Reflections**: rough surfaces reuse the probes; glossy ones use SSR with a world tracer fallback.
- **Exposure**: optional histogram auto exposure (trimmed high / low percentiles, center weighted).
- **Scene data** comes straight from the engine (patch 5): only changed instances are updated, and the TLAS is built from a packed buffer without creating any objects per frame.

## Comparison with Lumen and Nanite

Goghot's GI follows Lumen's architecture and its virtual geometry follows Nanite, but both keep only what gives a large gain for a small change. The tables below list the main similarities and differences; the Lumen and Nanite columns are based on Epic's public material (SIGGRAPH talks, official documentation).

### GI: Goghot and Lumen

| | Lumen | Goghot |
|---|---|---|
| Final gather | Screen-space probes (about one per 16 pixels, adaptive placement), 8×8 octahedral rays per probe, importance sampled from the BRDF and last frame's incoming light | Same idea: one probe per 16×16 pixels plus probes where depth or normals change sharply; 32 rays per probe (configurable), importance sampled |
| Trace order | Screen traces → mesh distance fields / global distance field (software) or hardware ray tracing → sky | Screen traces (HZB) → hardware ray tracing (tier A) or voxel HDDA (tier B) → sky |
| GPUs without ray tracing | Software ray tracing: mesh distance fields + global distance field | Tier B: voxel clipmap + HDDA; tier C is screen space only |
| Lighting at the hit | Surface Cache: a few "cards" captured per mesh (material, direct light, radiosity), looked up at the hit; hardware ray tracing can also use Hit Lighting, which runs the material and lighting at the hit | A low-resolution albedo / emission table per instance; direct light computed at the hit (shadow rays), indirect light from the radiance cache. ShaderMaterial gives only its average color (material capture) |
| Multiple bounces | Radiosity on the Surface Cache, plus a world-space radiance cache | World-space spatial hash radiance cache (SHaRC style), camera-centered clipmap |
| Reflections | Rough surfaces reuse the probes; glossier ones trace their own reflection rays, lit from the Surface Cache or with Hit Lighting | Rough surfaces reuse the probes; glossy ones use SSR with a world tracer fallback |
| Translucency, volumetric fog | Translucency Volume, also sampled by the fog | Translucent surfaces and volumetric fog sample the radiance cache (engine patch 3); alpha-blended materials let GI rays through, filtered by their color |
| Small lights, gaps | Experimental ReSTIR Gather in newer versions | Optional probe-level ReSTIR (off by default) |
| Exposure | The engine's auto exposure (Eye Adaptation) | Histogram auto exposure that simulates eye adaptation from absolute luminance |
| Integration | Built into the engine | A GDExtension + a few independent engine patches; a checkbox in Environment |

- **Main gaps**:
  - No Surface Cache: hit materials come from low-resolution tables and ShaderMaterial only gives its average color, so complex materials show less detail in reflections than with Lumen.
  - No distance field software tracing: GPUs without ray tracing use tier B, which is darker and blurrier than Lumen's software ray tracing.
  - Scale: Lumen is proven on large open worlds and consoles; Goghot has only been measured on an RTX 5070 with mid-sized scenes.
- **Simpler**: hardware ray tracing is the default path and direct light is computed at the hit, so there are no cards to maintain; the engine hands the scene data over directly (patch 5) and only changed instances are updated.

### Virtual geometry: Goghot and Nanite

Goghot's virtual geometry is `modules/cluster_lod` plus a few Forward+ engine patches, and covers only part of Nanite:

| | Nanite | Goghot |
|---|---|---|
| Clusters and hierarchy | 128 triangles per cluster; clusters are grouped and simplified with the group's outer boundary locked, forming a DAG; levels of detail join without cracks | Same: at most 128 triangles, a DAG, outer group boundaries locked; errors and bounding spheres increase monotonically up the DAG. Meshes with many open edges or loose parts stop simplifying at about 30% |
| Level of detail selection | GPU traversal of a cluster BVH (persistent threads), cut chosen by screen-space error | One compute dispatch per instance × surface, one thread per cluster (sorted by parent error, only the prefix that can be selected is tested); no BVH and a fixed cost per instance, so farther away Godot's own whole-mesh LOD is drawn instead |
| Culling | Frustum + two-pass HZB occlusion culling | Frustum + normal cone (backface) culling; no HZB occlusion culling (the depth prepass already keeps hidden pixels from being shaded). Skinned meshes, multiview and materials that move vertices are not culled |
| Rasterization | Hardware raster for large triangles, compute software raster for small ones (64-bit atomics into the visibility buffer) | Hardware raster only: one indirect draw per selected cluster, multi-draw indirect with a count buffer |
| Shading | Visibility buffer → shading binned by material | G-buffer deferred lighting by default (lighting runs once per pixel); a true visibility buffer is optional (off by default, currently slower than the G-buffer path) |
| Shadows | Virtual Shadow Maps with page caching | Godot's shadow maps, plus caching of far directional cascades; each shadow region selects its own cut, coarser for directional shadows |
| Ray tracing | A fallback mesh (newer versions can trace Nanite geometry directly) | The coarsest Godot import LOD whose error is at most 2% of the mesh size; the DAG's coarse levels are planned |
| Streaming | Cluster pages are streamed, so model size is not limited by VRAM | No streaming, everything stays resident |
| Coverage | Static meshes, skinned meshes (newer versions), masked materials, World Position Offset and more | MeshInstance3D meshes (import option `cluster_lod/enabled`); MultiMesh and particles use the regular path; Forward+ only |

- **Gains**: mostly when a single large mesh is visible both near and far (terrain, buildings, high-poly scans). In scenes with many small objects, Godot's whole-mesh LOD is already enough.
- **Not planned for now**: software rasterization (small triangles) and streaming, which matter less for desktop games.

## Engine patches

Each one is its own commit (prefix `[engine]`) so the fork rebases cleanly:

1. **External indirect light**: a Compositor effect can provide the indirect light that replaces Forward+'s ambient term; StandardMaterial3D works unchanged. Such an effect replaces SDFGI and VoxelGI.
2. **GPU vertex buffers of skinned meshes** exposed to the extension for BLAS builds (only buffers the skinning has written).
3. **Volumetric fog** can sample an external GI cache.
4. **Vulkan ray tracing fix**: TLAS instances reference a BLAS through the acceleration structure's own device address.
5. **Scene instance feed** (`RenderingServer.scenario_goghot_feed_poll`) and packed TLAS builds (`RenderingDevice.tlas_build_packed`).
6. **Built-in auto exposure fix**: NaN, Inf and negative pixels count as black, and a broken exposure history recovers. Before, a single NaN pixel turned the whole frame black or made it flash white.
7. **Goghot GI option in Environment**: the extension registers a global GI effect that runs for every view whose environment enables it.

## Test bench

[`goghot/testbench/`](goghot/testbench/) has 17 scenes: Cornell box, interiors, outdoor day, dusk with fog, door transition, dense foliage, many emissive objects, glass, reflections, a crowd of skinned characters, a day / night cycle, a dynamic scene, a large town, Sponza, area lights and more.

- Every scene has a fixed camera path; frames are rendered from the command line and compared against Blender Cycles renders of the same scene.
- Metrics: FLIP, SSIM, luminance ratio, frame-to-frame flicker on static frames, ghosting during motion, GPU time.
- Reports are written to the local `goghot/reports/` (not under version control).

```
python goghot/testbench/tools/run.py --godot <godot editor binary> --gi node --tag mytest
```

The comparison images are made from reports with `goghot/testbench/tools/readme_compare.py`.

## Performance

All numbers on an RTX 5070:

- **Test bench, 1080p, tier A**: whole-frame difference between GI on and off is 0.6–2.1 ms (Sponza 2.1 ms).
- **A real mid-size project** (~12k nodes, 4M triangles, 66 skinned characters, level streaming):
  - Goghot GI: 79–88 fps.
  - Godot's built-in SDFGI: 94–103 fps.
  - Scene collection on the main thread ~0.9 ms; the GI render callback ~0.5 ms.

RTX 3060-class GPUs, GPUs without ray tracing (tier B), AMD and Intel are **not tested yet**.

## Known limitations

- **Response time**: for the first frame or two after an object appears or a light turns on, the indirect light lags behind (ghosting ~0.075 in the dynamic scene).
- **Tier B** is darker and blurrier, at 2–3× the cost of tier A.
- **Not supported**: ShaderMaterial hit materials (needs a surface cache), custom sky shaders, refraction.
- **Also**: Forward+ only, single view (no VR multiview).
- More in [`goghot/KNOWN_ISSUES.md`](goghot/KNOWN_ISSUES.md).

## Building

On Windows:

```
pip install scons
scons platform=windows target=editor use_mingw=yes production=yes d3d12=no accesskit=no
cd goghot && scons target=template_debug
```

Build the engine **with MinGW (GCC) and `production=yes`** (for example WinLibs, winget `BrechtSanders.WinLibs.POSIX.UCRT`; point `mingw_prefix=` at it if needed), like the official releases. An MSVC-built engine runs GDScript several times slower (MSVC has no computed goto and no LTO by default). The extension can be built with either.

The extension's `goghot/api/extension_api.json` is dumped from this fork's engine (`godot --headless --dump-extension-api`), so the extension has to be used with this fork's engine.

### Exporting a game

Export with templates built from this fork. The official templates lack the Goghot engine patches, so GI and exposure would not work.

```
scons platform=windows target=template_release use_mingw=yes production=yes d3d12=no accesskit=no
scons platform=windows target=template_debug use_mingw=yes production=yes d3d12=no accesskit=no
cd goghot && scons target=template_release
```

1. Copy the templates from `bin/` to `%APPDATA%\Godot\export_templates\<version>\` (the version is the first part of the editor's `--version`, for example `4.8.rc`) and rename them:
   - `godot.windows.template_release.x86_64.exe` → `windows_release_x86_64.exe`
   - `godot.windows.template_release.x86_64.console.exe` → `windows_release_x86_64_console.exe`
   - the same for the two debug files (`windows_debug_x86_64.exe`, `windows_debug_x86_64_console.exe`)
2. Put `goghot/testbench/addons/goghot/bin/goghot.windows.template_release.x86_64.dll` in the project's `addons/goghot/bin/`. Godot copies it next to the game executable when exporting.

The templates and the editor must be built from the same source (same version), or the editor will not find them.

## Donations

I have a full-time job and work on this project in my spare time. It doesn't need money, and the time I can spend maintaining it is limited, so there are no promises about how fast issues get answered or what is supported.

If you want to help, **please donate to [Godot](https://fund.godotengine.org/)**. And if you would like Godot to have better real-time global illumination, say so in the community ([Godot Proposals](https://github.com/godotengine/godot-proposals), the forum, the contributors chat) and convince the developers to bring better GI into the engine itself. That helps far more people than any fork.

## Credits

- **[Godot Engine](https://godotengine.org)**: this project is a fork of Godot, released under the [MIT license](LICENSE.txt).
  - Godot was originally developed by [Juan Linietsky](https://github.com/reduz) and [Ariel Manzur](https://github.com/punto-), open sourced in 2014, and is maintained by the Godot community and the [Godot Foundation](https://godot.foundation/).
  - Contributors: [AUTHORS.md](AUTHORS.md); third-party licenses: [COPYRIGHT.txt](COPYRIGHT.txt).
- **Methods we built on**:
  - [HDDAGI](https://github.com/godotengine/godot/pull/119869): voxel / HDDA tracing for tier B.
  - NVIDIA SHaRC: spatial hash radiance cache.
  - Unreal Engine's Lumen: the overall final gather architecture.
- **Testing and evaluation**:
  - [Blender Cycles](https://www.blender.org/): reference renders.
  - [NVIDIA FLIP](https://github.com/NVlabs/flip): error metric.
  - Crytek Sponza ([glTF version](https://github.com/KhronosGroup/glTF-Sample-Assets), CRYENGINE Limited License; not redistributed here, fetched with `fetch_assets.py`).
