// 双目纸面求解：把「左目图 + 右目图」变成「纸面在世界里的 6DoF 位姿 + 米制正视纸面图」。
//
// 前提：两张图是同一时刻左右目拍的，纸面是平的（局部平面假设）。
// 做法：
//   1) 稠密视差（320 长边、15×15 窗口、去均值 SAD、次优/最优 ≥ 1.6）→ 左相机系点云 → RANSAC 平面
//      ⇒ 纸所在平面的 3DoF（法线 + 距离）；
//   2) 左目图里按 HSV（亮而低饱和）取纸的最大连通域 → 凸包；
//   3) 凸包逐点反投影到纸面 → 在纸面二维坐标里做最小外接矩形 ⇒ 纸的真实边长/中心/朝向；
//      （透视下矩形的像是一般四边形，图像里做外接矩形会把对边解成 17.5 vs 27.3 cm）
//   4) 按该位姿把左图重采样成 1:1 米制的正视纸面图，交给现有识别链路。
// 旧版「采集框中心射线 + 掩膜网格搜索」只在第 1) 步失败时兜底。
//
// 坐标系约定（与引擎里的相机一致）：
//   相机局部：+X 前、+Y 右、+Z 上；像素 v 从图像上边缘算起（v=0 是上边）。
//
// 本文件不依赖任何 XR SDK 接口，只是纯 CPU 几何，方便复用。

#pragma once

#include "CoreMinimal.h"

/** 一只眼的冻结帧 + 位姿 + 内参（内参已是「当前采集分辨率」下的像素坐标） */
struct FCalliStereoEyeFrame
{
	TArray<FColor> Pixels;
	int32 Width = 0;
	int32 Height = 0;

	/** 像素坐标下的焦距 (fx, fy) */
	FVector2D FocalLength = FVector2D(1.0f, 1.0f);

	/** 像素坐标下的主点 (cx, cy)，cy 以图像上边缘为 0（已扣掉传感器裁剪偏移） */
	FVector2D PrincipalPoint = FVector2D(0.0f, 0.0f);

	/** 世界坐标下的相机位姿（已经乘过 TrackingToWorld） */
	FVector CameraPositionWorld = FVector::ZeroVector;
	FQuat CameraRotationWorld = FQuat::Identity;

	/** 图像时间戳（秒）；只用于诊断两目是否同帧 */
	double TimestampSeconds = 0.0;

	// ---- 以下仅用于落盘诊断（不参与求解）：核对「相机相对头部的偏移」是否正确 ----
	/** 抓帧时刻的头部世界位姿（PlayerCameraManager 视点） */
	FVector HeadPositionWorld = FVector::ZeroVector;
	FQuat HeadRotationWorld = FQuat::Identity;
	/** 头部本地系下，PICO 外参给出的相机位置：原始值 / 基变换修正后 / 再加人工修正后 */
	FVector RawLocalPos = FVector::ZeroVector;
	FVector FixedLocalPos = FVector::ZeroVector;
	FVector FinalLocalPos = FVector::ZeroVector;
	/** PICO 外参给出的相机朝向（插件转换后、未补基变换） */
	FQuat RawLocalRot = FQuat::Identity;
	/** 相机上报的视场角（度） */
	FVector2D CameraFOV = FVector2D::ZeroVector;

	bool IsValid() const { return Width > 0 && Height > 0 && Pixels.Num() == Width * Height; }
};

/** 求解结果：米制重采样图 + 纸面世界位姿 + 诊断数据 */
struct FCalliPaperSolution
{
	bool bSuccess = false;
	FString Error;

	/** 重采样后的米制正视纸面图（行列顺序与相机图一致：行 0 在上） */
	TArray<FColor> RectifiedPixels;
	int32 RectifiedWidth = 0;
	int32 RectifiedHeight = 0;

	/** 重采样图的物理比例（毫米/像素），同时也是识别链路的尺度来源 */
	float MmPerPixel = 1.0f;

	/**
	 * 纸面在世界里的位姿：
	 *   原点 = 重采样图中心对应的纸面点；
	 *   本 Actor 的局部 +X = 背离观者（纸面法线是 -X）；
	 *   局部 +Y = 图的右方向；局部 +Z = 图的上方向。
	 * 直接把 ACalliScanActor 摆到这个位姿、PaperOffsetCm 设 0，字块就贴在真纸上。
	 */
	FTransform PaperWorld = FTransform::Identity;

	/** 重采样图覆盖的物理尺寸（厘米） */
	float PaperWidthCm = 0.0f;
	float PaperHeightCm = 0.0f;

	/**
	 * 是否真的认出了纸的外轮廓（纸掩膜凸包 ≥ 8 点）。
	 * false 时重采样范围退化成「采集框 footprint」——框里的桌面/键盘/地板会一起被当成纸，
	 * 墨迹识别会把它们认成 3D 字迹（真机实测：框偏出纸面就连桌面纹理一起出字）。
	 * 所以 false 时不要生成字块，只摆面板并提示用户把框收紧到纸上。
	 */
	bool bPaperOutlineFound = false;

	// ---------------- 诊断 ----------------

	/** 纸面到相机的垂直距离（厘米） */
	float PlaneDistanceCm = 0.0f;

	/** 解出的纸面法线（世界坐标，背离相机一侧，等于纸面 Actor 的局部 +X） */
	FVector PlaneNormalWorld = FVector::ZeroVector;

	/** 法线与「世界上方」的夹角（度）。纸平放桌面时应接近 0 或 180 */
	float NormalVsUpDegrees = 0.0f;

	/**
	 * 扳正（重力先验）**之前**法线与「世界下方」的夹角（度）。
	 * -1 表示这一帧没做重力判断（关闭了先验或没走到那一步）。
	 * 平放正常 0~30、贴墙正常 60~120；落在 30~60 之间会被判失败。
	 */
	float PreSnapGravityTiltDeg = -1.0f;

	/** 这一帧是否真的把法线扳正了（用于区分「自由解本来就很准」和「靠扳正救回来的」） */
	bool bGravitySnapped = false;

	/** 两目基线（厘米），由位姿相减得到 */
	float BaselineCm = 0.0f;

	/** 两目图像时间戳差（毫秒） */
	float TimestampDeltaMs = 0.0f;

	/** 对齐得分（NCC × 覆盖率^0.5），正确对齐一般 > 0.6 */
	float MatchScore = 0.0f;
	float MatchCoverage = 0.0f;
	double MatchNCC = 0.0;

	int32 InkPixelsLeft = 0;
	int32 InkPixelsRight = 0;
	int32 MatchSamples = 0;

	/** 平面内点里落在墨迹上的比例（用来排除「把手/桌沿/键盘当纸面」） */
	float InkInlierRatio = 0.0f;

	/** 这一帧是否走通了「稠密视差」主路径（false = 用的角点/掩膜相关兜底解） */
	bool bDenseDisparitySolved = false;

	/** 稠密视差失败的原因（成功时为空）；会写进落盘 meta，方便离线定位 */
	FString DenseDisparityError;

	/**
	 * 深度自检：稠密视差深度与墨迹三角化深度的相对偏差（0.05 = 5%）。
	 * -1 表示这一帧复核不可用（墨迹三角化点不够），不代表通过。
	 */
	float DepthDisagreementRatio = -1.0f;

	/** 深度自检是否通过（复核不可用时无法否决这一帧，Diagnostic 里会注明「不可用」） */
	bool bDepthSelfCheckPassed = false;

	/** 左目采集区域的平均灰度 / 判定出的「纸面亮度」（诊断画面是不是太暗、曝光差多大） */
	float RoiGrayMean = 0.0f;
	float InkPaperLevel = 0.0f;

	/** 重采样后落在左目画面内的像素比例（太低说明平面把纸放到了画面外） */
	float RectValidRatio = 1.0f;

	float SolveSeconds = 0.0f;

	/** 一句话总结（会打进日志） */
	FString Diagnostic;
};

/** 纸面求解的可调参数（全部有默认值；暴露出来是为了真机上调效果，不用改代码重编） */
struct FCalliPaperSolveOptions
{
	/**
	 * 纸平放在桌面时勾上：法线会归正到世界下方，偏差超过 12° 直接判失败。
	 * 纸竖着举在手里时关掉。
	 */
	bool bUseGravityPrior = true;

	/**
	 * 纸掩膜硬裁剪（A1）：把「纸轮廓凸包以外」的像素在重采样图里填成纸色，不参与墨迹识别。
	 * 这是「键盘/桌边被识别成 3D 字迹」的第一道、也是最有效的一道闸门。
	 */
	bool bUsePaperMask = true;

	/** 纸掩膜向外扩多少厘米（凸包略小于真实纸边，留一点余量；太大又会带回桌边） */
	float PaperMaskDilateCm = 0.2f;

	/** 纸连通域的最小像素数（工作分辨率 320 长边下）；低于这个值不算候选纸 */
	int32 PaperMinComponentPixels = 800;

	/** 纸候选的最大长宽比；超过就认为不是纸（键盘/长条桌边/白墙的细长投影） */
	float PaperMaxAspect = 4.0f;

	/**
	 * 是否优先选「不贴画面边界」的候选。
	 * 白墙、大面积亮桌面通常一直延伸到画面之外（bbox 贴边），纸一般完整落在画面里。
	 * 只有在没有内部候选时才回退到贴边的那个。
	 */
	bool bPreferInnerComponent = true;

	/** 是否把纸候选的筛选过程打进诊断日志（调门限时打开） */
	bool bLogPaperCandidates = true;

	/**
	 * 以墨为锚（默认开）：识别区域 = 墨点凸包（+ 余量），纸边完全不参与。
	 * 「墨比周围暗」是同一幅图内部的相对关系，和曝光/环境光/纸本身是什么颜色都无关；
	 * 而「纸是什么颜色」在真机上会被头显阴影改掉（实测纸 V≈0.24 反而比地板 V≈0.50 暗），
	 * 纸掩膜必然选错。关掉就退回旧的纸轮廓路径（光照一变就会选到地板/桌面）。
	 */
	bool bUseInkAnchoredRegion = true;

	/** 墨点包围盒外扩比例（相对长边），避免贴边的笔画被切掉 */
	float InkRegionPadRatio = 0.10f;

	/**
	 * 识别区域 = 视野内**全部**墨迹（A 方案，默认关）。
	 *
	 * 开了就不做「挑一块最像字的墨簇」这一步：区域只随玩家视野变，不随算法挑哪块变。
	 * 真机实录：挑块 + 合并仍然让纸面在 5.5~70.3cm 之间跳，字高中位数跟着跳 3 倍，
	 * 所有尺寸阈值时松时紧；全量墨迹没有「挑」这个自由度，区域才稳定。
	 */
	bool bInkRegionUseAllClusters = false;

	/**
	 * 把「离字迹块不远」的墨簇并进识别区域（默认开）。
	 *
	 * 真机 2.log：同一张纸的识别区域在 5.8~60.7cm 之间乱跳，因为 SelectGlyphCluster
	 * 只选中了其中一列/一块；同一页的列间距只有 1~2cm。合并之后整页字迹算一个区域，
	 * 纸面尺度在帧之间才稳定（去重、字块大小、位置全都依赖这一点）。
	 */
	bool bMergeInkClusters = true;

	/** 合并间距（厘米）：离当前区域包围盒不超过这个距离的墨簇并进来 */
	float InkClusterMergeGapCm = 2.5f;

	/**
	 * 合并后包围盒面积最多涨到原来的几倍；超了当作并进了杂物，放弃合并。
	 *
	 * 12 而不是 4：从「一列字」并到「整页字」，包围盒面积涨 7~8 倍是**正常且想要的**
	 * （2.log 实录：22 次合并有 21 次因为 7~8 倍被这个阈值退回，区域一直停在 6~8cm）。
	 */
	float InkClusterMergeMaxAreaRatio = 12.0f;

	/**
	 * A2 字迹性评分：墨判据是局部的，地砖缝/木桌纹理/键盘缝也会被判成墨，
	 * 所以「最密的那块墨」还要再问一句「它像不像字」（填充率/长宽比/物理尺寸/连通块数）。
	 * 关掉 = 只挑最密的墨块，不做字迹性判断（用来做 A/B 对比）。
	 */
	bool bEnableGlyphnessFilter = true;

	/** 字迹性分数下限（0~1）；低于它这一帧就不出字 */
	float GlyphnessMinScore = 0.55f;

	// ========================================================================
	// 物理合理性范围（原先是 .cpp 里的 constexpr，真机上换纸张/换场景必须能调，
	// 所以全部搬到这里；Actor 侧再用 UPROPERTY 暴露到细节面板）
	// ========================================================================

	/** 解出的平面到相机距离允许范围（厘米）。太小是贴脸噪点，太大说明错配（墙纸 1 m 内都算正常） */
	float MinPlaneDistanceCm = 15.0f;
	float MaxPlaneDistanceCm = 120.0f;

	/**
	 * 稠密视差搜索对应的深度范围（厘米）：搜索窗口按「最近 DisparityMinDepthCm、最远 DisparityMaxDepthCm」换算。
	 * 近距离桌面/手持场景可把最近距离调小（视差窗口变大、变慢）；远墙场景把最远距离调大。
	 */
	float DisparityMinDepthCm = 12.0f;
	float DisparityMaxDepthCm = 110.0f;

	/**
	 * 三角化/视差的原始深度过滤器（厘米）。
	 * 它是「进入 RANSAC 之前」的粗筛，应比 MinPlaneDistanceCm~MaxPlaneDistanceCm 略宽，
	 * 否则好点会被提前丢掉。默认 8~130。
	 */
	float MinRawDepthCm = 8.0f;
	float MaxRawDepthCm = 130.0f;

	/** 解出的「纸/识别区域」边长允许范围（厘米）。A4 短边 21、长边 29.7，都落在 8~75 内 */
	float MinPaperSizeCm = 8.0f;
	float MaxPaperSizeCm = 75.0f;

	/** 识别区域长宽比允许范围（短边/长边）。纸接近 1:1，一行字会细长，用墨锚模式时看下面那组 */
	float MinPaperAspect = 0.3f;
	float MaxPaperAspect = 3.0f;

	/** 墨锚模式下的识别区域边长下限（厘米）：一块字最小 2~3 cm，不再要求它长得像一整张纸 */
	float MinInkRegionCm = 2.0f;

	/** 墨锚模式下的识别区域长宽比允许范围（短边/长边）：一行字可能 1:6 以上 */
	float MinInkRegionAspect = 0.15f;
	float MaxInkRegionAspect = 6.0f;

	/** 重采样后落在左目画面内的像素比例下限；低于它说明平面把纸放到了画面外 */
	float MinRectValidRatio = 0.55f;

	/**
	 * 视场合理性上限的硬下限（厘米）。
	 * 双目 passthrough 的竖直视场很窄，低头看 A4/A3 时纸的上下沿天然在视场外，
	 * 所以「识别区域不能超过该距离的视场」这条判据要有一个不随距离缩小的兜底值。
	 */
	float MinViewportRegionCm = 40.0f;

	/** 视场合理性上限的放大余量（比例，0.10 = 放宽 10%），抵消斜视估计与相机模型误差 */
	float ViewportMarginRatio = 0.10f;

	/** 视线与纸法线夹角的余弦下限（0.45 ≈ 63°）：斜得太狠时 1/cos 会爆炸，用它封顶 */
	float MinViewCos = 0.45f;

	/**
	 * 重力先验是否「真的把法线扳正」。
	 * true（默认）：平放时法线扳成世界下方、贴墙时抹掉世界 Up 分量，纸面/准星才贴得平；
	 * false：只做「倾角是否落在平放/贴墙区间」的合法性判断，不修改解出的法线（用于排查「扳正反而贴不上」）。
	 */
	bool bSnapPlaneNormalToGravity = true;

	/** 平放判据：法线与「世界下方」夹角 ≤ 该值（度）。桌面场景常用 30 */
	float FlatMaxTiltDeg = 30.0f;

	/** 贴墙判据下限：法线与「世界下方」夹角 ≥ 该值（度） */
	float VerticalMinTiltDeg = 60.0f;

	/** 贴墙判据上限：法线与「世界下方」夹角 ≤ 该值（度），超过说明纸面朝上了 */
	float VerticalMaxTiltDeg = 120.0f;

	/** 双目/角点匹配的最低对齐分数；低于它认为这一帧没有可信平面 */
	float MinMatchScore = 0.35f;

	/** 粗掩膜里墨迹像素的最少数量（320 长边工作分辨率）；低于它认为没拍到字 */
	int32 MinInkSamples = 150;

	// ========================================================================
	// 假成功闸门（都在「发布纸面」之前生效）
	// ========================================================================

	/**
	 * 稠密视差主路径也要求两目都有墨迹。
	 * 没有墨 = 这一帧根本没有可识别内容（真机上「对准空白桌面也识别成功」就是这一条缺失），
	 * 不发布纸面。关掉只在「只解纸面、不认字」的特殊调试场景有意义。
	 */
	bool bRequireInkForDisparitySolve = true;

	/** 两目墨迹互相关（NCC）下限：≈0 说明两目没看到同一块纸，或掩膜全空 */
	float MinMatchNCC = 0.15f;

	/** 两目墨迹覆盖率下限（左目墨点能投到右目画面内的比例）：≈0 说明投到了画面外 */
	float MinMatchCoverage = 0.20f;

	/**
	 * 平面内点中「落在墨迹上」的最低比例。
	 * 手、桌沿、键盘缝这些暗纹理也能拟合出残差很小的平面，但它们不在墨迹掩膜上；
	 * 但纸面上的**纹理（纤维/格线）内点本来就比笔画多**，真机实测墨迹内点占比只有几个百分点，
	 * 门槛设太高（15%）会把正确的稠密视差解误杀、整帧退回兜底解。这里只挡「完全没有墨」的平面。
	 */
	float MinInkInlierRatio = 0.05f;

	/**
	 * 深度自检：稠密视差深度与墨迹三角化深度的最大相对偏差（0.05 = 5%）。
	 * 两路都是独立估计（块匹配 vs 逐点 NCC 三角化），差得多说明内参/基线/相对旋转
	 * 或平面本身有系统性错误 —— 这时宁可不发布，也不要让准星/字迹整体浮空。
	 */
	float MaxDepthDisagreementRatio = 0.05f;
};

namespace CalliStereoPaper
{
	/**
	 * 双目同帧纸面求解。
	 * RoiMinUV / RoiMaxUV：搜索区域（归一化 u/v，v=0 是图像上边）。
	 *   注意：这是「找纸」的搜索范围，不是「识别墨迹」的范围——识别只发生在纸面重采样图上。
	 *   不想要选框限制时传 (0,0)~(1,1) 即可。
	 * Options：见 FCalliPaperSolveOptions。
	 * 返回 false 时 Out.Error 里是原因，调用方应退回「相机前方固定距离」的老路径。
	 */
	bool Solve(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
		const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV, FCalliPaperSolution& Out,
		const FCalliPaperSolveOptions& Options);

	/** 兼容旧调用：只关心重力先验，其余用默认值 */
	bool Solve(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
		const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV, FCalliPaperSolution& Out,
		bool bUseGravityPrior = true);
}
