# Calli3D —— 书法图片转 3D 浮雕字迹

一个纯 C++ 的 UE 运行时插件：读一张书法/手写/拓片图片，自动提取笔迹、分出一个个字，
再给每个字生成一块带厚度、带笔锋圆润感的浮雕网格；同时把原图垫在字后面。
文字与 3D 化分两步走：先「把图片上的字藏起来」，再把字块 3D 化、让正文飞到纸的四边。

- 引擎：UE 5.6.1（见第 11 节 API 假设）
- 平台：Win64 / Android（Quest 3 Vulkan 实测环境）
- 无蓝图依赖、无内容依赖：网格与材质参数全部由 C++ 驱动

---

## 1. 功能一览

### 能做

| 能力 | 说明 |
| --- | --- |
| 任意图片读入 | PNG / JPG，运行时从磁盘文件解码（不是 `UTexture2D` 资产） |
| 极性自动判定 | 「暗字亮底」（白纸黑字）和「亮字暗底」（碑帖拓片）都支持，双极性各跑一遍按质量评分竞速 |
| 笔迹提取 | 双尺度背景估计 + Sauvola 局部阈值 + 闭运算 + 中值 + 开重建 + 连通域面积过滤 |
| 淡墨/枯笔/飞白保留 | 二值遮罩之外再做一层连续「墨迹密度场」，几何按低阈值等值线取形 |
| 自动分字 | 连通域聚类（主方案）+ XY-cut（兜底），支持横排/竖排，小笔画并回邻近字块 |
| 单字浮雕网格 | Marching Squares 取轮廓 + 每笔圆弧剖面 + 整字低频穹顶 + 密度驱动厚度 |
| 面数预算 | 每字预算 / 整幅总预算，超了自动加大网格步长 |
| 原图垫背 | 字块背后显示原图，位置与字块严格对齐，缩放同步 |
| 字块贴原图 | UV 重映射到源图坐标，把原图的浓淡/飞白画到浮雕表面 |
| 图片文字隐藏/恢复 | 按「最左列 / 中间列 / 最右列」三段分别淡入淡出图片上的墨迹（材质遮罩，不动几何） |
| 遮挡面片 | 中间列每个字生成一块**统一尺寸、互不重叠**的可见面片（材质可配），带 QueryOnly 碰撞；两端不盖 |
| 边缘散开 | 正文列从原位沿弧线错峰飞到纸的四边随机落点，带翻滚与回弹，落点防重叠 |
| 标题弹出 | 最右列 3D 字块建好即隐藏，需要时缩放弹出显示 |
| 自动摆放 | BeginPlay 时按玩家相机朝向摆到正前方 |
| 后台重建 | 读图/提取/网格全部在后台线程，游戏线程只建组件，不卡主线程 |

### 不能做

- 不做 OCR、不认识字，只按连通域/排版切块
- 不做动画骨骼、不做物理；碰撞只到 QueryOnly（射线/手柄可选中，不参与物理模拟）
- 不能直接把结果导出为 StaticMesh 资产（网格是运行时 `UProceduralMeshComponent`）
- 不做 AI 推理（早期版本的 NNE 分支已删除）

---

## 2. 目录结构与文件职责

```
Plugins/Calli3D/
├─ Calli3D.uplugin                 模块声明（Runtime / Default / CanContainContent）
├─ README.md                       本文件
└─ Source/Calli3D/
   ├─ Calli3D.Build.cs             依赖：Core / CoreUObject / Engine
   │                              私有：ProceduralMeshComponent / ImageWrapper
   ├─ Public/
   │  ├─ Calli3DModule.h           空模块（无启动逻辑）
   │  ├─ Calli3DTypes.h            所有 POD 数据结构与参数（提取参数、结果、字块 box）
   │  ├─ Calli3DExtractor.h        静态类：读图 + 笔迹提取 + 分字 + 单字密度切片
   │  ├─ Calli3DMeshBuilder.h      静态类：单字密度场 -> 三角网格（参数 + 网格数据）
   │  ├─ CalliGlyphComponent.h     单字网格组件（ProceduralMeshComponent 子类）
   │  ├─ CalliArtworkAsset.h       数据资产：图片路径 + 正文列数/每列字数 + 作品信息
   │  └─ CalliCalligraphyActor.h   总控 Actor（所有可调参数都在这里）
   └─ Private/
      ├─ Calli3DExtractor.cpp     提取实现（约 2100 行）
      ├─ Calli3DMeshBuilder.cpp   网格实现
      ├─ Calli3DImageMath.h       共用图像数学：双线性采样、精确欧氏距离变换（EDT）
      ├─ CalliCalligraphyActor.cpp 总控实现：路径解析、后台任务、分列、面片、飞行与文字淡出
      └─ CalliGlyphComponent.cpp  组件的构造设置
```

工程侧还依赖以下**插件目录之外**的资产（见第 6 节）：

```
Content/Calli3D/Materials/M_CalliInk.uasset          字块水墨材质（默认）
Content/Calli3D/Materials/M_CalliImagePlane.uasset   原图平面材质（无光照 + 文字遮罩 + Dissolve）
Content/Calli3D/Materials/M_CalliGlyphInk.uasset     字块贴源图材质
Content/Calli3D/Images/*.jpg|png                     源图片（示例图 + 你自己的图）
```

---

## 3. 运行链路

### 3.1 总览

```
ACalliCalligraphyActor::Rebuild()
        │  游戏线程：拷参数、解析路径、启动异步任务
        ▼
[后台线程] FCalliExtractor::LoadGrayImage   → 灰度图 + 彩色图
           FCalliExtractor::Extract         → 遮罩 / 密度场 / 字块列表 / 诊断串
           逐字 FCalliExtractor::ExtractGlyphDensity → 单字密度场
           逐字 FCalliMeshBuilder::Build    → 顶点/三角/法线/UV
        │  AsyncTask 回游戏线程
        ▼
[游戏线程] ApplyBuildResult  校验代数 → ClearGlyphs
           ├─ BuildColumns           直接用提取阶段给出的列号（墨量投影列带）聚列，右→左
           │                         （列号缺失时才退回按 bbox 重叠聚类）
           ├─ BuildTextMaskTexture   生成 R/G/B = 左/中/右 的区域遮罩贴图
           ├─ CreateImagePlaneAndTextures  建原图平面 + 源图纹理 + 材质实例（不建 3D 字块）
           └─ ApplyTextFadeParameters  刷新已记下的隐藏进度
[Tick]   UpdateTextFade    只改材质标量 HideLeft/HideMiddle/HideRight
         UpdateFlights     逐帧推进字块的贝塞尔飞行 / 翻滚 / 回弹；全部落定后做落点重叠检查
         UpdateReturns     逐帧推进「回位」动画（弧线 + 缩放回弹 + 转正），和 Flights 互相独立
         UpdateTitleReveal 推进标题列的缩放弹出
```

蓝图时序（全部是 `CallInEditor` + `BlueprintCallable`）：

```
BeginPlay → Rebuild（自动，后台）
        → HideImageText()        图片上的字全部淡出（空白纸）
        → CoverInk()             中间列每字生成一块面片
        → ActivateGlyphs()       3D 化：最右列隐藏 / 最左列原地 / 中间列飞向四边
        → ShowTitleGlyphs()      需要时弹出最右列的 3D 字
        → RestoreImageText(区域) 想恢复哪段原图文字就调哪段，3D 字块不受影响
```

### 3.2 读图（`LoadGrayImage`）

1. `FFileHelper::LoadFileToArray` 读磁盘文件；
2. `ImageWrapper` 自动识别格式，解成 BGRA8；
3. 亮度：`0.114*B + 0.587*G + 0.299*R`；
4. 缩放：`MaxSidePixels > 0` 按长边缩；`= 0` 不缩，但总像素超 1600 万时按面积兜底缩一次；
5. 彩色副产物与灰度图共用同一缩放参数，尺寸和像素坐标严格一致（供原图平面与字块贴图）。
6. 纸上的格线/分割线（朱丝栏、田字格）不在本 Actor 里处理 —— 属于「MR 扫描识别」那条独立链路，
   见 `Docs/MR字迹识别方案.md` 与独立 Actor `ACalliScanActor`（`CalliScanActor.h/.cpp`）。
   本 Actor 的读图/提取/分字/网格逻辑完全不受它影响。

### 3.3 笔迹提取（`Extract`）

尺度参照只有一个：**粗估笔画宽 w**（与极性无关，用距离变换中位数估）。

1. 由 w 推核大小（`bAutoKernelSize=true`）：
   - 灰度闭运算核 ≈ `1.5 * w`（取最近奇数）
   - Sauvola 窗口 ≈ `8 * w`（取最近奇数，且不超过图短边一半）
2. 对「不反色 / 反色」两种极性各跑一遍：
   - 双尺度背景估计：小核灰度闭运算 + 高斯模糊（σ = clamp(min(W,H)/50, 8, 30)）
   - 归一化：`Norm = Work / Bg * 170`（纸面恒为 170）
   - Sauvola 阈值：`T = Mean * (1 + k * (Std/128 - 1))`，`Norm < T` 判为墨
   - 3×3 中值 → 开重建（半径 1）→ 连通域面积过滤
   - 统计前景占比 / 大块数 / 平均 bbox 长边 / 对比强度，算一个启发式评分
3. 取评分高的极性；用最终遮罩的 EDT 再量一次笔画宽（比粗估准，浮雕厚度直接依赖它）；
4. 构建连续密度场（`BuildDensityField`）：
   - 背景核 = `DensityBgKernelRatio * w`（默认 8w，必须比最粗笔画宽，否则浓墨会被当成背景）
   - `Depth = 170 - 遮罩内 Norm 的 P10`（本图实测的实墨深度）
   - `Density = clamp((170 - Norm) / Depth, 0, 1)`
   - 遮罩外还留一圈「淡墨容差区」：`密度 >= WeakDensityFloor` 且 `离确认墨迹 <= DensitySpillRatio * w` 的像素也算笔迹
5. 分字：
   - 连通域按垂直重叠聚行 → 行内按水平重叠合并 → 偏旁归并（`bUseConnectedCluster`）
   - 无结果时退回递归 XY-cut
   - `CleanGlyphs`：按「中位字高 / 中位面积 / 笔画宽²」过滤小块；被滤掉但确实是实心墨的小点，并进邻近字块
   - `DedupGlyphs`：按面积从大到小保留，某块「未被更大框覆盖的独有墨量」低于阈值即判重复
   - `MergeGlyphFragments`：同列里「并排方向间隙够小、排开方向明显重叠、并集不超尺寸上限」的碎片并回一个框（明=日+月），保证一字节件对应一面片
   - `ApplyKnownCountLayout`（数据资产填了正文列数 + 每列字数时）：先用 `DetectColumnBands` 沿并排轴做墨量投影切出列带（不看 bbox，宽框不会把两列并掉），再用 `ReconcileColumnBands` 与资产里的列数对账（少了在宽带的墨量谷底二分、多了合并间隙最小的一对）。正文列用「每行墨量 → ±2 行平滑 → 均匀分位窗口内取墨最薄处」强制切成指定字数，**不要求字间有空白**，连笔草书也能切；首尾的非正文列（标题/作者列、署名列）没有字数可填，改用 `SplitColumnByValleys` 按「行墨量谷底」自动切字，且只在本列带内取墨 —— 否则跨列的宽框会整块端进来，那两列的 3D 字块就变成一大块、位置也不对。此时跳过 `MergeGlyphFragments`
6. 字块 bbox 按 `DensitySpillRatio * w` 向外扩，给淡墨尾巴留生长空间；
7. 输出中位字高、无量纲 ρ = 笔画宽 / 字高，以及一行中文诊断串。

### 3.4 单字网格（`FCalliMeshBuilder::Build`）

1. 密度场按 `OutlineDensity`（默认 0.05）二值化——**只用于量笔画宽和算距离场**，字形轮廓另取等值线；
2. 先量本字自己的笔画宽（1px 边距），再按 `EdgeSmoothRatio * 笔画宽` 决定补边距与高斯平滑；
3. 双向 EDT 得到有符号距离场（字内正、字外负、边界 0）；
4. 填掉字内孔洞后，再算「到本字外轮廓的距离」做整字穹顶；
5. 节点高度：
   ```
   h = (BaseH + (MaxH - BaseH) * sqrt(1 - (1 - T)^2) + DomeH * smoothstep(dome))
       * densityFactor
   T = clamp(Sdf / (ReliefWidthRatio * 笔画宽), 0, 1)
   BaseH = 笔画宽 * BaseThicknessRatio
   MaxH  = 笔画宽 * ReliefHeightRatio
   DomeH = 字高 * DomeHeightRatio
   densityFactor = MinDensityHeightFactor + (1 - MinDensityHeightFactor) * pow(DNorm, gamma)
   ```
6. Marching Squares 逐格取轮廓（含对角沙漏拆分），每格出正面 / 背面 / 侧壁；
7. 步长：先由 `MinCellsPerStroke` 定上限（每笔至少几格），再在此上限内挑满足 `TriangleBudget` 的最小步长；
8. 局部坐标：`X = 厚度（朝向相机为 -X）`，`Y = 右`，`Z = 上`，单位 = 源图像素。

### 3.5 组件与呈现

组件树：

```
Root（Actor 根）
└─ ImagePlaneComponent（UProceduralMeshComponent，原图平面，缩放 = Scale）
   ├─ UCalliGlyphComponent × N   （3D 字块，ActivateGlyphs 时才创建）
   └─ UProceduralMeshComponent × M（遮挡面片，CoverInk 时才创建，仅中间列）
```

- 缩放基准：`Scale = GlyphHeightCm / 中位字块高度(px)`，只放在父平面上；子组件几何一律用源图像素坐标；
- 原图平面：4 个顶点，位置 `X = +1px`（在字块背后，避免 z-fighting），相对缩放 = `Scale`；
- 每个字块组件挂在该平面下，位置 = 字块中心相对整图中心的像素偏移；
- 遮挡面片在 `X = +0.5px`（夹在图片与字块背面之间），**所有面片统一尺寸** =
  「中间列字块宽/高的中位数 × (1 + `OccluderPaddingRatio`)」；
- **严格对齐成网格**：同一列的面片共用同一个 Y（列中心 = 该列字块中心的中位数），
  同一行的共用同一个 Z（先按 Z 排序、间隔 < 半个面片高归为一行，行中心取该行中位数），
  所以不会出现「每块跟着自己字块 bbox 中心漂」导致的参差；
- 对齐后若仍有两块交叠，全部等比缩小到刚好分开（保持大小一致），并打一行 Warning 指出是哪两个字挨太近；
- **每块面片一份独立的动态材质实例（MID）**：`UMaterialInstanceDynamic::Create(OccluderMaterial, Cover)`，
  Outer 挂在该面片组件上 —— 面片销毁时 MID 跟着回收，不会残留。蓝图用 `GetCoverMaterialInstance(Cover)`
  取出来单独改颜色/透明度/发光；`InkCoverComponents` / `InkCoverMIDs` 都是**弱引用**，
  所以蓝图里单独销毁某块面片不会被数组「吊住」，随 GC 正常回收；
- **面片组件的位置就是面板中心**（几何以组件自身原点为中心，X 偏移 0）：
  蓝图里 `GetWorldLocation()` / `GetComponentTransform()` 拿到的就是这块面板的世界位置，
  可以直接在面片上挂子组件、特效、空间音效；
- **面板朝向**：本地轴 `X = 法线、Y = 右、Z = 上`；法线是 `(-1,0,0)`，相机在 -X 侧，
  所以**面朝相机的是组件的 -X（`-GetForwardVector()`）**，`+X` 朝图片背面；
- 源图纹理：`UTexture2D::CreateTransient(W, H, PF_B8G8R8A8)`，sRGB、双线性、Clamp、不流送；
- 原图平面和字块贴图共用这张纹理，材质参数名 `ImageTex`；
- 区域遮罩贴图：同尺寸、`SRGB=false`，R = 最左列、G = 中间列、B = 最右列（每个墨迹像素归到最近的一列），
  再用「笔画宽 × 0.15（1~4px）」向外膨胀一圈，避免隐藏后留灰边；
- 隐藏/恢复原图文字只下发 `HideLeft/HideMiddle/HideRight` 三个标量（0 = 显示，1 = 隐藏），`Tick` 里插值；
- 因为全部组件都挂在同一个平面下，**Actor 摆成任意角度/缩放，字都留在纸的相对位置上**。

> 注意：字块 bbox 在提取阶段已按淡墨半径外扩，所以 `GlyphHeightCm` 指的是**外扩框**的高度，
> 实际墨迹字身会比它略小一点。这是为了让淡墨笔锋有地方生长，不是 bug。

### 3.6 落点重叠消解

字块飞到纸的四边是随机落点，可能两个叠在一起（尤其字多、落点挤）。全部字块落定后的第一帧会做一次检查：

1. 只取「飞到纸边」的字块（`GlyphOutward` 有值），原地字块和标题列不参与；
2. 用字块 bbox 在纸面（Y/Z 平面）上做轴对齐包围盒（翻滚角并入半宽半高，偏保守）；
3. 两两求穿透量，重叠面积 ≥ `OverlapToleranceRatio` × 较小字块面积才算重叠（避免擦边误判），
   取**重叠面积最大**的一对；没有重叠就打一行日志后结束；
4. 选这对里**离图心更远**的那个，推出去。方向 = 落点所在边的向外方向（左 -Y / 右 +Y / 上 +Z / 下 -Z）
   与「远离对方中心」的夹角取较近的那个，再夹在 `OverlapResolveMaxAngleDeg`（默认 ±45°）以内 ——
   这样可以斜着推，不用像老版本那样只能沿轴硬推一大段；
5. 推距 = 沿该方向**刚好越过对方**的距离（AABB 射线出盒，等价于老的「完全越过」公式）
   `+ OverlapResolveGapRatio × 字块短边`；
6. 这次外推是一次独立的小飞行（只平移，不重播翻转/回弹，时长 = `OverlapResolveSeconds`，
   与初始散开的 `FlightSeconds` 互不影响），**落定后再从第 2 步开始重新检查**；
7. 轮次上限 `MaxOverlapResolvePasses`，到上限仍重叠就打 Warning 停下。

日志形如：
```
[Calli3D] 落点重叠：第 1 次检查，字块 #12 与 #25 重叠（穿透 30 × 88px），把 #25 沿 上(+Z) 偏 32° 外推 64px
[Calli3D] 落点重叠检查（第 2 次）：42 个飞出字块，无重叠
```

### 3.7 字块回位（`ReturnGlyphHome`）

把某一个已经 3D 化的字块从「它现在所在的位置」飞向**另一个字块的出生位置**
（= `ActivateGlyphs` 创建那个字时它所在的格子中心），流程：

1. 出生位置在建组件时记进 `GlyphHomeLocations`（下标与 `GlyphComponents` 一致）；
2. 调用 `ReturnGlyphHome(Mover, TargetGlyph, Duration)`：
   - `Mover` = 要移动的字块；
   - `TargetGlyph` = 只提供目标位置的参照字块，它自己不动。
     **留空 = 回自己的出生位置**（老行为）；传自己和 `Mover` 相同也等价。
     目标取的是参照字的**出生位置**，与它此刻被拖到哪无关；
     典型场景：图上有两个相同的字（比如两个「月」），把被拖走的那个送回另一个「月」的那一格；
3. 起点 = 组件当下的相对位置，控制点 = 起点与目标位的中点沿纸面（Y/Z）朝**上**垂直拱出
   `GlyphReturnArcRatio × 本次路程`；
4. 进度用 `EaseInOutCubic`（起步稳住、中段加速、落定前收住），缩放走 `起始缩放 → 1`
   再叠一层 `FlightOvershoot` 幅度的轻弹（`T=1` 时正好是 1，落定不跳）；
5. 翻滚角按**最短路径**转回 0：落定时被随机翻到 +25° 或 -170° 都只走最近的那一段，不会兜一整圈；
6. 落定写回精确位姿（位置 = 目标位置、旋转 0、缩放 1 = 参照字的出生姿态）。

**最后两个字的连带归位**（自动，固定一半，没有额外参数）：

内部维护两个都是「3D 字迹组件」的数组：

- `PendingReturnGlyphs`：还没归位的字迹
- `VacantSlotGlyphs`：出生位置还空着的字迹（用「它这个字迹」代表「它那一格还空着」）

`ActivateGlyphs` 时把飞到纸边的那批**同时**放进两个数组（原地字、标题字不入队）。
每次 `ReturnGlyphHome(Mover, Target)` 从两个数组里各移走一项：

- `Mover` 从 `PendingReturnGlyphs` 移走；
- 这次被占的那一格（`Target`，为空就是 `Mover` 自己）从 `VacantSlotGlyphs` 移走。

于是两个数组始终同步递减，最后各剩一个：**最后一个字迹** 和 **最后那个空位**。
触发规则：

1. 移走后 `PendingReturnGlyphs` 还剩 **1** 个 → 它就是最后一个字迹，本次飞到**本次动画时长的一半**时
   自动把它送到 `VacantSlotGlyphs` 剩下的那一个格子上（两者可能不是同一个字迹）；
2. 两个数组都空了 → 本次就是最后一个，不再带；
3. 还剩 **2 个以上** → 不动，玩家继续一个一个点。

这样「图里有两个一样的字」也不会送错位置：最后一个字迹永远去**唯一剩下的空位**，不是自己的出生格。
判定完全按数组元素走，**与调用顺序、以及前一个字有没有落定都无关**（旧版数落定标记，连点时会数错）。

自动那一次用的动画时长 `Pending.Duration` 直接沿用触发它的那次手动调用的秒数，两次看起来一样快；
不传时长时两者都用 `GlyphReturnSeconds`。

`OnGlyphReturned` 的 `Cover` 按**落点位置**查（`GetCoverForGlyphIndex`），与是哪个字无关。

「已归位」状态记在 `GlyphReturnedHome`（**落定**那一帧置 true），只供 `OnAllGlyphsReturned` 判定用；
`ActivateGlyphs` / `ClearGlyphs` 重置。

和散开飞行的关系：回位是独立队列 `GlyphReturns`，**不是** `Flights` 里的一条。
所以回位可以打断某个还在飞的字（从它当下所在的位置接着飞回来，位置不跳变），
其它字不受影响；被打断的那条飞行只是被置为不活跃，队列记录仍保留，
`UpdateFlights` 的「初始散开是否落定」判定不会因此错乱。
回位过的字块会把它的「向外方向」清成零，之后不再被落点重叠检查往外推。

**落定回调（给蓝图）**

| 名称 | 类型 | 说明 |
| --- | --- | --- |
| `OnGlyphReturned` | 多播委托（Bind Event） | 某字回位落定那一帧广播：`Glyph` = 归位的字块，`Cover` = **它落进去那一格**的遮挡面片（不是它自己出生时那块；那一格没面片则为空） |
| `OnAllGlyphsReturned` | 蓝图实现事件（无参） | 所有「飞到纸边」的字都归位后触发；顺序固定排在 `OnGlyphReturned` 之后，整场只报一次 |

实现上拆成三个独立函数：`GetCoverForGlyphIndex`（按落点格子反查面片）、
`AreAllScatteredGlyphsReturned`（判定是否全部归位）、
`NotifyGlyphReturned`（先广播单字回调，再判完成并触发完成事件）；
`ReturnGlyphHome` / `UpdateReturns` 只在「落定」那一处调它，不掺别的逻辑。

日志形如：
```
[Calli3D] 字块 12 回位：起点 (0,412,-260) → 目标位置 (0,96,-118)，0.80s
[Calli3D] 最后两个字：字块 12 飞一半（0.40s）后，自动把字块 25 送回它空出来的格子
[Calli3D] 全部 42 个飞出字块已归位，触发任务完成事件
```

### 3.8 后台线程与代数

`Rebuild()` 每次把 `BuildGeneration` +1，后台任务只持有参数副本和 `TWeakObjectPtr`，
结果回游戏线程时代数对不上就直接丢弃。`EndPlay` 也会 +1，避免 Actor 销毁后回调落地。

---

## 4. 使用方法

### 4.1 准备

1. 启用引擎插件 `ProceduralMeshComponent`（UE 默认已启用）；
2. 插件目录放到工程的 `Plugins/Calli3D`，或在 `.uproject` 里显式启用；
3. 把 `Content/Calli3D/Materials` 三个材质和 `Content/Calli3D/Images` 图片放进工程；
4. 打包配置里声明图片目录为 NonUFS（见 5.3 / 第 7 节）。

### 4.2 编辑器操作（5 步）

1. 把图片放到 `Content/Calli3D/Images/`（PNG/JPG，文件名随意）；
2. 在关卡里拖入 `ACalliCalligraphyActor`（C++ 类，可直接用，也可派生成蓝图）；
3. Details 面板：
   - `Calli3D|1 源图 → SourceImagePath` 填相对路径，例如 `Calli3D/Images/handwrite_sample.jpg`；
   - `GlyphHeightCm` 设字高（cm），`MaxTotalTriangles` 设总面预算（VR 建议 8 万 ~ 15 万）；
4. 点 `Calli3D` 分类下的 **Rebuild**（`CallInEditor`）；
5. 看 `LastDiagnostic` 与输出日志，确认极性、笔画宽、字高、字块数、三角面数。

`ClearGlyphs` 可清空已生成内容，便于反复试验。

#### 可选：用数据资产指定「正文列数 + 每列字数」（草书推荐）

纯几何分字分不清「字内间隙」和「字间间隙」，草书连笔时必然错；填了字数后就改为「按数量强制下刀」：

1. Content Browser 右键 → **Miscellaneous → Data Asset** → 选 `CalliArtworkAsset`，命名如 `DA_WangYue`；
   > 注意：**不要**用「右键 → Blueprint Class」建。那样建出来的是蓝图类（类模板），不是数据实例，Actor 的 `ArtworkAsset` 选择器里不会列出它。
2. 填 `Calli3D|1 源图 → SourceImagePath`（如 `Calli3D/Images/12.jpeg`，留空则用 Actor 上的路径）；
3. 填 `Calli3D|2 正文结构`：
   - `BodyColumnCount` = 正文列数（**不含**最右标题列、最左署名列）；
   - `CharactersPerColumn` = 每列字数（当前要求各列相同，五言诗填 5）；
4. 把资产拖到 Actor 的 `Calli3D|0 数据资产 → ArtworkAsset`；
5. 重新 `Rebuild()`。

生效时日志会有 `[Calli3D] 字数约束切字：正文 N 列 × M 字`；
不生效时会打 `字数约束未生效：墨量投影聚出 X 列，资产里正文列数=…`，按 X 与 `BodyColumnCount` 的差调整（差 2 通常就是首尾各有一个标题/署名列）。
两项任一为 0 即不启用，退回纯几何分字。

列数检测走的是「沿并排轴的墨量投影」而不是字块 bbox 重叠：bbox 会被小笔画救回/宽笔画撑宽，
一个跨列的字块就能把两列并成一列（`11.png` 曾因此从 8 列变 7 列）。投影只看真实墨迹，
两列之间只要有一条空白就一定分得开。数量仍对不上时会自动对账（见 3.3 末尾的 `ReconcileColumnBands`）。

### 4.3 运行时 / 蓝图接口

| 成员 | 类型 | 说明 |
| --- | --- | --- |
| `Rebuild()` | Callable / CallInEditor | 重新读图并重建（后台执行）；只建原图平面，不建 3D 字块 |
| `ClearGlyphs()` | Callable / CallInEditor | 清掉 3D 字块、遮挡面片、平面网格与材质实例 |
| `HideImageText()` | Callable / CallInEditor | 图片上的文字全部按材质遮罩淡出（时长 `TextHideSeconds`） |
| `RestoreImageText(Region)` | Callable / CallInEditor | 只把 `All/Left/Middle/Right` 那段的原图文字淡回来，不动 3D |
| `CoverInk()` | Callable / CallInEditor | 中间列每字生成一块遮挡面片（材质 `OccluderMaterial`） |
| `ActivateGlyphs()` | Callable / CallInEditor | 全部字块 3D 化（最右列隐藏 / 最左列原地 / 中间列飞向四边） |
| `ShowTitleGlyphs()` | Callable / CallInEditor | 显示最右列 3D 字（缩放弹出，`TitleRevealSeconds`） |
| `IsBuildReady()` | Pure | 重建数据是否已就绪 |
| `FindGlyphForCover(Cover)` | Pure | 用遮挡面片查对应的 3D 字块组件；没有对应关系返回 `nullptr` |
| `GetCoverMaterialInstance(Cover)` | Pure | 拿某块遮挡面片的**动态材质实例（MID）**，单独改这**块**面片的颜色/透明度/发光等参数；不是本 Actor 的面片 / 已销毁 / 没配 `OccluderMaterial` 时返回 `nullptr` |
| `GetGlyphMaterialInstance(Glyph)` | Pure | 拿某块 3D 字迹的**动态材质实例（MID）**，单独改这块字的材质参数；不是本 Actor 的字块 / 还没 `ActivateGlyphs` / 没配字块材质时返回 `nullptr` |
| `AreGlyphsSameCharacter(A, B)` | Pure | 两个字块组件是否同一个汉字（阈值 `GlyphSameCharThreshold`，见 5.7） |
| `GetGlyphSimilarity(A, B)` | Pure | 两个字块的原始相似度分数（0..1） |
| `ReturnGlyphHome(Mover, TargetGlyph, Duration)` | Callable | 让 `Mover` 带着弧线 + 回弹 + 转正飞到 `TargetGlyph` 的**出生位置**（`TargetGlyph` 留空 = 回自己的出生位置）；`Duration < 0` 用 `GlyphReturnSeconds`，0 = 瞬间（见 3.7 / 5.8） |
| `OnGlyphReturned` | 多播委托 | 某字回位落定时广播：`Glyph` + 它落进去那一格的遮挡面片（可能为空） |
| `OnAllGlyphsReturned` | 蓝图实现事件 | 所有飞出字都归位后触发（无参，整场一次，排在单字回调之后） |
| `GetLastDiagnostic()` | Pure | 上一次提取的诊断串 |
| `LastDiagnostic` | ReadOnly | 同上（属性形式） |
| `LastTotalTriangles` | ReadOnly | 当前总三角面数 |
| `GlyphComponents` | ReadOnly | 全部单字组件（按字块索引） |
| `InkCoverComponents` | C++ only | 全部遮挡面片组件（弱引用；与 `InkCoverMIDs`、`FindGlyphForCover` 的索引表一一对应。UHT 不让蓝图读弱引用数组，蓝图侧用 `GetCoverMaterialInstance`） |
| `InkCoverMIDs` | C++ only | 与 `InkCoverComponents` 一一对应的动态材质实例（弱引用）；蓝图侧用 `GetCoverMaterialInstance` 取 |
| `SourceImageTexture` | — | 运行时生成的源图贴图（C++ 侧使用） |

`BeginPlay` 默认行为：先 `PlaceInFrontOfPlayer()`（仅对齐 yaw），再 `Rebuild()`。
嵌到别的项目/别的展示逻辑里时，通常要把自动摆放关掉：

- `bAutoPlaceInFront = false`（自己决定摆放）

> 调 `ActivateGlyphs` 之前请先等 `IsBuildReady()` 为 true（可在 Tick 里轮询，或等日志出现「后台重建完成」）。

### 4.4 只想拿网格数据，不想生成 Actor

可直接调用两个静态类（都不依赖 UObject，可在后台线程使用）：

```cpp
FCalliGrayImage Gray;
FCalliColorImage Color;
FString Err;
FCalliExtractor::LoadGrayImage(Path, 0, Gray, Err, &Color);

FCalliExtractParams P;                    // 默认值即可
FCalliExtractResult R;
FCalliExtractor::Extract(Gray, P, R);

for (int32 i = 0; i < R.Glyphs.Num(); ++i)
{
    TArray<float> Density; int32 W, H;
    FCalliExtractor::ExtractGlyphDensity(R, R.Glyphs[i], i, Density, W, H);

    FCalliMeshParams MP;
    FCalliMeshData Mesh;
    if (FCalliMeshBuilder::Build(Density, W, H, MP, Mesh))
    {
        // Mesh.Vertices / Triangles / Normals / UVs，单位是源图像素
    }
}
```

线程约束：后台线程只能碰这些 POD 结构，任何 `UObject`（材质、组件、纹理）都必须在游戏线程处理。

### 4.5 看日志

日志前缀统一是 `[Calli3D]`（注意提取器用的是 `LogTemp`，按字符串过滤最稳）。关键行：

```
[Calli3D] 开始后台重建（第 N 代）：<路径>
[Calli3D] 极性假设 暗字亮底：占比 x% 连通域 N 大块 N 平均bbox x 评分 +x
[Calli3D] 密度场：淡墨像素=N 淡墨最高密度=x（准入=x 生长半径=xpx 背景核=xpx）
[Calli3D] 字块去重：N → M（丢弃 K 个重复块，独有墨量阈值=x）
[Calli3D] 提取完成：极性=… 笔画宽=…px 字高=…px ρ=… 闭运算核=… Sauvola窗口=… 占比=…% 连通域=… 字块=…
[Calli3D] 后台重建完成（第 N 代）：N 个字 N 面，每字预算 N，耗时 N ms（游戏线程未阻塞）
[Calli3D] 游戏线程建组件：N 个字，共 N 个三角面，耗时 N ms
```

---

## 5. 参数手册

所有参数都在 `ACalliCalligraphyActor`（`Calli3D|1 源图` / `2 提取` / `3 网格` / `4 摆放` / `5 图片文字` / `6 分列与散开`）。
**原则：所有阈值都是「系数 × 本图实测量」，换图不需要改绝对像素。**

### 5.1 源图

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `SourceImagePath` | `Calli3D/Images/handwrite_sample.jpg` | 相对路径先按 `ProjectContentDir` 再按 `ProjectDir` 找；绝对路径直接用（挂了数据资产且资产里填了路径时以资产为准） |
| `ArtworkAsset` | 空 | 数据资产实例（`UCalliArtworkAsset`）：图片路径 + 正文列数 + 每列字数，见 4.2 末尾 |
| `MaxSidePixels` | 0 | 长边上限；0 = 不缩图（仅 1600 万像素兜底） |
| `bShowSourceImage` | true | 字块背后显示原图 |
| `ImagePlaneMaterial` | 自动加载 `M_CalliImagePlane` | 参数契约见第 6 节 |

### 5.2 提取

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `bAutoKernelSize` | true | 核大小随笔画宽自动推导（推荐） |
| `ClosingKernel` | 15 | 关掉自动时用；固定核在粗笔画上会把笔画内部判成背景 |
| `SauvolaWindow` | 31 | 同上 |
| `SauvolaK` | 0.2 | 越小越容易判成墨（更敏感） |
| `DensitySpillRatio` | 4.0 | 淡墨生长半径 = 系数 × 笔画宽；调大救更远枯笔，过大吃纸纹 |
| `WeakDensityFloor` | 0.07 | 淡墨密度下限（无量纲，按本图墨深归一） |
| `DensityBgKernelRatio` | 8.0 | 密度场背景核 = 系数 × 笔画宽，**必须比最粗笔画宽**；调小会让阈值失效 |
| `MinBlobStrokeSquares` | 0.25 | 连通域面积下限 = 系数 × 笔画宽² |
| `MaxBlobCoverage` | 0.5 | 连通域面积上限 = 系数 × 全图像素（防极性判反） |
| `bForcePolarity` / `bInvertImage` | false / false | 自动极性失败时强制指定；`bInvertImage=true` 表示亮字暗底 |
| `bUseConnectedCluster` | true | 关掉改用 XY-cut 兜底 |
| `MaxGlyphs` | 64 | 最多保留字数（按面积截断，被截的小块会并进邻近字块） |
| `GlyphDedupMinNovelRatio` | 0.15 | 字块去重阈值；0 = 关闭 |
| `bMergeGlyphFragments` | true | 同字碎片合并：把「明=日+月」这类没连上的偏旁并回一个框（保证一字节件/一面片） |
| `FragmentMergeGapRatio` | 0.35 | 碎片合并允许的并排间隙 = 系数 × 该列中位字块宽；调大并得更狠 |
| `FragmentMergeMaxSizeRatio` | 1.6 | 合并后框尺寸上限 = 系数 × 该列中位字块尺寸；也是「不把上下两个字并成一行」的闸门 |
| `SmallStrokeAdoptPerpRatio` | 0.15 | 小笔画救回在「并排方向」允许的最大空隙 = 系数 × 中位字高；沿阅读方向仍是 0.35。调大更容易救回散笔，但会开始吃隔壁列的小字（bbox 撑宽 → 分列出错）；调小更保守 |

### 5.3 网格

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `GlyphHeightCm` | 10 | 中位字块的世界高度（cm）；所有字按同一比例缩放 |
| `ReliefHeightRatio` | 1.0 | 笔画中心最大厚度 = 系数 × 该字笔画宽（1.0 ≈ 半圆柱） |
| `BaseThicknessRatio` | 0.1 | 笔画边缘基础厚度 = 系数 × 笔画宽（0 = 完全融合） |
| `ReliefWidthRatio` | 1.0 | 浮雕肩宽 = 系数 × 笔画宽；越小越圆鼓 |
| `DomeHeightRatio` | 0.07 | 整字穹顶高度 = 系数 × 该字字高；0 = 关闭 |
| `EdgeSmoothRatio` | 0.3 | 边缘平滑 σ = 系数 × 笔画宽 |
| `OutlineDensity` | 0.05 | 轮廓等值线阈值；调大轮廓收紧，调小外扩 |
| `MinDensityHeightFactor` | 0.15 | 淡墨最小厚度比例（0 = 淡墨只剩平贴面） |
| `DensityHeightGamma` | 1.0 | 密度→高度指数；>1 淡墨更薄 |
| `DensityNormPercentile` | 0.9 | 「实墨」密度基准取该字分布的分位 |
| `TriangleBudgetPerGlyph` | 20000 | 单字三角面预算 |
| `MaxTotalTriangles` | 0 | >0 时每字预算 = 总量 / 字数（与单字预算取小） |
| `MinCellsPerStroke` | 3 | 每个笔画至少占几格；越小越省面数但会碎 |
| `ForcedPixelStep` | 0 | >0 强制网格步长（源像素） |
| `GlyphMaterial` | `M_CalliInk` | 字块无贴图时的材质 |
| `bGlyphUseSourceImage` | true | 字块表面贴源图（UV 重映射到全图坐标） |
| `GlyphSourceMaterial` | `M_CalliGlyphInk` | 贴源图时用的材质 |

### 5.4 摆放

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `bAutoPlaceInFront` | true | BeginPlay 摆到玩家正前方（只对齐 yaw，面板保持竖直） |
| `PlaceDistanceCm` | 145 | 摆放距离 |
| `PlaceHeightOffsetCm` | 0 | 高度偏移 |

### 5.5 图片文字

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `TextHideSeconds` | 0.8 | `HideImageText` 的淡出时长；0 = 瞬间 |
| `TextRestoreSeconds` | 0.6 | `RestoreImageText` 的淡入时长；0 = 瞬间 |
| `OccluderMaterial` | 空 | 遮挡面片材质（建议无光照纯色/纸纹）；留空会用引擎灰格材质 |
| `OccluderPaddingRatio` | 0.1 | 面片统一尺寸在「中位字块尺寸」基础上外扩多少；盖住抗锯齿边缘，过大会和邻居挤到一起（此时会自动等比缩小并 Warning） |

### 5.6 分列与散开

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `bVerticalTextLayout` | true | true = 竖排（按 X 聚列，右→左）；false = 横排（按 Y 聚行，上→下）。提取时的碎片合并也按这个方向判断「并排 / 排开」 |
| `ColumnOverlapRatio` | 0.5 | 轴区间重叠超过「较小宽度的该比例」即同列；调小易并列，调大易拆列 |
| `EdgeScatterOffsetRatio` | 0.06 | 落点离纸边向外偏多少（× 图片短边）；0 = 正好在边缘线上 |
| `EdgeScatterJitterRatio` | 0.03 | 落点随机抖动幅度（× 图片短边） |
| `ScatterSeed` | 0 | 0 = 每次重新随机；非 0 = 固定布局（方便录屏/复现） |
| `FlightSeconds` | 1.6 | 单字飞行时长；0 = 瞬间到位 |
| `FlightStaggerSeconds` | 0.8 | 错峰总时长：离图心越远起飞越晚，形成由内向外的一波 |
| `FlightArcRatio` | 0.25 | 弧线外凸高度（× 图片短边）；0 = 直线飞 |
| `FlightLiftRatio` | 0.06 | 飞行途中朝观察者抬起的高度（× 图片短边），落定回 0 |
| `FlightSpinDegrees` | 25 | 落定后的翻滚角上限（度，随机正负） |
| `FlightOvershoot` | 0.12 | 飞行途中的缩放回弹幅度；过大像气球 |
| `bResolveLandingOverlap` | true | 落点重叠消解开关：全部字块落定后两两查重叠，重叠就往外推 |
| `MaxOverlapResolvePasses` | 8 | 最多外推次数（一次处理一对重叠）；0 = 不启用；到上限仍重叠会打 Warning |
| `OverlapResolveSeconds` | 0.6 | 单次外推补位的动画时长（只平移、不重播翻转/回弹），**与初始散开的 `FlightSeconds` 完全独立**；嫌弹得快就调大，嫌慢就调到 0.3 左右 |
| `OverlapToleranceRatio` | 0.02 | 判定门槛：重叠面积 ≥ 该比例 × 较小字块包围盒面积才算真重叠；0 = 碰到就弹，调大更宽容 |
| `OverlapResolveGapRatio` | 0.12 | 推开重叠时额外留的间距（× 该字块短边） |
| `OverlapResolveMaxAngleDeg` | 45 | 允许偏离「向外方向」的最大角度；0 = 严格按正交轴推（老行为，容易越推越远），45 = 可斜着推、推力最短 |
| `TitleRevealSeconds` | 0.35 | `ShowTitleGlyphs` 的缩放弹出时长；0 = 瞬间 |
| `TitleRevealScaleFrom` | 0.7 | 弹出起始缩放（0.7 = 从 70% 弹到 100%） |
| `bEnableGlyphCollision` | true | 3D 字块是否开 QueryOnly 碰撞；字多卡顿时关掉 |

### 5.7 同字判定

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `GlyphSameCharThreshold` | 0.88 | `AreGlyphsSameCharacter` 的判定线：相似度 ≥ 它才算同一个汉字；调大更严，调小形近字也算同一个 |

判定方式（不依赖 OCR、不依赖图片尺寸）：

1. 每个字块建组件时，把它的墨迹按下标等比缩放进 32×32 网格（居中留白），得一张 0/1 签名；
2. 比较两个字：统计「A 的墨迹格在 B 的 3×3 邻域内有墨」的个数，以及反向的个数；
3. `相似度 = (A命中 + B命中) / (A墨格数 + B墨格数)`，完全重合 = 1.0。

蓝图接口：

| 成员 | 类型 | 说明 |
| --- | --- | --- |
| `AreGlyphsSameCharacter(A, B)` | Pure | 两个字块组件是否同一个汉字（走上面的阈值） |
| `GetGlyphSimilarity(A, B)` | Pure | 原始相似度分数（0..1），想自己分档/定阈值时用 |

失败边界：

- 只支持**同一个 Actor 内**的组件；传空、传别的 Actor 的组件都返回 `false` / `0`；
- 必须在 `ActivateGlyphs` 之后调用（签名是建 3D 字块时一起建的）；
- 这是**形状近似**判定，不认字义：同一篇字里重复出现的同一个字通常 ≥ 0.95，但形近字（木/禾、己/已）也可能到 0.7~0.85。要精确知道「是哪个汉字」只能靠离线 OCR 先给字块打标签，再把标签读进游戏。

### 5.8 字块回位

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `GlyphReturnSeconds` | 0.8 | 默认回位时长（秒）；`ReturnGlyphHome` 的 `Duration` 传负数时用它。0 = 瞬间传回。比初始散开的 `FlightSeconds` 短，收字才利落 |
| `GlyphReturnArcRatio` | 0.12 | 回位弧线的外凸高度（× 本次飞行路程），0 = 直线飞回；调大绕得更明显。缩放回弹幅度沿用 `FlightOvershoot` |

### 调参思路（按症状）

| 症状 | 先看 | 再调 |
| --- | --- | --- |
| 淡墨/枯笔丢了 | 日志「淡墨像素=0」 | 降 `WeakDensityFloor`，升 `DensitySpillRatio`；确认 `DensityBgKernelRatio` 够大 |
| 纸纹噪点被当成笔迹 | 日志淡墨最高密度 | 升 `WeakDensityFloor`，降 `DensitySpillRatio` |
| 阈值怎么调都没反应 | 淡墨最高密度是否只比准入线高一点 | 背景核太小，把浓墨当背景了 → 升 `DensityBgKernelRatio` |
| 粗笔画只剩描边 | 笔画宽日志 | 开 `bAutoKernelSize`，或手动加大 `ClosingKernel` |
| 面数爆预算 | `LastTotalTriangles` | 设 `MaxTotalTriangles`，或把 `MinCellsPerStroke` 降到 2 |
| 字块缺失/重复 | 「字块去重」「小笔画救回」日志 | 调 `GlyphDedupMinNovelRatio`、`MaxGlyphs` |
| 一个字被拆成多个组件/多块面片 | 「碎片合并：N → M」日志 | 升 `FragmentMergeGapRatio`（0.35→0.5）；确认 `bMergeGlyphFragments` 没关 |
| 两个字被并成一个 | 「碎片合并」日志里字数掉太多 | 降 `FragmentMergeGapRatio`，降 `FragmentMergeMaxSizeRatio` |
| 极性反了 | 诊断串「极性=」 | `bForcePolarity=true` + `bInvertImage` 按需 |

---

## 6. 资产与材质契约

C++ 通过硬编码路径加载三个材质（`/Game/Calli3D/Materials/...`）。若资产缺失：

- `GlyphMaterial` 为空 → 字块用引擎默认灰格材质
- `ImagePlaneMaterial` 为空 → 原图平面不显示
- `GlyphSourceMaterial` 为空 → 字块退回 `GlyphMaterial`

材质可由 `Scripts/create_calli3d_ink_material.py` 幂等重建（需关闭编辑器后无头执行）。参数契约：

| 材质 | 关键设置 | 参数名（C++ 运行时下发） |
| --- | --- | --- |
| `M_CalliInk` | Opaque；只吃顶点法线，不需要 UV | `InkColor`(Vector)、`InkRoughness`、`InkSpecular`、`InkRimColor`(Vector)、`InkRimStrength` |
| `M_CalliImagePlane` | Unlit + Masked、双面、`OpacityMaskClipValue=0.001` | `ImageTex`(Texture2D)、`TextMaskTex`(Texture2D)、`PaperColor`(Vector3)、`HideLeft`/`HideMiddle`/`HideRight`(Scalar，0=显示 1=隐藏)、`Dissolve`(Scalar，0=显示 1=消失) |
| `M_CalliGlyphInk` | Opaque；BaseColor=源图 RGB | `ImageTex`(Texture2D)、`InkGlow`、`InkRoughness`、`InkSpecular` |

移动端注意：不要给这些材质加 ClearCoat（Quest/Vulkan 不支持），「湿墨感」是低粗糙度 + 菲涅尔冷色边缘伪造的。

### 6.1 `M_CalliImagePlane` 里要加的节点（隐藏文字用）

C++ 只会下发参数，遮罩怎么用由你在材质里搭。需要新增 4 个参数：

1. `TextMaskTex`（Texture Sample Parameter 2D，采样 UV 用默认 TexCoord0）；
2. `PaperColor`（Vector Parameter，取纸的颜色，比如接近白纸的暖白）；
3. `HideLeft` / `HideMiddle` / `HideRight`（Scalar Parameter，默认 0）。

连线：

```
MaskTex.R × HideLeft  ┐
MaskTex.G × HideMiddle├→ Add → Add → Saturate = HideAmount
MaskTex.B × HideRight ┘

Color = Lerp( (ImageTex 采样 × 原颜色逻辑), PaperColor, HideAmount )
        → Emissive Color（原来是 Dissolve 前的那根线）
```

要点：

- `TextMaskTex` 是线性（`SRGB=false`）、0/1 的单通道区域值，采样后是纯 R/G/B，不要接 `sRGB` 转换；
- 原来的 `Dissolve` 逻辑（噪声溶解 + `OpacityMask`）保留，把它的颜色输入换成上面 `Lerp` 的结果即可；
- 三个 `Hide*` 都是 0 → 完全显示原图；都是 1 → 纸面纯色（文字消失）。
- **不要**在材质里做 `TextMaskTex` 的贴图采样 UV 偏移/平铺，C++ 生成的遮罩和 `ImageTex` 是同一套 UV。

> 若你的 `M_CalliImagePlane` 还没这几个参数，`HideImageText` 不会报错，只是画面不变；日志里不会有提示，看到「字藏不掉」先查这里。

---

## 7. 迁移到另一个项目

### 7.1 必带 / 不带

| 带 | 说明 |
| --- | --- |
| `Plugins/Calli3D/Calli3D.uplugin` | 必需 |
| `Plugins/Calli3D/Source/**` | 必需（源码） |
| `Plugins/Calli3D/README.md` | 建议 |
| `Content/Calli3D/Materials/*.uasset` | 必需（3 个材质） |
| `Content/Calli3D/Images/**` | 按需（示例图可只带你要用的） |
| `Scripts/create_calli3d_ink_material.py` | 可选（想重建材质时） |
| `Scripts/proto_calli3d.py` | 可选（离线算法原型） |
| `Docs/MR_Calligraphy3D.md` | 可选（设计与实测记录） |

| 不带 | 原因 |
| --- | --- |
| `Plugins/Calli3D/Binaries/**` | 编译产物绑定本工程与本引擎版本，必须重编 |
| `Plugins/Calli3D/Intermediate/**` | 同上（UHT/obj/rsp 全是本机缓存） |
| `Content/Calli3D/Models/**` | 早期 AI 模型目录，代码已不引用 |
| `Backup/**`、`Saved/**` | 无关 |

PowerShell 示例（源工程相对路径按实际替换）：

```powershell
robocopy "D:\UEProject\NiuQu\Plugins\Calli3D" "E:\NewProject\Plugins\Calli3D" /E /XD Binaries Intermediate
robocopy "D:\UEProject\NiuQu\Content\Calli3D" "E:\NewProject\Content\Calli3D" /E
```

### 7.2 插件启用

- 放在工程 `Plugins/Calli3D` 下：UE 默认自动启用（本工程就没有在 `.uproject` 里写它）。
- 放进引擎 `Engine/Plugins` 或第三方目录：在 `.uproject` 的 `"Plugins"` 里加：

```json
{ "Name": "Calli3D", "Enabled": true }
```

- 确认引擎插件 **ProceduralMeshComponent** 已启用（`ProceduralMeshComponent` 模块依赖它）。

### 7.3 工程配置（`Config/DefaultGame.ini`）

```ini
[/Script/UnrealEd.ProjectPackagingSettings]
+DirectoriesToAlwaysCook=(Path="/Game/Calli3D/Materials")
+DirectoriesToAlwaysStageAsNonUFS=(Path="Calli3D/Images")
```

逐条原因：

- `DirectoriesToAlwaysCook`：材质是 C++ 用**字符串路径**加载的， cooker 不会自动跟踪这种引用，不声明就会被打包漏掉。
- `DirectoriesToAlwaysStageAsNonUFS`：图片是运行时用 `FFileHelper` 读的普通文件，不是 uasset，必须原样进包。
  打包后位于 `ProjectContentDir` 下，相对路径 `Calli3D/Images/xxx.jpg` 才能找到。
- 本工程还有一行 `+DirectoriesToAlwaysStageAsUFS=(Path="Calli3D/Materials")`，把材质源文件也按 UFS 摊开；
  它不是必需项（材质已通过 AlwaysCook 进包），新项目可以不加。

如果你用 IoStore / pak，NonUFS 仍然有效（不进 pak，直接放 staging 目录）。

### 7.4 需要改的硬编码（仅当资产不放在 `/Game/Calli3D/`）

全部集中在 [CalliCalligraphyActor.cpp](Source/Calli3D/Private/CalliCalligraphyActor.cpp)：

| 位置 | 内容 |
| --- | --- |
| 构造函数 3 处 `ConstructorHelpers::FObjectFinder` | `/Game/Calli3D/Materials/M_CalliInk`、`M_CalliImagePlane`、`M_CalliGlyphInk` |
| `Rebuild()` 里 2 处 `LoadObject` 兜底 | `M_CalliInk`、`M_CalliImagePlane`（关卡里旧实例可能序列化着空指针） |
| `SourceImagePath` 默认值 | `Calli3D/Images/handwrite_sample.jpg` |

若资产路径保持不变，以上全部不用改，迁移成本最低。

### 7.5 重新编译

1. 关闭 UE 编辑器；
2. 删掉新工程里 `Plugins/Calli3D/Binaries`、`Plugins/Calli3D/Intermediate`（如果复制过）；
3. 右键 `.uproject` → Generate Visual Studio project files；
4. 编译 Editor 目标（Development Editor，Win64）；
5. 打开编辑器确认模块加载（插件列表能看到 Calli3D）。

项目模块若要在 C++ 里引用 `ACalliCalligraphyActor` 或 `FCalliExtractor`，
需在对应 `*.Build.cs` 加依赖（本工程是把 `Calli3D` 放在 `PublicDependencyModuleNames`）：

```csharp
PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "Calli3D" });
```

纯蓝图使用则不需要这一步。

### 7.6 平台 / 引擎差异注意

- **Android / Quest**：`Content/Calli3D/Images` 里的图片必须走 NonUFS staging；用绝对路径（`D:/...`）在真机上必然失败。
  编辑器里能跑、打包后找不到图，基本都是这条漏了。
- **材质**：移动端前向渲染 + Vulkan，材质里别加 ClearCoat、别用 PC 专属节点；现有三个材质已按移动端写。
- **纹理**：运行时会建一张和源图同尺寸的 transient 纹理（PF_B8G8R8A8）。
  图很大时（如 4000×3000）显存占用约 48MB，建议 `MaxSidePixels` 设 1024~2048。
- **引擎版本**：见第 11 节；跨大版本迁移先编译，`GetPlatformData()` 之类 API 在 5.0 及更早不成立。
- **性能**：重建在后台线程，但组件创建（`CreateMeshSection`）在游戏线程；
  字数多、面数大时首帧会有一次可见的卡顿，建议在加载界面/淡入前 Rebuild。

### 7.7 迁移验收清单

- [ ] 编辑器能编译，插件模块出现在 Plugins 列表
- [ ] 放一个 `ACalliCalligraphyActor`，Rebuild 后 `LastDiagnostic` 正常、字块生成
- [ ] 日志里 `[Calli3D] 后台重建完成` 的面数符合预算
- [ ] `HideImageText` 后图片文字消失（依赖材质参数，见 6.1）
- [ ] `CoverInk` 后面片正好盖住中间列的字，且能被射线选中
- [ ] `ActivateGlyphs` 后中间列飞到纸的四边、最右列隐藏、最左列原地
- [ ] 飞行期间有少量落点重叠的字块，落定后会自动往外推并最终不叠（日志出现「落点重叠检查…无重叠」）
- [ ] `ShowTitleGlyphs` 后标题列弹出；`RestoreImageText` 只恢复对应区域的原图文字
- [ ] 关掉 `bShowSourceImage` 后只有 3D 字；关掉 `bGlyphUseSourceImage` 后字块用 `M_CalliInk`
- [ ] 打包 Win64 / Android 后，真机能找到图片（不是灰格、不是空场景）
- [ ] 打包后材质不是引擎默认灰格（验证 AlwaysCook 生效）
- [ ] 按目标平台调 `GlyphHeightCm` / `MaxTotalTriangles` / `MaxSidePixels`

### 7.8 可选：把资产收进插件里

若希望「拷一个 Plugins/Calli3D 就能用」，可把三个材质移到 `Plugins/Calli3D/Content/Materials/`
（`uplugin` 已声明 `CanContainContent: true`）。此时资产挂载路径从 `/Game/Calli3D/Materials/...`
变成 `/Calli3D/Materials/...`，需要同步改 7.4 表格里的 5 处字符串，并把 `DirectoriesToAlwaysCook`
改成 `(Path="/Calli3D/Materials")`。图片仍建议放工程 Content（用户会换图，放工程侧更方便）。

---

## 8. 排障表

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| 字块是引擎灰格 | 材质资产没打包 / 路径变了 | 检查 `/Game/Calli3D/Materials` 是否被 cook；或 7.4 改路径 |
| 编辑器里正常，打包后「找不到图片」 | 图片没 stage 成 NonUFS | 加 `DirectoriesToAlwaysStageAsNonUFS` |
| 整幅图全黑或全白 | 极性判反 | 看「极性=」日志；强制 `bForcePolarity` + `bInvertImage` |
| 一个字都没分出来 | 前景太淡 / 面积过滤过狠 | 看 `占比`、`字块=`；降 `MinBlobStrokeSquares`、`SauvolaK` |
| 字块框很大但内容空 | bbox 被淡墨半径外扩 | 正常现象；`DensitySpillRatio` 过大时会明显 |
| 浮雕几乎看不见 | 相机在 +X 侧 / 材质无光照 | 见 `Docs/PROJECT_STATE.md` 的 `FrontDir` 说明；检查材质与光照 |
| 笔画断成铁丝网 | 网格步长过大 | 提高 `MinCellsPerStroke`，或降低 `MaxTotalTriangles` 的压力 |
| 面数远超预算 | 笔画细则步长被上限卡住 | 日志会有「超出面预算」警告；降 `MinCellsPerStroke` 或 `GlyphHeightCm` 无关，主要看步长 |
| 点击 Rebuild 无反应 | 源图路径错 / 后台报错 | 看 Output Log 的 Error 与 `LastDiagnostic` |
| 重建后字块残留 | 上一个任务结果回来了 | 已用代数丢弃；若出现应查 `BuildGeneration` 日志 |
| 调了 `HideImageText` 但字没消失 | 材质缺 `TextMaskTex`/`Hide*`/`PaperColor` | 按 6.1 补节点；这是材质侧的事，C++ 只下发参数 |
| 隐藏后字周围留一圈灰边 | 遮罩膨胀不够 | 调大提取参数让笔画更完整，或接受 `StrokeWidthPx×0.15`（1~4px）的固定膨胀 |
| 面片没盖住字 / 盖到邻居 | `OccluderPaddingRatio` 不合适 | 面片是**统一尺寸**（中位字块 × 外扩），个别过大的字块会露出边缘，属预期；盖到邻居时日志会有「挨得太近，等比缩到 X%」的 Warning，调小 `OccluderPaddingRatio`（0 ~ 0.2） |
| 字飞不到纸边 / 太散 | `EdgeScatterOffsetRatio`、`EdgeScatterJitterRatio`、`ColumnOverlapRatio` | 落点一定在四边上；分错列会导致「该飞的没飞」，先看列数日志 |
| 落点还有字叠在一起 | `MaxOverlapResolvePasses`、`OverlapResolveGapRatio`、日志「落点重叠」 | 先确认 `bResolveLandingOverlap` 是 true；日志里到轮次上限会打 Warning，说明落点太挤，调小 `EdgeScatterJitterRatio` 或加大轮次 |
| 调用 `ActivateGlyphs` 没反应 | 重建未完成，或已经 3D 化过 | 先用 `IsBuildReady()`；要重来先 `ClearGlyphs()` |
| 标题/作者列、署名列的 3D 字块是一大坨、位置还不对 | 那两列没有字数可填，老版本直接沿用几何 bbox，跨列的宽框（淡墨把两列粘住）会整块端进来 | 已修：非正文列改用 `SplitColumnByValleys` 按行墨量谷底自动切字，且只在本列带内取墨 |
| 提取日志的列数是对的，但场景里少一整列（面片少一排） | 老版本的 `BuildColumns` 会按 bbox 重叠自己再聚一次列，宽框越过隔壁列时两列并成一列 | 已修：提取阶段把每个字块的列号放进 `FCalliExtractResult::GlyphColumns`，`BuildColumns` 直接照它聚列；只有在列号缺失时才退回 bbox 聚类 |
| 日志「字数约束未生效：墨量投影聚出 X 列」 | 投影出的列数和资产里的 `BodyColumnCount` 对不上，且对账也修不回来 | 看 X 与正文列数：差 2 = 首尾各有一个标题/署名列（此时填的是正文列数才对）；差 1 且 X 里有一列明显过宽 → 两列之间的空白被淡墨/装裱线填满了，先看 5.6 `ColumnOverlapRatio` 一类阈值。列数本身对就别管这行 Warning |
| 标题列的小字被吸进正文列（bbox 跨列、列数少 1） | 「小笔画救回」日志里被并入的小块位置很靠列边 | 调小 `SmallStrokeAdoptPerpRatio`（默认 0.15，试 0.12）；它只限「并排方向」的救回距离 |
| 字数约束生效但字块仍切歪 | 列范围被几何结果带偏 / 列内有印章等杂质 | 看 `[Calli3D] 字数约束切字` 后的字块数与框高是否均匀；必要时手动裁掉标题、印章区域 |

---

## 9. 性能与画质建议

- 面数：单个字 2~3 万面在桌面端没问题；Quest 3 建议整幅 8 万 ~ 15 万（`MaxTotalTriangles`）。
- 图片：`MaxSidePixels` 1024~2048 足够（笔画宽通常几十像素），再大只增加提取耗时和显存。
- 字高：`GlyphHeightCm=10` 对应约 4px/毫米的细节；做到 20cm 以上时浮雕比例参数可按需下调 `DomeHeightRatio`。
- 材质：`M_CalliGlyphInk` 的 `InkGlow` 默认 0.25，暗场里保证可见；要完全忠实原图就设 0。
- 重建时机：换图/改参数后 `Rebuild()` 是异步的，紧接着读 `GlyphComponents` 会拿到旧数据或空，需等日志完成。

---

## 10. 已知限制

- 纯几何分字是排版启发式，草书连笔、印章、竖排多列混排等极端版式会切不准；草书请用数据资产填「正文列数 + 每列字数」走字数约束切字（见 4.2 末尾），但仍要求同一列各字大小/间距大致均匀。
- 不支持彩色墨迹的「颜色」参与提取（提取只用灰度；颜色只在显示阶段用）。
- 网格运行时生成，不参与距离场/光照烘焙（`bUseAsyncCooking=false`，动态光）。
- 极淡的铅笔字在纸张纹理对比度接近时会被当噪点，需要人工调 `WeakDensityFloor`。
- 没有撤销/缓存：每次 Rebuild 全量重算（提取耗时随像素数增长）。

---

## 11. 引擎版本与 API 假设

源码按 **UE 5.6.1** 编写，使用了：

- `UTexture2D::CreateTransient` + `GetPlatformData()->Mips[0].BulkData.Lock`
  （`GetPlatformData()` 是 UE5.1+ 接口；更早版本是 `PlatformData`）
- `AsyncTask(ENamedThreads::AnyBackgroundHiPriTask, ...)` 与 `TWeakObjectPtr` 回主线程
- `ImageWrapper` 模块的 `DetectImageFormat / CreateImageWrapper / GetRaw(ERGBFormat::BGRA, 8)`
- `ProceduralMeshComponent::CreateMeshSection_LinearColor`

迁移到其他 5.x 小版本一般只需重编；迁移到 4.27 或 5.0 需要改纹理平台数据访问方式。
目标平台假设：Win64 编辑器 + Android/Vulkan（Quest 3），未验证 iOS/主机。

---

## 12. 参考

- 设计与实测记录：[Docs/MR_Calligraphy3D.md](../../Docs/MR_Calligraphy3D.md)
- 工程关键决策 / 默认值 / 踩坑：[Docs/PROJECT_STATE.md](../../Docs/PROJECT_STATE.md)
- 算法原型（Python，逐节对应 C++ 链路）：`Scripts/proto_calli3d.py`
- 材质生成脚本：`Scripts/create_calli3d_ink_material.py`
