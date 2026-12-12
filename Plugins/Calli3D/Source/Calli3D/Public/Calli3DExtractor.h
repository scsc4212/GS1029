#pragma once

#include "CoreMinimal.h"
#include "Calli3DTypes.h"

/**
 * 书法图片 -> 笔画遮罩 -> 字块。
 *
 * 算法链路（与 Scripts/proto_calli3d.py 逐节对应，实测结论见 Docs/MR_Calligraphy3D.md）：
 *   1. 粗估笔画宽度 w（与极性无关）
 *   2. 由 w 推导 灰度闭运算核 / Sauvola 窗口（§4.11）
 *   3. 双极性各跑一遍全链路 + 质量评分竞速（四角法/直方图法都已实测失败）
 *   4. 中值 + 开重建去噪 + 连通域面积过滤
 *   5. 连通域聚类分字（§4.10；XY-cut 只作兜底）
 */
class CALLI3D_API FCalliExtractor
{
public:
	/**
	 * 读磁盘图片（PNG/JPG）为灰度图，长边超过 MaxSide 时按面积平均缩小。
	 * OutColor 非空时额外输出一份同尺寸彩色图（和灰度图用同一套缩放参数），用于原样显示。
	 */
	static bool LoadGrayImage(const FString& InPath, int32 MaxSide, FCalliGrayImage& Out, FString& OutError,
		FCalliColorImage* OutColor = nullptr);

	/** 主入口 */
	static bool Extract(const FCalliGrayImage& In, const FCalliExtractParams& Params, FCalliExtractResult& Out);

	/**
	 * 取某个字块的局部密度场（0..1），四周不额外留白。
	 * 用连续密度而不是 0/1 遮罩，是为了让几何能在「低于二值阈值」的淡墨笔锋处接着长。
	 * 若该框与 Result.Glyphs 里其它框相交，重叠区域按「离各自中心更近」裁决唯一归属，
	 * 非本字的像素密度清零 —— 保证同一笔只会被一个字块建模（逐字交互的前提）。
	 */
	static void ExtractGlyphDensity(
		const FCalliExtractResult& Result,
		const FCalliGlyphBox& Box,
		int32 GlyphIndex,
		TArray<float>& OutDensity,
		int32& OutWidth,
		int32& OutHeight);
};
