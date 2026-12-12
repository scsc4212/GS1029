#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "CalliArtworkAsset.generated.h"

/**
 * 诗文学段：玩法按学段筛选题库时用（小学/初中/高中/大学/其它）。
 */
UENUM(BlueprintType)
enum class ECalliEducationStage : uint8
{
	Primary UMETA(DisplayName = "小学"),
	Junior UMETA(DisplayName = "初中"),
	Senior UMETA(DisplayName = "高中"),
	College UMETA(DisplayName = "大学"),
	Other UMETA(DisplayName = "其它")
};

/**
 * 一幅书法作品的数据资产：一张图 + 正文结构 + 作品元数据。
 *
 * 创建方式（重要）：Content Browser 右键 → Miscellaneous → Data Asset → 选 UCalliArtworkAsset。
 * 这样建出来的是「数据资产实例」，才能拖到 Actor 的 ArtworkAsset 属性上。
 * 右键 → Blueprint Class 建的是蓝图类（类模板，不是数据），属性选择器里不会列出它。
 * 需要给某一类作品加自定义字段时，才先建蓝图子类，再用它的类去建 Data Asset 实例。
 *
 * 关键作用是「告诉提取器正文有几列、每列几个字」：
 * 连通域/投影这类纯几何算法分不清「字内的间隙」和「字之间的间隙」，尤其是草书
 * （连笔、字内字间都没有空白）。有了已知字数，切字就变成「在这列里按字数强制切」，
 * 不再靠猜 —— 这是草书也能一个字一个组件的前提。
 *
 * ACalliCalligraphyActor 上挂上这个资产即可生效；不挂则沿用 Actor 上的旧参数。
 */
UCLASS(BlueprintType, Blueprintable)
class CALLI3D_API UCalliArtworkAsset : public UPrimaryDataAsset
{
	GENERATED_BODY()

public:
	/**
	 * 源图路径（相对 Content 或工程根；也支持绝对路径）。
	 * 例：Calli3D/Images/12.jpeg
	 * 留空 = 用 ACalliCalligraphyActor 上的 SourceImagePath。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|1 源图")
	FString SourceImagePath;

	/**
	 * 正文诗词的列数（竖排=竖列数，横排=横行数）。
	 *
	 * 指「正文」的列，不含最右侧的标题列和最左侧的署名列（想把这些也算正文，
	 * 就把正文列数填成聚出来的总列数即可）。
	 * 0 = 不启用字数约束，退回纯几何分字。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 正文结构",
		meta = (ClampMin = "0"))
	int32 BodyColumnCount = 0;

	/**
	 * 正文每列的字数（目前要求所有列相同，例如五言诗填 5）。
	 *
	 * 填对之后，每个正文列会被强制切成这么多个字块（在墨最薄的位置下刀），
	 * 一个字 = 一个 3D 组件 = 一块遮挡面片。
	 * 0 = 不启用字数约束。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 正文结构",
		meta = (ClampMin = "0"))
	int32 CharactersPerColumn = 0;

	/** 诗名（玩法展示用，可不填） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 作品信息")
	FText Title;

	/** 作者（可不填） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 作品信息")
	FText Author;

	/** 朝代，如「唐」（可不填） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 作品信息")
	FString Dynasty;

	/** 学段：小学/初中/高中/大学/其它，玩法按学段筛题用 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 作品信息")
	ECalliEducationStage EducationStage = ECalliEducationStage::Other;

	/** 备注（可不填） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 作品信息")
	FText Notes;

	/** 正文总字数 = 正文列数 × 每列字数（蓝图里直接读，省得自己算） */
	UFUNCTION(BlueprintPure, Category = "Calli3D|2 正文结构")
	int32 GetBodyCharacterCount() const { return BodyColumnCount * CharactersPerColumn; }
};
