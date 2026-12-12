#pragma once

#include "CoreMinimal.h"
#include "ProceduralMeshComponent.h"
#include "CalliGlyphComponent.generated.h"

/**
 * 单个字的网格组件。
 * 只负责承载网格与材质；生成逻辑在 ACalliCalligraphyActor 里。
 */
UCLASS(ClassGroup = (Calli3D), meta = (BlueprintSpawnableComponent))
class CALLI3D_API UCalliGlyphComponent : public UProceduralMeshComponent
{
	GENERATED_BODY()

public:
	UCalliGlyphComponent(const FObjectInitializer& ObjectInitializer);

	/** 第几个字块（按阅读顺序） */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Calli3D")
	int32 GlyphIndex = 0;

	/** 三角形数量，便于看面数预算 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Calli3D")
	int32 TriangleCount = 0;

	/** 实际使用的网格步长（像素） */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Calli3D")
	int32 PixelStep = 1;

	/** 世界空间缩放后包围盒半尺寸（已含缩放与双手缩放限幅后的实时值） */
	UFUNCTION(BlueprintPure, Category = "Calli3D")
	FVector GetScaledBoxExtent() const { return Bounds.BoxExtent; }

	/**
	 * 世界空间缩放后包围盒体积（cm³）＝ 半尺寸 XYZ 乘积 ×8。
	 * 均匀缩放 s 倍 → 体积 ×s³；销毁特效粒子数建议用它做曲线映射，
	 * 想按「表面积」权重就在蓝图里开立方根。
	 */
	UFUNCTION(BlueprintPure, Category = "Calli3D")
	float GetScaledVolumeCm3() const
	{
		const FVector Extent = Bounds.BoxExtent;
		return Extent.X * Extent.Y * Extent.Z * 8.0f;
	}
};
