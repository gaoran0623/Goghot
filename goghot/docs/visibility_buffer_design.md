# 虚拟几何步骤 3：可见性缓冲 + 按材质着色（设计）

2026-12-05。状态：第 1 轮已完成（引擎补丁 19，默认开）；第 2 轮已完成（引擎补丁 20，默认关）。

## 1. 要解决什么

cluster LOD 把误差压到约 1 像素，屏幕上的三角形会很小。GPU 按 2×2 像素块着色，一个块碰到几个三角形就要着色几次：三角形平均 3 px 时每个像素约着色 4.7 次，0.8 px 时约 9.7 次。Forward+ 的深度预 pass 只能去掉被挡住的像素，去不掉这部分重复着色。

着色分两部分：材质（采样贴图，算出 albedo/法线/粗糙度…）和光照（簇灯光循环、阴影、GI、雾、反射）。光照通常是大头。

## 2. 分两轮

### 第 1 轮：延迟光照（G-buffer）

cluster LOD 表面（导入时开了 cluster LOD 的高模）改走延迟路径：

1. **G-buffer 光栅**（深度预 pass 之后）：用材质自己的 shader（新变体 `MODE_VB_GBUFFER`），写
   - Godot 原有的 normal_roughness 缓冲（SSAO/SSR/GI 照常读）
   - albedo + ao（RGBA8）、metallic/specular/ao_light_affect（RGBA8）、emission（RGBA16F）、法线 + 几何法线（八面体编码，RGBA16 UNORM）
   - 实例号 + 1（R16 UINT，分桶用）

   材质仍按 2×2 块重复执行（便宜部分），光照只做一次。
2. **分类**：全屏 pass 把实例号写进一张 D16 "材质深度"（0 = 不是延迟像素）。
3. **按材质光照**（不透明 pass 之后）：每个延迟实例画一个全屏三角形，深度 = 实例号/65535，深度测试 EQUAL，硬件提前剔除别的像素。shader 是材质自己的颜色 pass 变体加 `MODE_VB_LIGHTING`：跳过材质代码，从 G-buffer 读出表面参数，后面的光照代码原样执行（灯光、阴影、GI 注入、雾、贴花都走原代码）。位置从深度重建；运动矢量按"刚体：当前变换的逆 → 上一帧变换"重建。

资格（不满足的照常走 Forward+）：
- 表面：cluster LOD 生效、非 MultiMesh/粒子、无蒙皮/混合形状
- 材质：不透明（无混合 alpha、不读屏幕/深度/法线贴图）、无自定义 `light()`、不写 VERTEX/POSITION，不用 rim、clearcoat、anisotropy、backlight、SSS/透射、bent normal、LIGHT_VERTEX、自定义 FOG/RADIANCE/IRRADIANCE、shadow_to_opacity、unshaded、vertex_lighting、PREMUL_ALPHA、DEPTH
- 帧：有深度预 pass、无 MSAA、单视图、非反射探针、不用 VoxelGI、不用单独运动矢量 pass（FSR2 等超分）、无调试绘制

### 第 2 轮：可见性缓冲

光栅只写 64 位 ID（实例 + cluster 内三角形），材质也改到着色 pass 里按像素执行：
- 每个像素取三角形 3 个顶点（顶点缓冲按存储缓冲读，解码 Godot 的压缩格式），跑材质的 vertex() 代码，按重心坐标插值。
- 贴图导数：2×2 块里的 4 个像素可能属于不同三角形。块内按"不同三角形"循环，每次 4 个像素都用当轮三角形外推自己的位置，硬件导数就是正确的；循环里只跑材质代码，光照在循环外只做一次。块内三角形数 = 原来的重复着色次数，所以材质成本和现在一样，光照降到 1 次——和第 1 轮相同，但省掉 G-buffer 带宽，也为软件光栅化铺路（compute 光栅化只能写 ID）。
- 第 1 轮的分类、按材质光照、资格判断全部复用。

实现与第 1 轮设计的不同和补充：
- ID：cluster 绘制的 first_instance = 首索引/3，片元里三角形号 = 它 + gl_PrimitiveID；推常量做标记，顶点 shader 不把它加进实例号。
- GI、SSAO、SSR 在不透明 pass 之前读 normal_roughness：不把 GI 解算搬进光照 pass，而是 ID pass 后每实例一个全屏 pass 写插值顶点法线（没有法线贴图）+ 上一帧重投影的粗糙度（光照 pass 把粗糙度写进历史图；没见过的像素取 0.5）。几何法线对 GI 影响很小（GI 本身是低频的）。
- 取顶点：cluster LOD 表面的顶点/属性/索引缓冲带存储用途（运行时 apply 的非蒙皮表面经回读重建），每表面一个顶点格式 UBO（压缩标志、步长、偏移）；shader 解码 Godot 的位置/八面体法线切线/轴角切线/颜色/UV 格式。
- 资格比第 1 轮多：无 discard，顶点阶段的全局量都在片元阶段（贴图 uniform 两边都有），不用 CUSTOM0–3、skip_vertex_transform、world_vertex_coords；不满足的材质这几个变体编译时去掉顶点代码，帧里走原路径。
- 光照变体里关掉 alpha 裁剪/哈希 discard 和贴图流送反馈（第 1 轮也关）。

取舍：光照 pass 里每像素取三角形并解码，再加上读 2×2 块的 ID、材质和光照两次调用、写粗糙度历史，GPU 时间比第 1 轮多，只省 G-buffer 显存。所以默认关，作为软件光栅的基础保留。

## 3. 引擎改动

- `scene_forward_clustered.glsl`：`MODE_VB_GBUFFER`、`MODE_VB_LIGHTING` 两个变体
- `scene_shader_forward_clustered`：新变体组（用到时才编译）、管线版本、资格标志
- `render_forward_clustered`：`RENDER_LIST_VB`、G-buffer pass、分类、按材质光照
- 新 shader `vb_classify.glsl`
