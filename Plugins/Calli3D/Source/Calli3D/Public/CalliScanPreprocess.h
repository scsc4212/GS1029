#pragma once

#include "CoreMinimal.h"
#include "Calli3DTypes.h"

/**
 * 去掉纸张上印的网格 / 分割线（朱丝栏、田字格、横线稿纸等）。
 *
 * 作为「提取之前」的独立前置步骤：输入灰度图 + 彩色图，就地填平线像素后
 * 再交给 FCalliExtractor::Extract，**不改动提取/分字本身的任何逻辑**。
 *
 * 判定不依赖线的颜色（黑、红、蓝、灰都能处理），只看形态：
 *   1. 沿某个方向足够长（占图高/图宽的比例）—— 格线贯穿整页，字内笔画不会；
 *   2. 足够细（距离变换半径小）—— 印刷线通常 1~3px，毛笔笔画明显更粗；
 *   3. 长条在横向允许 ±1px 抖动，所以照片斜着拍（线不轴对齐）也能检测到。
 * 颜色只用于「墨迹候选」的补充判据（某个通道比纸暗很多也算墨），不参与线的判定
 * —— 所以线是黑色、红色、蓝色都不会失效。
 */
struct FCalliRulingLineParams
{
	/** 是否处理竖线（竖排稿纸、朱丝栏主要是竖线） */
	bool bRemoveVertical = true;

	/** 是否处理横线（横线稿纸、上下边框） */
	bool bRemoveHorizontal = true;

	/**
	 * 线的最短长度 = 该比例 × 图高（竖线）/ 图宽（横线）。
	 *
	 * 为什么不能太小：毛笔笔画虽然又细又直，但单笔长度最多也就是一个字高（约 40px），
	 * 所以只要「线长」明显大于字高，就不会把笔画当线删掉。
	 * 为什么不能太大：照片里字压在线上会把线打断成几段，每段的长度远小于整页高度
	 * （实测 a1.jpg 的字压线后单段只剩 60~120px），要求贯穿全页反而一段都抓不到。
	 * 调大：更安全，只处理大片连续的线；调小：能抓到被字压断的短段，但越小越容易误伤长笔画。
	 */
	float MinLengthRatio = 0.30f;

	/** 最短长度的像素下限，避免小图上比例值过小 */
	int32 MinLengthPixels = 24;

	/**
	 * 线的最粗宽度（像素）。距离变换半径 <= 该值的一半才算"线"。
	 * 印刷线一般 1~3；调大能处理较粗的分割线，但可能开始吃掉细笔画。默认 3。
	 */
	float MaxThicknessPixels = 3.f;

	/** 填平时向两侧寻找纸色的最大搜索半径（像素） */
	int32 FillRadiusPixels = 4;

	/**
	 * 容许的最大倾斜角（度）。
	 *
	 * 手机/头显拍下来的纸基本都是斜的，格线在图像里不会正好竖直/水平。
	 * 内部会按 ±该角度生成一组斜方向，分别做「长细游程」，所以倾斜的线照样能被判定。
	 * 调大：能处理更斜的纸（代价是方向变多、耗时略增，也更容易把斜向长长的笔画算进去）；
	 * 调小：更保守。经验范围 10~30，默认 25。
	 */
	float MaxTiltDegrees = 25.f;
};

/**
 * 「墨色先验」参数：只保留黑 / 深灰墨迹，彩色分隔线、彩色标记按纸色屏蔽。
 *
 * 判定只用同一幅图内部的统计量：
 *   - 纸色彩度 = 亮像素（亮度 ≥ 分位阈值）的彩度中位数；
 *   - 像素彩度比纸色高出容差 → 判为非墨色，向纸色亮度插值。
 * 不依赖具体纸张颜色、字号或绝对像素尺寸，换纸、换字号、换光照都不需要改参数。
 */
struct FCalliInkColorParams
{
	/**
	 * 彩度容差 = 该比例 × 满量程 255。默认 0.12 ≈ 30 个色阶。
	 * 调小：更多彩色像素被屏蔽（可能误伤带轻微色偏的黑墨）；调大：更保守。
	 */
	float ChromaTolerance = 0.12f;

	/** 屏蔽强度 0..1：0 = 不处理，1 = 非墨色像素完全变成纸色亮度 */
	float Strength = 1.0f;

	/** 判定「亮像素」的亮度分位（相对整幅图），用于估计纸色；默认 0.60 */
	float PaperLumaPercentile = 0.60f;
};

namespace CalliScanPreprocess
{
	/**
	 * 就地抹掉 Gray / Color 上的格线像素（用邻近纸色填充）。
	 *
	 * @param Gray    灰度图（0..255），会被就地修改
	 * @param Color   彩色图（与 Gray 同尺寸），会被就地修改；无效时只处理灰度
	 * @param Params  参数
	 * @param OutDiagnostic 可选诊断信息（线像素占比、估算线数）
	 * @return 被填掉的像素占全图的比例（0..1）；没有检测到线时返回 0
	 */
	float RemoveRulingLines(
		FCalliGrayImage& Gray,
		FCalliColorImage& Color,
		const FCalliRulingLineParams& Params,
		FString* OutDiagnostic = nullptr);

	/**
	 * 就地屏蔽非墨色像素（彩色分隔线、彩色标记等），只保留低彩度的墨迹。
	 *
	 * 必须放在「彩色图 → 灰度图」之前调用：它只改 RGB、保留 Alpha，
	 * 灰度图随后由屏蔽后的彩色图转换得到。
	 *
	 * @param Color 彩色图（会被就地修改）
	 * @param Params 墨色先验参数
	 * @param OutDiagnostic 可选诊断信息
	 * @return 被屏蔽（权重 > 0.5）的像素占全图比例（0..1）
	 */
	float SuppressNonInkColors(
		FCalliColorImage& Color,
		const FCalliInkColorParams& Params,
		FString* OutDiagnostic = nullptr);
}
