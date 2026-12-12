#pragma once

#include "CoreMinimal.h"
#include "Calli3DTypes.h"

/**
 * 单字密度场 -> 低面数挤出网格（2.5D 挤出，拓扑参考 UE Text3D）。
 *
 * 拓扑：
 *   1. 密度场按 OutlineDensity 取等值线（Marching Squares，亚像素、只接受真正闭合的环）；
 *   2. 轮廓做拉普拉斯平滑 + Douglas–Peucker 简化，容差自适应，直到总点数不超过预算；
 *   3. 每个环沿「朝墨迹内部」的法线偏移一个倒角半径，得到正面轮廓；
 *   4. 正面用内环、背面用原环各做一次约束三角剖分 —— 平面不需要内部顶点，
 *      所以不会出现旧方案那种横跨笔画、插值法线乱跳的细长三角形；
 *   5. 外环到内环之间生成竖直侧壁 + 一圈斜倒角，正面/背面/侧壁全封闭；
 *   6. 法线按剖面解析给出（正面 -X、背面 +X、侧壁沿 2D 外法线、倒角过渡），
 *      不再用面积加权，彻底消除旧版的斜向明暗带与分辨率接缝。
 *
 * 面数 ≈ 6~8 × 轮廓点数，与墨水面积无关；典型每字 80~150 点 -> 500~1200 面。
 * 几何只负责「形状」，墨色/飞白/浓淡交给字块材质贴源图，不再烘进高度。
 *
 * 局部坐标：X = 厚度（-X 朝观察者），Y = 右，Z = 上，单位 = 源图像素。
 */
struct FCalliMeshParams
{
	/**
	 * 所有比例都乘「这个字自己实测出来的笔画宽」，
	 * 不依赖提取阶段的粗估值（粗估会被纸面亮度带偏），换图不用调参。
	 */

	/** 字块总厚度 = 实测笔画宽 × 该比例；1.0 = 默认（厚度等于笔画宽），0.3 ≈ 薄墨片 */
	float ReliefHeightRatio = 1.0f;
	/** 最小厚度 = 实测笔画宽 × 该比例（防止极细笔画厚度为 0）；一般不需要动 */
	float BaseThicknessRatio = 0.1f;
	/** 浮雕肩宽 = 实测笔画宽 × 该比例，决定笔画横截面圆弧铺开的宽度（仅 BuildMrRelief 使用） */
	float ReliefWidthRatio = 1.0f;

	/**
	 * 倒角半径 = 实测笔画宽 × 该比例，再夹到总厚度的 45% 以内。
	 * 0 = 直角边（默认；实时识别用，避免细笔画的内缩环自交后把空白挤死）；
	 * 0.15 = 细圆边，适合轮廓干净、笔画较粗的图。
	 */
	float EdgeRoundRatio = 0.0f;

	/** 整字穹顶高度 = 该比例 × 字块高（像素），从字中心向边缘平滑衰减（仅 BuildMrRelief 使用） */
	float DomeHeightRatio = 0.0f;

	/**
	 * 边缘平滑半径 = 实测笔画宽 × 该比例（高斯）。
	 * 密度场本来就是连续的，这里只是压掉像素级噪点、让等值线更顺；
	 * 半径越大，等值线越顺但淡墨笔锋会被稀释掉一点。0.3 ≈ 默认。
	 */
	float EdgeSmoothRatio = 0.3f;

	/**
	 * 密度轮廓阈值：在密度场上取「该值的等值线」作为字形边缘。
	 * 0.05 = 默认 —— 保留飞白、枯笔和细收笔（不要调高）；
	 * 调大轮廓会收紧、面数更省，但细笔锋会整段消失。
	 */
	float OutlineDensity = 0.05f;

	/** 密度→高度曲线的指数（仅 BuildMrRelief 使用）：>1 淡墨更平，1 = 线性 */
	float DensityHeightGamma = 1.0f;
	/** 淡墨处保留的最小高度比例 0..1（仅 BuildMrRelief 使用）：0.15 = 飞白处不完全塌到纸面 */
	float MinDensityHeightFactor = 0.15f;
	/** 旧版密度归一化分位；当前几何不再烘入密度，保留字段兼容 Actor 属性 */
	float DensityNormPercentile = 0.9f;

	/**
	 * 每字三角面预算。Build：轮廓点数上限 = 预算 / 7（夹 24~360），
	 * 一个轮廓点约 6~8 个三角面，超预算时加大简化容差；
	 * BuildMrRelief：轮廓点上限 = 预算 / 8（夹 32~360），超预算时加大内部采样步长。
	 */
	int32 TriangleBudget = 20000;
	/**
	 * BuildMrRelief 内部采样步长上限（像素）。默认 3。
	 * 步长从 round(笔画宽×0.75) 起，面数超预算时逐级翻倍，但不超过该上限；
	 * 上限越小剪影越细，面数越多。图片路径（Build）不使用。
	 */
	int32 MaxSampleStep = 3;

	/** 旧版逐像素网格步长参数；当前拓扑不使用，保留字段兼容 Actor 属性 */
	int32 PixelStep = 0;
	/** 旧版「每笔至少几格」参数；当前拓扑不使用，保留字段兼容 Actor 属性 */
	int32 MinCellsPerStroke = 3;
};

struct FCalliMeshData
{
	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;

	int32 PixelStep = 1;
	/** 这个字实测出来的笔画宽（像素）；浮雕厚度、肩宽、步长上限都由它推出 */
	float StrokeWidthPx = 1.f;

	void Reset()
	{
		Vertices.Reset();
		Triangles.Reset();
		Normals.Reset();
		UVs.Reset();
		PixelStep = 1;
		StrokeWidthPx = 1.f;
	}
};

class CALLI3D_API FCalliMeshBuilder
{
public:
	/**
	 * Density = 0..1 连续墨迹密度场（见 FCalliExtractResult::Density）。
	 * 返回 false 表示这个字在阈值以上没有墨迹 / 退化。
	 */
	static bool Build(const TArray<float>& Density, int32 W, int32 H, const FCalliMeshParams& Params, FCalliMeshData& Out);

	/**
	 * MR 实时字块专用：轮廓 + 内部高度采样（方案 B，混合浮雕）。
	 *
	 * 与 Build 的区别：
	 *   - 轮廓仍来自 OutlineDensity 等值线，保留飞白/孔洞/细笔画；
	 *   - 轮廓内部按步长补采样点，用「基础厚度 + 笔画圆弧 + 整字穹顶 + 密度」求高度；
	 *   - 不生成垂直侧壁/倒角，正/背面在轮廓线上以高度 0 闭合，避免细笔画内缩自交；
	 *   - 面数由内部采样步长和 TriangleBudget 控制，典型每字 800~2000 面。
	 *
	 * 只由 ACalliScanActor 的 MR 实时路径（bUseMrRelief=true）调用；
	 * 插件图片识别路径继续用 Build，互不影响。
	 */
	static bool BuildMrRelief(const TArray<float>& Density, int32 W, int32 H,
		const FCalliMeshParams& Params, FCalliMeshData& Out);
};
