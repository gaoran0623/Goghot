# Goghot — Godot 通用实时 GI 分支

## 目标
在 Godot 里实现接近 Lumen 的全自动实时全局光照：不烘焙，摆好太阳/天空/灯光，
按物理单位打光，室内、室外、室内外过渡都正确。必须是通用方案，不针对某个游戏。

## 范围（2026-11-28 用户取消原范围限制）
- 可以自由修改引擎（GI 之外也可以），目标是逼近 Lumen 的效果；**以 token 性价比最高为前提**：优先做收益大、改动小的事，不做收益不明的大工程。
- 引擎改动仍每项独立 `[engine]` commit，并记入下面的"引擎补丁清单"（便于 rebase 上游），不再需要事先询问。
- 一个问题排查约 30 分钟没有进展 → 停下汇报，不要越挖越深。

## 代码组织
- 仓库：`gaoran0623/Goghot`（fork 自 `godotengine/godot`，remote `upstream`），基于上游 `master`（当前 4.8-rc）。
- RenderingDevice 已有光追 API，直接用，不要自己加：
  `blas_create / blas_build / tlas_create / tlas_build / raytracing_pipeline_create / hit_sbt_create / raytracing_list_*`
  （见 `servers/rendering/rendering_device.h`，已绑定到脚本/GDExtension）。
- **引擎补丁清单**（每项独立 commit，便于 rebase 上游；总量不设上限；2026-11-28 起新增条目无需事先询问）：
  1. scene shader 可读取外部间接光/环境光贴图，替换 ambient 项（StandardMaterial3D 直接可用）
  2. 暴露 mesh 与蒙皮结果的 GPU 顶点缓冲 RID（用于 BLAS）
  3. 体积雾可采样外部 GI 缓存（以相机为中心的 GI 体积，n×n×2n：前半全方向平均入射光，后半上半球平均；`environment_set_volumetric_fog_gi_volume`）
  4. 修 Vulkan 驱动光追 bug：TLAS 实例引用 BLAS 时用加速结构自身的 device address（vkGetAccelerationStructureDeviceAddressKHR），而非其缓冲地址（2026-11-20 用户同意）
  5. GI 场景数据直通：引擎每帧把场景实例数据（变换、mesh、材质、蒙皮缓冲、变动版本号）打包给 GI，TLAS 可直接从打包缓冲构建（取代扩展侧遍历 SceneTree 收集与逐实例对象调用；2026-11-20 用户同意）
  6. 内置自动曝光：亮度缩减时 NaN/Inf/负值像素按黑色计、损坏的历史亮度自动恢复（2026-11-20 用户同意）
  7. Environment 增加 Goghot GI 选项（与 SDFGI 并列，可在 WorldEnvironment / 相机 Environment 勾选）：扩展注册全局 GI 效果，勾选的视图自动套用，无需节点或 Compositor（2026-11-20 用户同意）
  8. 应用图标与启动画面换成 Goghot 图标（`platform/windows/godot*.ico`、`main/app_icon.png`、`main/splash.png`；源图 `goghot/docs/goghot_icon.png`；2026-11-20 / 11-22 用户要求）
  9. CompositorEffect 可在额外阶段被回调（`extra_callback_types`）：直方图曝光在透明物体（Label3D、粒子、玻璃）之前测光、之后套用（2026-11-21 用户同意）
  10. 自定义 `light()` 的材质也加上 SSS 透射光（`scene_forward_lights_inc.glsl`；上游只在内置光照分支加，自定义 light() 写了 SSS_TRANSMITTANCE_DEPTH 却拿不到透射光；不属于 GI，2026-11-25 用户同意）
  11. Skin 绑定与 Skeleton3D 骨骼对不上（"Skin bind #N contains named bind ..." 等三条）从 ERR_PRINT 降为 print_verbose，不再刷屏（`scene/3d/skeleton_3d.cpp`；不属于 GI，2026-11-26 用户要求）
  12. 方向光阴影缓存：远级联不每帧重画（级联 1 隔帧、2/3 每 4 帧轮流；相机/光源移动或换视口时立即重画），各级联只清自己的区域；项目设置 `rendering/lights_and_shadows/directional_shadow/cache_far_cascades`（默认开）（`renderer_scene_cull.cpp`、两个 RD 渲染器；不属于 GI，2026-11-29 用户要求）
  13. 退出时崩溃：脚本语言结束前先让 RenderingDevice 跑完并释放挂起的异步下载回调（常是 GDScript lambda，原来在显示服务器释放时才销毁，GDScript 已结束 → 崩溃；`main/main.cpp`、`rendering_device`；不属于 GI，2026-11-29 用户要求）
  14. Goghot 曝光取代相机自带自动曝光：扩展登记的 GI 效果含曝光时（`RenderingServer.goghot_gi_set_replaces_auto_exposure`），开了 Goghot GI 的视图跳过 CameraAttributes 的自动曝光，其余视图不变（`renderer_scene_render_rd`、两个 RD 渲染器；2026-11-29 用户同意）
  15. 编辑器启动后立即退出（`--headless --import`、无缓存的项目）时崩溃：延迟执行的扩展类文档生成在文档数据释放后才运行，改为数据已释放就跳过（`editor/doc/editor_help.cpp`；上游 bug，不属于 GI，2026-11-30）
  16. 新模块 `modules/cluster_lod`：`MeshClusterLOD` 资源，网格表面的 cluster LOD 层级（虚拟几何步骤 1；2026-12-05）；`apply(mesh)` 交给渲染器（`RenderingServer.mesh_get_surface` / `mesh_add_surface` 的字典也带 `cluster_lod` = [索引, info, bounds]），场景导入选项 `cluster_lod/enabled`、`cluster_lod/min_triangles`（默认关）；所有表面都生成了 cluster LOD 的网格不再挂导入生成的单独阴影网格（深度/阴影 pass 画 cluster，它只占显存；2026-12-12）
  17. Forward+ 画 cluster LOD 切面：`RenderingServer.mesh_surface_set_cluster_lod`；每个实例×表面用 compute（每线程一个 cluster，cluster 按父误差降序、只测可能被选中的前缀）按主相机选切面，每个选中 cluster 写一条间接绘制命令，带计数的 MDI 画；相机 pass 画视锥 + 法线锥剔除后的列表，阴影 pass 画自己的切面（按阴影图集区域缓存，按各自视锥剔除；方向光阴影里误差小于一个阴影纹素的都算够，聚光/点光阴影按到光源的距离换算纹素，切面更粗）；深度/阴影 pass 不画导入生成的单独阴影网格（它没有 cluster，会整个画 LOD 0）；相机在网格空间不动就不重算；SurfaceData 带层级数据，ArrayMesh 存盘/加载保留（dummy、GLES3 也保留）。MultiMesh/粒子走原路径，Mobile/Compatibility 和不支持补丁 18 的设备不画（虚拟几何步骤 2；2026-12-05）
  18. RenderingDevice 带计数缓冲的索引间接绘制 `draw_list_draw_indexed_indirect_count`（渲染图记录；Vulkan 开 VK_KHR_draw_indirect_count，`SUPPORTS_DRAW_INDIRECT_COUNT`，不暴露给脚本；2026-12-05）
  19. cluster LOD 表面延迟光照：只用标准光照模型的不透明 cluster LOD 表面在深度预 pass 后用材质自己的 shader 写 G-buffer（`MODE_VB_GBUFFER`），分类 pass 把实例号写进材质深度，不透明 pass 后每实例一个全屏三角形（EQUAL 深度测试 + 屏幕包围矩形裁剪）跑材质颜色 pass 的 `MODE_VB_LIGHTING` 变体做光照；项目设置 `rendering/mesh_lod/cluster_lod/deferred_lighting`（默认开）；MSAA、多视图、VoxelGI、单独运动矢量 pass、调试绘制、反射探针走原路径（虚拟几何步骤 3 第 1 轮；2026-12-05）
  20. cluster LOD 可见性缓冲：项目设置 `rendering/mesh_lod/cluster_lod/visibility_buffer`（默认关）；开了以后，延迟光照表面只光栅深度 + 实例/三角形 ID（RG32UI；cluster 绘制的 first_instance 带三角形基址），法线粗糙度缓冲写插值顶点法线 + 上一帧重投影的粗糙度，光照 pass 按 2×2 块内的不同三角形从存储缓冲取顶点、跑材质 vertex()/fragment()，光照只做一次；cluster LOD 表面的顶点/属性/索引缓冲带存储用途 + 顶点格式 UBO；顶点代码用到仅顶点阶段的全局量、自定义属性、discard、非局部顶点空间的材质走原路径（虚拟几何步骤 3 第 2 轮；2026-12-05）
  21. 渲染图：缓冲从一种读用途换到另一种读用途时，屏障源访问不带读位（原来带顶点属性读等位而源阶段没有对应阶段，Vulkan 验证报错；上游问题，2026-12-05）
  22. cluster LOD 按页流式加载（`mesh_storage_cluster_stream.cpp`、`cluster_lod_cut.glsl`、Forward+）：≥4 MB 的静态 cluster LOD 表面加载时把 DAG 组打包成页（每页自带顶点，≤3072 顶点 / 4096 三角形），表面的顶点/属性/cluster 索引缓冲换成页池；根和最粗约 1/64 常驻；选切面时 cluster 所在页未驻留就跳过、更细的组未驻留就继续画自己并请求那一页；请求异步读回，从粗到细装入（每帧上限），池在全局预算内倍增，满了淘汰最久没用且无已驻留子页的页；约 10 秒没画的表面收回到常驻页；表面的 Godot LOD 换成常驻页内的切面（最细一级 + 误差逐级加倍的更粗级），远处实例直接画它、不跑切面 compute；实例的切面缓冲用到时才建、约 2 秒没用就释放；运行时设置的表面按页留在内存（导入的表面在磁盘，见补丁 23），`mesh_get_surface` 按页重建原数据；只在 Forward+ 流；被 MultiMesh / 粒子用到的网格改回整块常驻（它们不画 cluster）；项目设置 `rendering/mesh_lod/cluster_lod/streaming`（默认开）、`streaming_budget_mb`（默认 1024）（虚拟几何流式 S1；2026-12-12）
  23. cluster LOD 磁盘按页读取（`servers/rendering/cluster_lod_pages.*`、`modules/cluster_lod`、ArrayMesh、各渲染器 mesh storage）：导入时 ≥4 MB 可流的 cluster LOD 表面写页文件 `.godot/imported/cluster_pages/<md5>.clpages`，ArrayMesh 只存元数据 + 对页文件的外部资源引用（`ClusterLODPageFile`），导出插件一并打包；Forward+ 流式时只同步读常驻页，其余页由 IO 线程按需读，内存里不留整块数据；Mobile/Compatibility、`mesh_get_surface`、MultiMesh/粒子用到时从页文件重建整块数据（虚拟几何流式 S2；2026-12-12）
  24. 透明物体的间接光：开了外部 GI 时，屏幕 GI 缓冲是透明表面身后不透明表面的 GI，扩展在 ambient 缓冲的 alpha 里存 2 + 那个表面的视深（不透明 pass 取 min(alpha, 1)）；身后表面离得近（< 0.3 m，1.5 m 渐变）直接用它的 GI，离得远按自身位置从补丁 3 的 GI 体积取（按世界法线高度在上半球/下半球间混合；体积格子粗，室内单用它会偏亮），天空反射按体积亮度/天空环境光比例压暗；体积贴图只绑进透明 pass 的 uniform set（扩展每帧写它，绑进所有 pass 会让渲染图围绕这次写入排序，各 pass 无法重叠）（`render_forward_clustered.cpp`、`scene_forward_clustered*.glsl`；2026-12-14）
  25. 深度预 pass 写运动矢量：在不透明 pass 之前运行、需要运动矢量的 CompositorEffect（Goghot GI 的时间重投影要知道物体自身的运动）存在时，单视图、无 MSAA 的"深度 + 法线粗糙度"预 pass 用带运动矢量的 shader 变体同时写 velocity 缓冲（预 pass 没画的像素是 (-1, -1)，不透明 pass 照常重写）（`render_forward_clustered.cpp`、`scene_shader_forward_clustered.*`、`scene_forward_clustered.glsl`；2026-12-14）
- **主体全部放在 GDExtension**（仓库根目录 `goghot/`）：探针、追踪、缓存、降噪、曝光。
- 编辑器工具是 GDScript 插件 `goghot/plugin/`（装到项目的 `addons/goghot/`，和 GDExtension 同目录）：检查器里"Bake Impostor"按钮一键烘焙八面体 impostor（远景植被 LOD，不属于 GI；2026-11-28 用户要求）；模型导入面板勾 goghot/impostor 即导入时自动烘焙（模型旁的 `<模型>_impostor/` 文件夹是开关，编辑器启动时补导入）；卡片为轮廓条带（2026-11-29）
- commit 前缀：引擎补丁用 `[engine]`，扩展用 `[goghot]`，二者不混在同一个 commit。
- 不向上游提交 PR（Godot 不接受 AI 生成代码）。

## 构建与调试（Windows）
- 引擎：`scons platform=windows target=editor dev_build=yes compiledb=yes`（scons 不在 PATH 上，需先 `pip install scons`）
- 量性能 / 给用户用的引擎：MinGW 发行版 `scons platform=windows target=editor use_mingw=yes production=yes mingw_prefix=<WinLibs mingw64> d3d12=no accesskit=no`（WinLibs GCC，winget `BrechtSanders.WinLibs.POSIX.UCRT`）。MSVC 版的 GDScript 慢约 3.6 倍(没有 computed goto、没有 LTO)，性能数字不能用 MSVC 版量。2026-11-20
- 调试 GPU：`--rendering-driver vulkan --gpu-validation`（系统卡死时加 `--gpu-abort`）
- 测试台出帧：`--fixed-fps 60 --write-movie <out.png>`，配合固定相机路径脚本
- GPU 崩溃（DEVICE_LOST 等）先开 validation layer 再排查，不要盲改。

## 架构
统一 Final Gather + 可替换追踪器：
- 时间累积：按相机重投影；运动矢量（引擎补丁 25）与相机重投影差一个像素以上的像素（移动的角色、物体）改按运动矢量取历史，按当前深度/法线校验，最多保留 8 帧（2026-12-14）
- Screen Space Probes：默认 16×16 像素间距（`probe_spacing` 可配置；原规格 32，2026-11-19 按第 3 阶段数据改为 16）+ 深度/法线突变处自适应补点；每探针 16–32 条八面体方向光线，重要性采样；可分帧更新
- 追踪顺序：屏幕追踪(HZB, 上一帧颜色) → 世界追踪器 → 天空
- 世界追踪器档位：
  - A：硬件光追（Vulkan，BLAS/TLAS，any-hit 支持 alpha 植被，蒙皮用 compute 预蒙皮）；≥256 三角形的 alpha 裁剪表面（树叶、草）按每个三角形的贴图覆盖率随机保留、当不透明追踪，不跑 any-hit（植被场景世界追踪 −1.1~2.8 ms，2026-11-29）；光追用 fallback：有 cluster LOD 的不变形表面取同样误差的 DAG 切面（只留用到的顶点）；其余取 Godot 导入时生成的 LOD 中误差 ≤ 网格尺寸 2% 的最粗一级（同一套顶点，画面不受影响；植被场景实测收益在噪声内，作高模资产的保底，2026-11-29）
  - B：无 RT 显卡时用体素/HDDA 追踪（参考 HDDAGI, godotengine/godot#119869）
  - C：低端回退 SSIL + SSAO + 稀疏探针
- 探针级 ReSTIR（可选，A 档，默认关）：每个屏幕探针存 reservoir，时间/空间重用找到过的亮光路（小窗、缝隙、小发光体）；设计见 `goghot/docs/restir_gi_design.md`，分步实施、逐步验收（2026-11-28 用户同意，先做步骤 0–1）
- 世界空间辐射缓存：空间哈希缓存（SHaRC 思路），camera-centered clipmap；负责多次反弹、屏幕外自发光、远距离降噪
- GI 体积（仿 Lumen Translucency Lighting Volume）：以相机为中心、32³、半边长 = 体积雾长度（无雾时 `gi_volume_extent` 32 m），每格一半光线朝上一半朝下，存全方向和上半球平均入射光；体积雾和透明物体（补丁 24）采样它（2026-12-14）
- 命中材质：自动从材质贴图生成低分辨率 albedo/emissive 表，按实例索引；读不出 albedo 的 ShaderMaterial 用"材质采集"：引擎自己的无光照渲染把材质拍一次取平均色（2026-11-28）；读屏幕纹理的 shader（水、折射玻璃）对 GI 光线大部分透明；半透明（alpha 混合）材质 GI 光线和阴影光线都穿过、按颜色滤光（透明部分原样通过、有色部分乘 albedo），彩色玻璃给室内投彩色间接光（2026-11-30）
- 地形：Terrain3D（插件，自己走 RenderingServer 画）由 GI 直接读高度数据，每个区域生成一块 1 m 网格 + 烘焙底色贴图；光线不命中其背面（远处 LOD 画的地面比数据低，探针会在 GI 地形下面）（2026-11-28）
- 反射：粗糙复用探针；光滑 SSR → 追踪回退
- 曝光：物理灯光单位默认开启；直方图自动曝光（剔除高低百分位 + 中心加权）+ 可选曝光区域；按绝对亮度（cd/m²，由相机曝光归一化换算）模拟人眼：Krawczyk 2005 适应曲线，100 cd/m² 以上不变、3 cd/m² 约暗 1 EV、1 cd/m² 约 1.7 EV、最多约 4 EV；烛光级（0.5→0.02 cd/m²）渐入明暗对照（按亮部 93–99.5% 分位测光）；Environment GI 下由项目设置 `goghot/exposure/enabled` 开启（相机自带自动曝光自动让位，引擎补丁 14），参数在项目设置 Goghot/Exposure（2026-11-29）；局部曝光（仿 UE Local Exposure）：全局曝光后按亮度双边网格（32 px 块 × 1 EV 层）+ 宽模糊取每像素的局部基础亮度，以中灰为中心压缩其对比度（亮部 0.8、暗部 0.5，宽模糊占 0.3；暗部比 UE 默认 0.8 提得更多），细节不变；逆光、带窗户的室内暗部更亮、亮部不过曝（2026-12-13）；同 UE：每个视口各自适应（状态按渲染缓冲分开），编辑器视口只在变化时重绘、曝光一步到位，编辑器里按实际渲染的编辑器相机取相机参数（WorldEnvironment 的），不取场景里标为 current 的相机

## 阶段（历史规划，作参考；2026-11-28 起不再限制顺序，按性价比选做）
0. 构建 + 跑通光追 demo + **测试台**（先于一切功能）
1. 引擎补丁 1（ambient 注入）+ 直方图曝光
2. 屏幕探针 + 屏幕追踪 + 时间/空间滤波
3. A 档硬件光追追踪器 + 哈希辐射缓存
4. 反射、植被 any-hit、蒙皮、体积雾
5. B 档体素追踪器、C 档回退
6. 易用性：一个节点启用、画质预设、编辑器预览、per-object 排除 GI、调试视图
7. 实用化（1.0，2026-11-19 定）：
   - 内容覆盖：SpotLight3D、AreaLight3D、MultiMeshInstance3D、CSG、GridMap、自发光贴图、Panorama 天空、物理灯光单位
   - 测试台补齐：玻璃/半透明、聚光灯 + MultiMesh 植被、动态场景（刚体移动/开关灯/增删物体）、大场景；运动拖影指标；30 分钟长跑显存不增长
   - 验收：所有场景 lum_ratio 在 0.85–1.15；A 档每个场景不输最好的原生 Godot GI；flicker_px < 0.5%；编辑器预览目视确认
   - 硬件：RTX 3060 级 1080p A 档 ≤ 4 ms、B 档在无 RT 显卡实测（需人工提供硬件，未测如实写）
   - 已知限制（不做）：ShaderMaterial 命中材质的逐像素颜色（现在只有平均色，逐像素需 surface cache 材质卡）、自定义天空 shader（需新引擎补丁）
8. 虚拟几何（类 Nanite；2026-12-05 加入计划；工程量大，按步骤做、每步单独验收，每步都要能单独带来收益）：
   - 已有基础：光追 fallback LOD（"画面用高模、光追用低模"）、方向光阴影缓存（补丁 12）
   - 步骤 1（已完成，引擎补丁 16）：`MeshClusterLOD.build` 生成 cluster（≤128 三角形）+ 层级 DAG：按组锁外边界做简化，不同精度拼接无裂缝；误差和包围球自下而上单调传递；`get_cut` 按视点选层。已知不足：开放边多、零件分散的网格简化到约 30% 就停（边界不动）。导入时生成放到步骤 2，和渲染一起定存储格式
   - 步骤 2：GPU 按块剔除（视锥、法线锥背面、上一帧 HZB 遮挡）+ 按屏幕误差选精度，间接绘制（引擎补丁，Forward+）
     - 2a（已完成，引擎补丁 17）：GPU 选切面 + 间接绘制 + 存盘 + 导入选项。收益在单个大网格近处远处同时可见时；小物体多的场景 Godot 整体 LOD 已足够
     - 2b（已完成，引擎补丁 17）：同一次 compute 另写一份剔除后的列表（视锥 4 个侧面 + 法线锥背面），相机 pass（深度预 pass、不透明、运动矢量、透明）画它；蒙皮、多视图、改顶点的材质不剔除，非背面剔除的材质不做法线锥
     - 2c（已完成，引擎补丁 17、18）：改为每 cluster 一条间接绘制（不再复制索引，每份列表 20 字节/cluster）；阴影 pass 按自己的视锥剔除。同时有 Godot LOD 的表面，相对距离不大时（相机在包围盒直径 2 倍以外）改画 Godot LOD（每实例每 pass 的派发有固定开销，小物体用整体 LOD 更省）
     - HZB 遮挡剔除：暂不做。深度预 pass 已让被挡像素不着色，只省顶点；单 pass 用上一帧 HZB 会在露出处缺一帧几何，要 Nanite 式两 pass 才干净，改动大
     - 所有实例的切面合并成一次派发：不做。实测 24 个实例相机每帧移动（每个切面每帧重算）时 CPU 不变、GPU 只多约 0.06 ms（2026-12-12）
   - 步骤 3：可见性缓冲 + 按材质着色（设计见 `goghot/docs/visibility_buffer_design.md`）
     - 第 1 轮（已完成，引擎补丁 19）：G-buffer 延迟光照，光照每像素只做一次（材质仍按 2×2 块重复）。小三角形多、灯光/特效多时近处约快 10–20%；光照便宜时有约 0.02 ms 固定开销
     - 第 2 轮（已完成，引擎补丁 20，默认关）：真可见性缓冲（只光栅 ID，光照 pass 取顶点、块内按三角形循环跑材质）。画面和 Forward+ 一致；比第 1 轮慢（光照 pass 里每像素取三角形 + 解码，光照 shader 寄存器多、藏不住读取延迟），省 G-buffer 显存。留作软件光栅的基础
   - 步骤 4：GI 光追直接用 DAG 的粗级做 BLAS（已完成：不变形的 cluster LOD 表面取误差 ≤ 网格尺寸 2% 的 DAG 切面，只留用到的顶点；`RenderingServer.mesh_get_surface` 的字典带 `cluster_lod`；4 个扫描模型 GI 显存 350→68 MB，画面不变，2026-12-12）；阴影用更粗的级（方向光阴影按阴影纹素，聚光/点光阴影按到光源的距离换算的纹素，补丁 17；2026-12-12）
   - 流式加载（设计见 `goghot/docs/geometry_streaming_design.md`）：S1 显存按页加载（引擎补丁 22）；S2 磁盘按页读取，导入时写页文件，内存里只留常驻页（引擎补丁 23）（2026-12-12）
   - 暂不做：软件光栅（小三角形）
   - 参考：UE5 Nanite（SIGGRAPH 2021 "A Deep Dive into Nanite"）、meshoptimizer 的 clusterlod 示例、ericflo/webgpu-virtual-mesh（WebGPU 实现：cluster DAG、法线锥剔除、HZB、可见性缓冲；许可证未确认，只参考思路）

## 测试台（阶段验收或用户提出问题时跑全套；平时改动只做必要的单场景检查，2026-11-19 用户要求）
- 场景：Cornell Box、室内、室外白天、室外黄昏+雾、室内→室外推门过渡、茂密植被、大量自发光、玻璃、蒙皮角色群、昼夜循环
- 每个场景固定相机路径；命令行渲染帧序列
- 参考图：Blender Cycles 渲染同一场景
- 指标：FLIP/SSIM vs 参考；静止画面相邻帧差（闪烁）；运动时拖影；GPU 时间戳（GI 总耗时）
- 每个场景 × 已实现的档位出报告，存 `goghot/reports/`
- **同一套默认参数必须在所有场景成立，禁止逐场景调参**
- 测试台没跑过的场景不要声称"已通过"，如实写未测。

## 验收（初版目标，可调）
- 1080p，RTX 3060 级，A 档 GI 总耗时 ≤ 4 ms
- 静止画面无可见闪烁；室内无天光漏光
- FLIP 指标逐阶段下降并记录

## 工作规则
- 每个阶段结束写简短总结 + 截图到 `goghot/reports/`，**等人工验收再进下一阶段**
- 设计取舍不确定时，给出推荐方案和理由再问，不要罗列一堆选项
