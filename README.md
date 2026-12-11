# Goghot

**中文** | [English](README.en.md)

**Goghot 是 Godot 的一個分支，目標是做出接近 Unreal Lumen 的全自動即時全域光照（GI）。** 不烘焙：擺好太陽、天空和燈光，按物理單位打光，室內、室外、室內外過渡都正確，場景可以隨時移動、增刪物件、開關燈。這是通用方案，不針對特定遊戲調整，所有場景共用同一套預設參數。

基於 Godot `master`（4.8-beta）。GI 主體都在 GDExtension（[`goghot/`](goghot/)）裡；引擎只改了少量、各自獨立的補丁（見[引擎補丁](#引擎補丁)）。

**名字的由來：** Goghot 是 **Godot** 加上 **梵谷（Van Gogh）** 的諧音。梵谷的畫以光和色彩著稱，而這個專案要做的，正是讓光在場景裡自然地反彈、上色。

**為什麼不向 Godot 官方提交 PR：** 本專案的程式碼主要是在 AI（Claude）協助下寫成的，而 Godot 官方目前不接受 AI 生成的程式碼貢獻。另外，部分引擎補丁是專門為 Goghot 設計的（例如 Environment 裡的 Goghot GI 選項），不是通用的上游功能。所以 Goghot 以獨立分支的形式維護：持續 rebase 到最新的上游，每個引擎補丁各自是獨立的 commit。

## 對比

每組由左到右：不開 GI、Godot 內建 SDFGI、Goghot（A 檔，硬體光追）、Blender Cycles 參考圖（1024 spp）。右上角是和 Cycles 的 [FLIP](https://github.com/NVlabs/flip) 誤差，越低越好。960×540，同一套預設參數，沒有逐場景調參。

**封閉的 Cornell Box**（色彩滲透，不能有天光漏進來）
![Cornell Box](goghot/docs/compare/cornell_box.jpg)

**室內，只有一扇窗**（光從窗戶進來，靠多次反彈照亮整個房間）
![Indoor window](goghot/docs/compare/indoor_window.jpg)

**Sponza 中庭**（Crytek Sponza，貼圖材質，陽光從上方進來）
![Sponza](goghot/docs/compare/sponza.jpg)

**大量自發光物件**（場景裡沒有任何燈，只有自發光材質）
![Emissive](goghot/docs/compare/emissive_many.jpg)

**推門走出室外**（相機從室內走到室外，這是走到室外後的一幀）
![Door transition](goghot/docs/compare/door_transition.jpg)

**室外白天**
![Outdoor day](goghot/docs/compare/outdoor_day.jpg)

**茂密植被**（alpha 測試的葉片，光線可以穿過葉片之間的縫隙）
![Foliage](goghot/docs/compare/foliage.jpg)

**黃昏 + 體積霧**
![Dusk fog](goghot/docs/compare/dusk_fog.jpg)

相機路徑上 3 個參考幀（起點靜止、移動中、終點）的平均 FLIP（[`goghot/testbench`](goghot/testbench/) 產生，RTX 5070）：

| 場景 | 不開 GI | Godot SDFGI | **Goghot A 檔** |
|---|---|---|---|
| cornell_box | 0.739 | 0.633 | **0.054** |
| indoor_window | 0.822 | 0.389 | **0.054** |
| sponza | 0.546 | 0.118 | **0.079** |
| emissive_many | 0.709 | 0.422 | **0.112** |
| door_transition | 0.402 | 0.328 | **0.053** |
| outdoor_day | 0.111 | 0.276 | **0.032** |
| foliage | 0.161 | 0.240 | **0.088** |
| dusk_fog | 0.231 | 0.466 | **0.201** |

dusk_fog 的誤差主要來自 Godot 體積霧本身和 Cycles 的亮度差異：不開 GI 時亮度比就已經是 1.21。測試台共有 17 個場景，也可以跑 B 檔（體素），或和 Godot 的 SSIL、VoxelGI 比較（`--gi` 參數）。

## 使用方式

1. 編譯本分支的引擎，以及 [`goghot/`](goghot/) 裡的擴充（見[編譯](#編譯)）。
2. 把 `goghot/testbench/addons/goghot/` 複製到你的專案。
3. 在 **WorldEnvironment 或相機的 Environment 勾選「Goghot GI」**。這個選項和 SDFGI 並列，畫質可以選低、中、高（預設高）。

這樣就完成了，不需要加節點或設定 Compositor。勾選後，該 view 的 SDFGI 和 VoxelGI 會自動停用，由 Goghot 接手。

也可以改用 `PotatoEaterGI` 節點（名字取自梵谷的《吃馬鈴薯的人》），可以調整更多參數：追蹤器檔位、除錯視圖、直方圖自動曝光等等。詳見 [`goghot/README.md`](goghot/README.md)。

支援的內容：MeshInstance3D（靜態、alpha 測試、蒙皮、blend shape）、MultiMeshInstance3D、CSG、GridMap；BaseMaterial3D 的顏色、貼圖、自發光、alpha scissor 和混合（玻璃）；DirectionalLight3D、OmniLight3D、SpotLight3D、AreaLight3D；Panorama 和 Procedural 天空；物理燈光單位。

## 架構

統一的 Final Gather，加上可以替換的世界追蹤器：

- **螢幕空間探針**：每 16×16 像素一個，在深度或法線突變的地方自適應補點。每個探針發 32 條八面體方向的光線，做重要性採樣，再經過時間和空間濾波。
- **追蹤順序**：先做螢幕追蹤（HZB，使用上一幀的顏色）→ 再交給世界追蹤器 → 都沒打到就用天空（L2 SH）。
- **世界追蹤器**有三個檔位：
  - **A 檔**：硬體光追（Vulkan，BLAS/TLAS）。alpha 植被用 any-hit，蒙皮物件用 Godot 的蒙皮緩衝建 BLAS。
  - **B 檔**：沒有光追的顯卡改用體素（clipmap + DDA）。
  - **C 檔**：只做螢幕空間。
- **世界空間輻射快取**：空間雜湊（SHaRC 的思路），以相機為中心的 clipmap。負責多次反彈、畫面外的自發光和遠距離降噪；體積霧也直接採樣它。
- **反射**：粗糙表面重用探針的結果；光滑表面先做 SSR，失敗再交給世界追蹤器。
- **曝光**：直方圖自動曝光（剔除最高和最低的百分位、中心加權），可選用。
- **場景資料**直接從引擎讀取（補丁 5），只有變動的實例才更新；TLAS 從打包好的緩衝建構，每幀不建立任何物件。

## 與 Lumen、Nanite 的技術對比

Goghot 的 GI 參考 Lumen 的架構，虛擬幾何參考 Nanite，但都按「改動小、收益大」做了取捨。下表是主要的異同；Lumen 和 Nanite 的部分依據 Epic 公開的資料（SIGGRAPH 講座、官方文件）。

### GI：Goghot 與 Lumen

| | Lumen | Goghot |
|---|---|---|
| Final Gather | 螢幕空間探針（約每 16 像素一個，自適應補點），每個探針 8×8 條八面體方向光線，按 BRDF 和上一幀的入射光做重要性採樣 | 同樣的思路：每 16×16 像素一個探針，深度或法線突變處補點；每個探針 32 條光線（可調），重要性採樣 |
| 追蹤順序 | 螢幕追蹤 → 網格距離場 / 全域距離場（軟體），或硬體光追 → 天空 | 螢幕追蹤（HZB）→ 硬體光追（A 檔）或體素 HDDA（B 檔）→ 天空 |
| 沒有光追的顯卡 | 軟體光追：網格距離場 + 全域距離場 | B 檔：體素 clipmap + HDDA；C 檔只做螢幕空間 |
| 命中點的光照 | Surface Cache：每個網格預先擷取幾張「卡片」（材質、直接光、輻射度），光線命中後查卡片；硬體光追也可以選 Hit Lighting，在命中點跑材質和光照 | 每個實例一張低解析度的 albedo / 自發光表；命中點即時算直接光（陰影光線），間接光查輻射快取。ShaderMaterial 只有平均色（材質擷取） |
| 多次反彈 | Surface Cache 上的輻射度迭代，加上世界空間輻射快取 | 世界空間雜湊輻射快取（SHaRC 的思路），以相機為中心的 clipmap |
| 反射 | 粗糙表面重用探針；較光滑的表面單獨追蹤反射光線，命中點同樣查 Surface Cache 或跑 Hit Lighting | 粗糙表面重用探針；光滑表面先 SSR，失敗再交給世界追蹤器 |
| 半透明、體積霧 | 半透明體積（Translucency Volume），體積霧也採樣它 | 半透明和體積霧直接採樣輻射快取（引擎補丁 3）；alpha 混合材質讓 GI 光線按顏色濾光穿過 |
| 小光源、縫隙 | 較新版本有實驗性的 ReSTIR Gather | 可選的探針級 ReSTIR（預設關） |
| 曝光 | 引擎的自動曝光（Eye Adaptation） | 直方圖自動曝光，按絕對亮度模擬人眼適應 |
| 整合方式 | 引擎內建 | GDExtension + 少量各自獨立的引擎補丁；在 Environment 勾選即可 |

- **主要差距**：
  - 沒有 Surface Cache：命中點的材質只有低解析度的表，ShaderMaterial 只有平均色，反射裡複雜材質的細節不如 Lumen。
  - 沒有距離場軟體追蹤：沒有光追的顯卡用 B 檔，比 Lumen 的軟體光追偏暗、偏模糊。
  - 規模：Lumen 在大型開放世界和主機上都經過驗證；Goghot 只在 RTX 5070 和中型場景上測過。
- **較簡單的地方**：硬體光追是預設路徑，命中點即時算直接光，不用維護卡片；場景資料由引擎直接交出（補丁 5），只有變動的實例才更新。

### 虛擬幾何：Goghot 與 Nanite

Goghot 的虛擬幾何是 `modules/cluster_lod` 加上 Forward+ 的幾個引擎補丁，只做了 Nanite 的一部分：

| | Nanite | Goghot |
|---|---|---|
| Cluster 和層級 | 每個 cluster 128 個三角形；cluster 分組，鎖住組的外邊界做簡化，形成 DAG；不同精度拼接沒有裂縫 | 相同：最多 128 個三角形、DAG、鎖住組的外邊界；誤差和包圍球自下而上單調傳遞。開放邊多、零件分散的網格簡化到約 30% 就停 |
| 選精度 | GPU 遍歷 cluster 的 BVH（持久執行緒），按螢幕誤差選切面 | 每個實例 × 表面派發一次 compute，每個執行緒一個 cluster（按父誤差排序，只測可能選中的前綴）；沒有 BVH，每個實例有固定的派發成本，所以較遠時改用 Godot 原有的整體 LOD |
| 剔除 | 視錐 + 兩個 pass 的 HZB 遮擋剔除 | 視錐 + 法線錐（背面）剔除；沒有 HZB 遮擋剔除（深度預 pass 已經讓被擋住的像素不著色）。蒙皮、多視角、會改頂點的材質不剔除 |
| 光柵化 | 大三角形用硬體光柵，小三角形用 compute 軟體光柵（64 位原子操作寫可見性緩衝） | 只有硬體光柵：每個選中的 cluster 一條間接繪製命令，帶計數的多重間接繪製 |
| 著色 | 可見性緩衝 → 按材質分類著色 | 預設是 G-buffer 延遲光照（光照每像素只做一次）；也可以開真正的可見性緩衝（預設關，目前比 G-buffer 路徑慢） |
| 陰影 | Virtual Shadow Maps，按頁快取 | Godot 原有的陰影圖，加上方向光遠級聯快取；每個陰影區域選自己的切面，方向光陰影用更粗的精度 |
| 光追 | 光追用 fallback 網格（較新版本可以直接追 Nanite 幾何） | 光追用 Godot 匯入時生成的 LOD 中、誤差不超過網格尺寸 2% 的最粗一級；計劃改用 DAG 的粗級 |
| 串流 | 按頁串流 cluster，模型大小不受顯存限制 | 不串流，全部常駐顯存 |
| 支援範圍 | 靜態網格、蒙皮（較新版本）、masked 材質、World Position Offset 等 | MeshInstance3D 的網格（匯入時勾選 `cluster_lod/enabled`）；MultiMesh 和粒子走原路徑；只支援 Forward+ |

- **收益**：主要在單個大網格近處和遠處同時可見的時候（地形、建築、高模掃描）。小物體多的場景，Godot 原有的整體 LOD 已經夠用。
- **暫不做**：軟體光柵（小三角形）和串流，桌面遊戲的優先級低。

## 引擎補丁

每一項都是獨立的 commit（前綴 `[engine]`），方便 rebase 上游：

1. **外部間接光注入**：Compositor 效果可以提供間接光，取代 Forward+ 的 ambient 項，StandardMaterial3D 不用改就能用。提供間接光的效果會取代 SDFGI 和 VoxelGI。
2. **蒙皮結果的 GPU 頂點緩衝**：暴露給擴充建 BLAS 用，只交出已經被蒙皮寫入過的緩衝。
3. **體積霧**可以採樣外部的 GI 快取。
4. **修 Vulkan 光追 bug**：TLAS 實例引用 BLAS 時，改用加速結構本身的 device address。
5. **場景實例資料直通**（`RenderingServer.scenario_goghot_feed_poll`），以及打包版的 TLAS 建構（`RenderingDevice.tlas_build_packed`）。
6. **內建自動曝光修正**：NaN、Inf、負值像素當成黑色計算，損壞的曝光歷史會自動恢復。原本只要一個 NaN 像素，整個畫面就會黑屏或白閃。
7. **Environment 的 Goghot GI 選項**：擴充註冊全域的 GI 效果，勾選了的 view 自動套用。

## 測試台

[`goghot/testbench/`](goghot/testbench/) 有 17 個場景：Cornell Box、室內、室外白天、黃昏加霧、推門過渡、茂密植被、大量自發光、玻璃、反射、蒙皮角色群、晝夜循環、動態場景、大型城鎮、Sponza、面光源等等。

- 每個場景都有固定的相機路徑，用命令列渲染出幀序列，和同一場景的 Blender Cycles 參考圖比對。
- 指標包括：FLIP、SSIM、亮度比、靜止畫面相鄰幀的閃爍、運動時的拖影、GPU 時間。
- 報告寫到本機的 `goghot/reports/`（不納入版本控制）。

```
python goghot/testbench/tools/run.py --godot <godot editor binary> --gi node --tag mytest
```

對比圖用 `goghot/testbench/tools/readme_compare.py` 從報告產生。

## 效能

所有數字都在 RTX 5070 上測得：

- **testbench，1080p，A 檔**：整幀開 GI 和關 GI 的差值是 0.6–2.1 ms（Sponza 2.1 ms）。
- **實際的中型專案**（約 1.2 萬個節點、400 萬個三角形、66 個蒙皮角色、關卡串流）：
  - 開 Goghot GI：79–88 FPS。
  - 用 Godot 內建 SDFGI：94–103 FPS。
  - 主執行緒收集場景約 0.9 ms，GI 的 render 回呼約 0.5 ms。

RTX 3060 級的顯卡、沒有光追的顯卡（B 檔）、AMD 和 Intel 都**還沒測過**。

## 已知限制

- **反應速度**：物體出現或開燈後的頭一兩幀，間接光還沒跟上（dynamic 場景的 ghost 約 0.075）。
- **B 檔**偏暗、偏模糊，成本是 A 檔的 2–3 倍。
- **不支援**：ShaderMaterial 的命中點材質（要做 surface cache 才能解決）、自訂天空 shader、折射。
- **其他限制**：只支援 Forward+ 和單一視角（不支援 VR 多視角）。
- 更多細節見 [`goghot/KNOWN_ISSUES.md`](goghot/KNOWN_ISSUES.md)。

## 編譯

在 Windows 上：

```
pip install scons
scons platform=windows target=editor use_mingw=yes production=yes d3d12=no accesskit=no
cd goghot && scons target=template_debug
```

引擎請用 **MinGW（GCC）加 `production=yes`** 編譯（例如 winget 安裝 `BrechtSanders.WinLibs.POSIX.UCRT`，必要時用 `mingw_prefix=` 指定路徑），跟官方發行版一樣。用 MSVC 編的引擎，GDScript 會慢好幾倍（MSVC 沒有 computed goto，預設也不開 LTO）。擴充用 MSVC 或 MinGW 編都可以。

擴充用的 `goghot/api/extension_api.json` 是從本分支的引擎匯出的（`godot --headless --dump-extension-api`），所以擴充要搭配本分支的引擎使用。

### 匯出遊戲

遊戲要用本分支編的匯出模板匯出；官方模板沒有 Goghot 的引擎補丁，GI 和曝光會失效。

```
scons platform=windows target=template_release use_mingw=yes production=yes d3d12=no accesskit=no
scons platform=windows target=template_debug use_mingw=yes production=yes d3d12=no accesskit=no
cd goghot && scons target=template_release
```

1. 把 `bin/` 裡的模板複製到 `%APPDATA%\Godot\export_templates\<版本>\`（版本就是編輯器 `--version` 的前段，例如 `4.8.rc`），並改名：
   - `godot.windows.template_release.x86_64.exe` → `windows_release_x86_64.exe`
   - `godot.windows.template_release.x86_64.console.exe` → `windows_release_x86_64_console.exe`
   - debug 的兩個檔案同理（`windows_debug_x86_64.exe`、`windows_debug_x86_64_console.exe`）
2. 把 `goghot/testbench/addons/goghot/bin/goghot.windows.template_release.x86_64.dll` 放到專案的 `addons/goghot/bin/`。匯出時 Godot 會自動把它複製到遊戲執行檔旁邊。

模板和編輯器必須來自同一次原始碼（同一個版本號），否則編輯器找不到模板。

## 捐贈

我有正職工作，這個專案是業餘時間做的，不缺經費；能投入的維護時間也有限，所以不承諾回應 issue 的速度和支援範圍。

如果你想支持，**請捐贈給 [Godot 官方](https://fund.godotengine.org/)**。如果你也希望 Godot 有更好的即時全域光照，歡迎在社群裡（[Godot Proposals](https://github.com/godotengine/godot-proposals)、論壇、貢獻者聊天室）表達需求，說服官方把更好的 GI 納入引擎本身。這比任何分支都能幫到更多人。

## 致謝

- **[Godot Engine](https://godotengine.org)**：本專案是 Godot 的分支，以 [MIT 授權](LICENSE.txt) 釋出。
  - Godot 最初由 [Juan Linietsky](https://github.com/reduz) 和 [Ariel Manzur](https://github.com/punto-) 開發，2014 年開源，之後由 Godot 社群和 [Godot Foundation](https://godot.foundation/) 維護。
  - 貢獻者名單見 [AUTHORS.md](AUTHORS.md)，第三方元件的授權見 [COPYRIGHT.txt](COPYRIGHT.txt)。
- **方法上的參考**：
  - [HDDAGI](https://github.com/godotengine/godot/pull/119869)：B 檔的體素 / HDDA 追蹤。
  - NVIDIA SHaRC：空間雜湊輻射快取。
  - Unreal Engine 的 Lumen：Final Gather 的整體架構。
- **測試和評估工具**：
  - [Blender Cycles](https://www.blender.org/)：參考圖。
  - [NVIDIA FLIP](https://github.com/NVlabs/flip)：誤差指標。
  - Crytek Sponza（[glTF 版本](https://github.com/KhronosGroup/glTF-Sample-Assets)，CRYENGINE Limited License；不隨本倉庫散佈，用 `fetch_assets.py` 下載）。
