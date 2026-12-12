// 书法 3D 化插件：贴纸（把 3D 字迹贴到真实墙面/天花板）的数据类型
//
// 设计意图：
//   - 这里只放**与平台无关**的数据（纯 UE 类型），不包含任何 PICO 头文件；
//     锚点 UUID 以字符串保存，避免把 FSpatialUUIDPICO 这种非 UPROPERTY 的平台结构写进存档。
//   - 贴纸的视觉本体是一张密度场贴图（uint8，0..255），既能生成贴纸 quad，
//     也能在「凝视揭下」时用同一份密度场重建 3D 字迹 —— 不依赖 ACalliScanActor 的运行时状态。

#pragma once

#include "CoreMinimal.h"
#include "Calli3DMeshBuilder.h"
#include "GameFramework/SaveGame.h"
#include "CalliStickerTypes.generated.h"

class UTexture2D;

/** 贴纸记录：一片已经「贴到现实表面」的字迹所需的全部信息（可存档） */
USTRUCT(BlueprintType)
struct CALLI3D_API FCalliStickerRecord
{
	GENERATED_BODY()

	/** 密度场（行优先，0..255），长度 = Width * Height；0 = 无墨，255 = 全墨 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	TArray<uint8> Density;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	int32 Width = 0;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	int32 Height = 0;

	/** 墨色（贴纸彩色部分；贴图的 RGB 全部用它，A 用密度） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FLinearColor InkColor = FLinearColor(0.02f, 0.02f, 0.02f, 1.0f);

	/** 纸色（仅用于给 3D 重建时的淡边/底色参考，贴纸本身靠 A 通道镂空） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FLinearColor PaperColor = FLinearColor(0.55f, 0.52f, 0.47f, 1.0f);

	/** 字迹贴在现实表面上的实际尺寸（厘米，X=宽，Y=高） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FVector2D SizeCm = FVector2D(6.0f, 6.0f);

	/** 源图像素 → 厘米的比例（3D 字迹重建时用来把像素网格缩成世界尺寸） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float PixelToCm = 0.1f;

	// ---- 3D 字迹重建参数（从 ACalliScanActor 的当前设置快照下来） ----
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float ReliefHeightRatio = 1.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float BaseThicknessRatio = 0.1f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float ReliefWidthRatio = 1.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float EdgeRoundRatio = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float DomeHeightRatio = 0.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float EdgeSmoothRatio = 0.2f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float OutlineDensity = 0.05f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float DensityHeightGamma = 1.0f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	float MinDensityHeightFactor = 0.15f;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	int32 TriangleBudget = 20000;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	int32 MaxSampleStep = 3;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	bool bUseMrRelief = true;

	// ---- 空间锚点 ----
	/**
	 * 锚点 UUID 的十六进制字符串（FSpatialUUIDPICO 经 FromUUIDToStringPICO 得到）。
	 * 空字符串 = 还没有锚点（例如编辑器里预览，或锚点创建失败）。
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FString AnchorUuid;

	/** 贴纸相对锚点的位姿（锚点位姿变化时按它重新摆放贴纸） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FTransform RelativeToAnchor = FTransform::Identity;

	/** 最近一次落位时的世界变换；锚点加载失败时用它做纯视觉兜底 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FTransform LastWorldTransform = FTransform::Identity;

	/** 语义标签（例如 "门左侧"），给玩法/存档检索用 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FString Semantic;

	/** 会话内唯一 ID（也是存档去重键） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FGuid LocalId;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|贴纸")
	FDateTime CreatedUtc;

	/** 生成 3D 字迹网格时复用的参数 */
	FCalliMeshParams ToMeshParams() const
	{
		FCalliMeshParams Params;
		Params.ReliefHeightRatio = ReliefHeightRatio;
		Params.BaseThicknessRatio = BaseThicknessRatio;
		Params.ReliefWidthRatio = ReliefWidthRatio;
		Params.EdgeRoundRatio = EdgeRoundRatio;
		Params.DomeHeightRatio = DomeHeightRatio;
		Params.EdgeSmoothRatio = EdgeSmoothRatio;
		Params.OutlineDensity = OutlineDensity;
		Params.DensityHeightGamma = DensityHeightGamma;
		Params.MinDensityHeightFactor = MinDensityHeightFactor;
		Params.TriangleBudget = TriangleBudget;
		Params.MaxSampleStep = MaxSampleStep;
		return Params;
	}

	/** 密度场是否可用 */
	bool IsValid() const
	{
		return Width > 0 && Height > 0 && Density.Num() == Width * Height;
	}

	/** 转成 0..1 的浮点密度场（FCalliMeshBuilder 需要） */
	void ToFloatDensity(TArray<float>& Out) const
	{
		Out.SetNumUninitialized(Density.Num());
		for (int32 i = 0; i < Density.Num(); ++i)
		{
			Out[i] = float(Density[i]) * (1.0f / 255.0f);
		}
	}

	void Reset()
	{
		*this = FCalliStickerRecord();
	}
};

/** 贴纸存档（每台设备一份，和空间锚点一一对应） */
UCLASS()
class CALLI3D_API UCalliStickerSaveGame : public USaveGame
{
	GENERATED_BODY()

public:
	/** 存档结构版本；字段变化时递增，加载时做兼容处理 */
	UPROPERTY()
	int32 Version = 1;

	UPROPERTY()
	TArray<FCalliStickerRecord> Records;
};
