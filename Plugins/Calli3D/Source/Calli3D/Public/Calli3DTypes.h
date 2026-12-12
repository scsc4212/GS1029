#pragma once

#include "CoreMinimal.h"

/**
 * 灰度图（行优先，0..255）。
 * 提取链路的所有中间结果都用它传递，方便在编辑器里逐步比对。
 */
struct FCalliGrayImage
{
	int32 Width = 0;
	int32 Height = 0;
	TArray<float> Data;

	bool IsValid() const { return Width > 0 && Height > 0 && Data.Num() == Width * Height; }
};

/**
 * 彩色图（行优先，BGRA）。
 * 只用于「显示原图」：提取链路仍然只吃灰度图；彩色图与灰度图同尺寸、同像素坐标，
 * 所以字块 UV、字块 bbox 和平面贴图能直接对上。
 */
struct FCalliColorImage
{
	int32 Width = 0;
	int32 Height = 0;
	TArray<FColor> Data;

	bool IsValid() const { return Width > 0 && Height > 0 && Data.Num() == Width * Height; }
};

/** 分出来的单个字块（像素坐标，[X0,X1) / [Y0,Y1)） */
struct FCalliGlyphBox
{
	int32 X0 = 0;
	int32 Y0 = 0;
	int32 X1 = 0;
	int32 Y1 = 0;

	int32 Width() const { return X1 - X0; }
	int32 Height() const { return Y1 - Y0; }
	int32 Area() const { return Width() * Height(); }
	float CenterX() const { return 0.5f * (X0 + X1); }
	float CenterY() const { return 0.5f * (Y0 + Y1); }
};

/**
 * 提取参数。
 * 默认值对应 Docs/MR_Calligraphy3D.md §4.11 的实测结论：
 * 核大小默认随笔画宽度自动放大，否则粗笔画会被判成背景（只剩描边）。
 */
struct FCalliExtractParams
{
	/** true：按粗估笔画宽度推导闭运算核与 Sauvola 窗口（推荐，见 §4.11） */
	bool bAutoKernelSize = true;
	int32 ClosingKernel = 15;
	int32 SauvolaWindow = 31;
	float SauvolaK = 0.2f;

	/**
	 * 淡墨生长半径 = 该系数 × 实测笔画宽（像素）。
	 *
	 * 密度场在遮罩之外还保留一圈「淡墨容差区」：只要像素比纸暗得够多
	 * （>= WeakDensityFloor）且离确认墨迹不超过这个半径，就算真笔迹；
	 * 纸纹噪点虽然也可能比纸暗，但通常够不到这条线的密度，因此不会被带出来。
	 * 调大能救更远的枯笔/飞白，但过大时纸纹噪点会从几何里冒出来。
	 * 字块 bbox 也用这个半径外扩，保证淡墨尾巴有地方长。
	 */
	float DensitySpillRatio = 4.0f;

	/**
	 * 淡墨密度下限（无量纲，0..1）：密度场里「淡墨容差区」的准入线。
	 * Depth 已经按本图墨色深度归一，所以这是相对量，换图不用改；
	 * 调小能救更淡的笔迹，但会开始吃进纸纹。
	 */
	float WeakDensityFloor = 0.07f;

	/**
	 * 密度场背景核 = 该系数 × 实测笔画宽。
	 *
	 * 背景是「灰度膨胀（取窗口最亮值）」估出来的：窗口比最粗的笔画还宽，窗口里总能摸到纸面，
	 * 所以墨不会把背景带暗。这个值必须大于「最粗笔画」，否则浓墨会被当成背景、
	 * 贴在墨边的淡墨也会跟着被抹平（调低阈值完全没反应）。
	 */
	float DensityBgKernelRatio = 8.0f;

	/**
	 * 连通域面积过滤。两个阈值都挂在实测尺度上，换图不用改数：
	 *   下限 = MinBlobStrokeSquares × w²（w = 实测笔画宽），低于它的当噪点删掉；
	 *   上限 = MaxBlobCoverage × 全图像素，只有极性判反、几乎全黑时才触发。
	 */
	float MinBlobStrokeSquares = 0.25f;
	float MaxBlobCoverage = 0.5f;

	/** false 时走双极性竞速自动判定；true 时按 bInvertImage 强制 */
	bool bForcePolarity = false;
	bool bInvertImage = false;

	/** true：连通域聚类分字（主方案）；false：递归 XY-cut（兜底） */
	bool bUseConnectedCluster = true;
	int32 MinGapPixels = 3;

	/**
	 * 连通域聚类的「字内合并」间隙 = 该比例 × 连通域宽度中位数。
	 *
	 * 间隙小于它的两个连通域算同一个字的笔画；大于它的保持分开。
	 * 调大容易把并排相邻的字并成一个（米字格相邻字间隙约 0.15~0.35 字宽）；
	 * 调小会把「明」这类左右结构劈成两个字块。实测 0.12~0.18 兼顾两边。
	 */
	float ClusterMergeGapRatio = 0.20f;

	/** 最多保留多少个字块（按面积从大到小截断） */
	int32 MaxGlyphs = 64;

	/**
	 * 字块去重阈值（无量纲，0..1）：按面积从大到小保留，
	 * 某字块里「还没被已保留字块覆盖到的墨量」低于这个比例 × 自身墨量时，判为重复块丢弃。
	 *
	 * 它只看「有没有自己的墨」，不看框的大小/位置，所以独立偏旁不会因为框小被误删；
	 * 丢弃的块其笔迹一定已经完整落在更大的框里（会被那个框建模），画面不会缺笔。
	 * 0 = 不去重；调大更激进。
	 */
	float GlyphDedupMinNovelRatio = 0.15f;

	/**
	 * 同一字的碎片合并：提取结束后，把「本该是一个字、却被拆成好几块」的框并回一个框。
	 *
	 * 为什么要它：连通域分字只看墨迹有没有连上。像「明」的「日」和「月」这种左右结构的字，
	 * 两半之间没连上，就会被拆成两个字块 —— 3D 化后变成两个组件、两块遮挡面片，
	 * 和「一个字一个组件」的交互前提冲突。
	 *
	 * 判据全部挂在同一列的字块尺寸上（不针对某张图）：
	 *   - 两块在「字与字之间」的方向上必须有明显重叠（说明它们并排，不是上下两个字）；
	 *   - 「并排方向」上的间隙 ≤ FragmentMergeGapRatio × 该列中位字宽；
	 *   - 合并后的框不超过 FragmentMergeMaxSizeRatio × 该列中位字宽/字高；
	 *   - 特别小的碎笔（两个方向都远小于中位字块）允许「贴上去」再放宽一点间隙。
	 */
	bool bMergeGlyphFragments = true;

	/**
	 * 排版方向：true = 竖排（字与字沿 Y 排开），false = 横排（沿 X 排开）。
	 * 碎片合并按这个方向决定「哪个轴是并排、哪个轴是排开」，所以必须和 Actor 上的
	 * bVerticalTextLayout 一致 —— 它不能从图片长宽比猜（横构图也可能写竖排）。
	 */
	bool bVerticalTextLayout = true;

	/**
	 * 并排方向允许的最大间隙 = 该系数 × 该列中位字块宽。
	 * 调大能把分得更开的偏旁并回来，但过大会开始吃掉相邻列的字。
	 * 0 = 只合并有接触（间隙为 0）的碎片。
	 */
	float FragmentMergeGapRatio = 0.35f;

	/**
	 * 合并后框的尺寸上限 = 该系数 × 该列中位字块尺寸。
	 * 它同时是「防止把上下相邻两个字并成一个」的闸门：两个字叠起来高度约 2 倍中位字高，
	 * 超过这个系数就拒绝合并。调大更容易并碎块，调小更保守。
	 */
	float FragmentMergeMaxSizeRatio = 1.6f;

	/**
	 * 小笔画救回时，「并排方向」允许的最大空隙 = 该系数 × 中位字高。
	 *
	 * 救回的意义：被尺寸过滤掉的小块（如「小」右边那一点）如果离某个保留字块足够近，
	 * 就并进那个字块，否则那一笔永远进不了建模。
	 *
	 * 为什么要单独限一个并排方向的上限：救回原本只比「到最近字块的距离」，
	 * 而夹在正文列右侧的小字标题（如「王湾 / 次北固山下」）离正文边缘往往只有 0.25 字高，
	 * 会被吸进正文列最边上的那个字，把 bbox 撑宽到隔壁列，导致分列时两列被并成一列。
	 *
	 * 调大：更容易救回离得远的散笔，但会重新开始吃隔壁列的小字；
	 * 调小：更保守（宁可丢一个远点的小笔画，也不跨列）。一般保持 0.12~0.20。
	 */
	float SmallStrokeAdoptPerpRatio = 0.15f;

	/**
	 * 正文列数 / 每列字数（来自数据资产；任一为 0 = 不启用）。
	 *
	 * 启用后，几何聚出的「中间正文列」会被强制切成「每列字数」个字块：
	 * 先按列内墨迹的投影找每行的墨量，再在「均匀位置附近墨最薄的那一行」下刀。
	 * 这样不依赖字与字之间有没有空白 —— 连笔的草书也能一个字一个组件。
	 *
	 * 列检测本身也走「沿并排轴的墨量投影」而不是字块 bbox 重叠，再用这两个数字对账：
	 * 数量不符时，少了就在最宽列带的墨量谷底处二分，多了就合并间隙最小的一对列带。
	 * 期望总列数 = 正文列数，或正文列数 + 2（多出最右标题列与最左署名列）。
	 */
	int32 BodyColumnCount = 0;
	int32 CharactersPerColumn = 0;
};

struct FCalliExtractStats
{
	float ForegroundRatio = 0.f;
	int32 ComponentCount = 0;
	int32 BigComponentCount = 0;
	float MeanBBoxLongSide = 0.f;
	float ContrastStrength = 0.f;
	float Score = 0.f;
};

struct FCalliExtractResult
{
	bool bSuccess = false;
	bool bInverted = false;

	int32 Width = 0;
	int32 Height = 0;

	/** 粗估笔画宽度（像素），核大小由它推导 */
	float StrokeWidthPx = 0.f;

	/** 中位字高（像素），由最终字块 bbox 高度取中位数 */
	float GlyphHeightPx = 0.f;

	/** 无量纲尺度比 ρ = 笔画宽 / 字高（正常 0.06~0.12，越小笔画越细） */
	float StrokeHeightRatio = 0.f;

	int32 ClosingKernel = 15;
	int32 SauvolaWindow = 31;

	FCalliExtractStats Stats;

	/** W*H，0=背景 1=笔画 */
	TArray<uint8> Mask;

	/**
	 * W*H，墨迹密度场 0..1（0 = 纸，1 = 实墨）。
	 * 定义：Density = clamp((170 - Norm) / Depth, 0, 1)，
	 * 其中 Norm 是按局部背景归一后的灰度（纸面恒为 170），
	 * Depth = 170 - 遮罩内 Norm 的 P10（本图实测的实墨深度）。
	 * 淡墨笔锋在二值遮罩里是 0，在这里仍是 0.2~0.5，几何按低阈值取等值线就能把它留住。
	 */
	TArray<float> Density;

	/** 分字结果 */
	TArray<FCalliGlyphBox> Glyphs;

	/**
	 * 与 Glyphs 一一对应的「列号」（同一列的字块列号相同，编号本身无顺序含义）。
	 * 由墨量投影列带决定，Actor 建列时直接用，不再按 bbox 重叠重聚
	 * —— 重聚会让「一个宽框越过隔壁列」把两列并成一列。
	 * 为空表示提取阶段没给出（Actor 会退回按 bbox 重叠自行聚类）。
	 */
	TArray<int32> GlyphColumns;

	FString Diagnostic;
};
