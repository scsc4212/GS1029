// 书法 3D 化插件：纸张作品（一张纸 = 一张贴纸，纸上 N 个字迹）的数据类型
//
// 和 FCalliStickerRecord 的关系：
//   - 单字本身继续复用 FCalliStickerRecord（密度场、墨色、尺寸、网格参数都在里面），
//     所以「墙上平面墨迹」和「弹起的 3D 字」来自同一份记录，不需要重新采集/求解；
//   - 纸张记录只额外保存「这个字在纸面上的位置/朝向/缩放」，以及整张纸的尺寸、颜色、
//     锚点信息和最近一次世界位姿。
//
// 这个头文件只放与平台无关的数据，不 include 任何 PICO 头文件；锚点 UUID 用字符串。

#pragma once

#include "CoreMinimal.h"
#include "CalliStickerTypes.h"
#include "GameFramework/SaveGame.h"
#include "CalliMountTypes.generated.h"

/** 纸张作品当前处于什么状态（交互层用；存档不依赖它） */
UENUM(BlueprintType)
enum class ECalliMountState : uint8
{
	/** 挂在墙上：整张锁定，抓任意位置都是整张 */
	Mounted UMETA(DisplayName = "挂在墙上"),
	/** 摘在手里 / 悬浮眼前 */
	Held UMETA(DisplayName = "手持悬浮"),
	/** 正在编辑：可注视纸面上的某个字把它弹成 3D */
	Editing UMETA(DisplayName = "编辑中")
};

/**
 * 纸面上的一条字迹。
 *
 * 注意：Ink.SizeCm 是「这个字在纸面上的物理大小」（厘米），
 * UvCenter 是它在纸面上的归一化中心（左上角 = (0,0)，右下角 = (1,1)，V 向下），
 * 两者结合就能把同一份密度场同时摆成「平面墨迹」和「弹起的 3D 字」。
 */
USTRUCT(BlueprintType)
struct CALLI3D_API FCalliPaperGlyph
{
	GENERATED_BODY()

	/** 单字记录：密度场 / 墨色 / 物理尺寸 / 3D 网格参数 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FCalliStickerRecord Ink;

	/** 字迹中心在纸面上的归一化位置（0..1，V 向下） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FVector2D UvCenter = FVector2D(0.5f, 0.5f);

	/** 字迹在纸面平面内的旋转（度，绕纸面法线） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	float RotationDeg = 0.0f;

	/** 在 Ink.SizeCm 基础上的额外缩放（排版用；1 = 原始大小） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	float Scale = 1.0f;

	bool IsValid() const { return Ink.IsValid(); }
};

/** 一张纸（作品）的完整记录：可以独立存档、独立恢复 */
USTRUCT(BlueprintType)
struct CALLI3D_API FCalliPaperRecord
{
	GENERATED_BODY()

	/** 会话内唯一 ID（存档去重键） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FGuid LocalId;

	/** 纸张实际尺寸（厘米，X=宽，Y=高） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FVector2D PaperSizeCm = FVector2D(21.0f, 29.7f);

	/** 纸张厚度（厘米）；只影响纸边厚度与平面墨迹抬升，不影响识别 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	float ThicknessCm = 0.08f;

	/** 纸色（生成纸张贴图用） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FLinearColor PaperColor = FLinearColor(0.86f, 0.82f, 0.72f, 1.0f);

	/** 纸张材质路径（可空；空 = 用子系统/关卡里配置的默认纸张材质） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FString PaperMaterialPath;

	/** 纸面上的全部字迹（顺序无特殊含义，命中判定按几何） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	TArray<FCalliPaperGlyph> Glyphs;

	// ---- 空间锚点（与 FCalliStickerRecord 同一套约定） ----

	/** 锚点 UUID 的十六进制字符串；空 = 还没有锚点（视觉兜底恢复） */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FString AnchorUuid;

	/** 纸张相对锚点的位姿 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FTransform RelativeToAnchor = FTransform::Identity;

	/** 最近一次落位的世界变换；锚点加载失败时做纯视觉兜底 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FTransform LastWorldTransform = FTransform::Identity;

	/** 语义标签（例如「书房左墙」），给玩法/存档检索用 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FString Semantic;

	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	FDateTime CreatedUtc;

	/** 纸张记录是否可用（尺寸合法） */
	bool IsValid() const
	{
		return PaperSizeCm.X > 0.0f && PaperSizeCm.Y > 0.0f;
	}

	/** 有效字迹数量 */
	int32 NumValidGlyphs() const
	{
		int32 Count = 0;
		for (const FCalliPaperGlyph& Glyph : Glyphs)
		{
			if (Glyph.IsValid())
			{
				++Count;
			}
		}
		return Count;
	}

	/** 把外部录入/存档里的越界值夹回合法范围，避免坏数据把 Actor 尺寸算爆 */
	void Sanitize()
	{
		PaperSizeCm.X = FMath::Clamp(PaperSizeCm.X, 1.0f, 300.0f);
		PaperSizeCm.Y = FMath::Clamp(PaperSizeCm.Y, 1.0f, 300.0f);
		ThicknessCm = FMath::Clamp(ThicknessCm, 0.01f, 2.0f);

		for (FCalliPaperGlyph& Glyph : Glyphs)
		{
			Glyph.UvCenter.X = FMath::Clamp(Glyph.UvCenter.X, 0.0f, 1.0f);
			Glyph.UvCenter.Y = FMath::Clamp(Glyph.UvCenter.Y, 0.0f, 1.0f);
			Glyph.Scale = FMath::Clamp(Glyph.Scale, 0.05f, 20.0f);
		}
	}
};

/** 纸张作品存档（独立于贴纸存档，互不影响） */
UCLASS()
class CALLI3D_API UCalliPaperSaveGame : public USaveGame
{
	GENERATED_BODY()

public:
	/** 存档结构版本；字段变化时递增，加载时做兼容处理 */
	UPROPERTY()
	int32 Version = 1;

	UPROPERTY()
	TArray<FCalliPaperRecord> Records;
};
