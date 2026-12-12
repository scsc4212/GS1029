// 书法 3D 化插件：纸张资产
//
// 一张「纸」的表现模板：尺寸、厚度、纸色、材质。玩法把一张纸做成贴纸时，
// 用这里的参数填 FCalliPaperRecord（记录只存路径，不直接存材质指针，方便存档）。
//
// 用法：Content Browser 右键 → Miscellaneous → Data Asset → 选 UCalliMountPaperAsset，
// 这样建出来的是「数据资产实例」，才能在库/蓝图属性里选到。
// 需要一类纸（例如「洒金宣」「朱丝栏」）时，先建蓝图子类再建 Data Asset 实例。

#pragma once

#include "CoreMinimal.h"
#include "CalliMountTypes.h"
#include "Engine/DataAsset.h"
#include "CalliMountPaperAsset.generated.h"

class UMaterialInterface;

UCLASS(BlueprintType, Blueprintable)
class CALLI3D_API UCalliMountPaperAsset : public UPrimaryDataAsset
{
	GENERATED_BODY()

public:
	/** 展示名（作品库/菜单用） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产")
	FText DisplayName;

	/** 纸张实际尺寸（厘米，X=宽，Y=高） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产",
		meta = (ClampMin = "1.0"))
	FVector2D SizeCm = FVector2D(21.0f, 29.7f);

	/** 纸张厚度（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产",
		meta = (ClampMin = "0.01", ClampMax = "2.0"))
	float ThicknessCm = 0.08f;

	/** 纸色（生成纸张贴图用） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产")
	FLinearColor PaperColor = FLinearColor(0.86f, 0.82f, 0.72f, 1.0f);

	/** 纸张表现材质（需要贴图参数 ImageTex）；空 = 用子系统的默认纸张材质 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产")
	TObjectPtr<UMaterialInterface> PaperMaterial;

	/** 给玩法看的说明（可空） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产")
	FText Description;

	/** 把本资产的尺寸/纸色/材质路径写进一条纸张记录（不改动字迹与锚点） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张资产")
	void ApplyToRecord(FCalliPaperRecord& InOutRecord) const
	{
		InOutRecord.PaperSizeCm = SizeCm;
		InOutRecord.ThicknessCm = ThicknessCm;
		InOutRecord.PaperColor = PaperColor;
		InOutRecord.PaperMaterialPath = IsValid(PaperMaterial) ? PaperMaterial->GetPathName() : FString();
		InOutRecord.Sanitize();
	}
};

/**
 * 纸张资产库：把项目里可选的纸集中在一个资产里，菜单/作品库直接遍历。
 */
UCLASS(BlueprintType, Blueprintable)
class CALLI3D_API UCalliMountPaperLibrary : public UDataAsset
{
	GENERATED_BODY()

public:
	/** 可选纸张模板 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张资产")
	TArray<TObjectPtr<UCalliMountPaperAsset>> Papers;

	/** 按展示名查找（找不到返回 nullptr） */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张资产")
	UCalliMountPaperAsset* FindByDisplayName(const FText& InName) const
	{
		for (const TObjectPtr<UCalliMountPaperAsset>& Paper : Papers)
		{
			if (IsValid(Paper) && Paper->DisplayName.EqualTo(InName))
			{
				return Paper.Get();
			}
		}
		return nullptr;
	}

	/** 默认纸张：优先第一条，没有就返回 nullptr */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张资产")
	UCalliMountPaperAsset* GetDefaultPaper() const
	{
		for (const TObjectPtr<UCalliMountPaperAsset>& Paper : Papers)
		{
			if (IsValid(Paper))
			{
				return Paper.Get();
			}
		}
		return nullptr;
	}
};
