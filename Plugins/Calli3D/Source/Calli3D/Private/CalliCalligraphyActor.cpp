#include "CalliCalligraphyActor.h"

#include "Async/Async.h"
#include "CalliArtworkAsset.h"
#include "Calli3DExtractor.h"
#include "Calli3DMeshBuilder.h"
#include "CalliGlyphComponent.h"
#include "CalliPicoGrabComponent.h"
#include "Components/BoxComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Materials/MaterialInterface.h"
#include "Misc/Paths.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "ProceduralMeshComponent.h"
#include "UObject/ConstructorHelpers.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalli3D, Log, All);

namespace
{
	float MedianOf(TArray<float> Values)
	{
		if (Values.Num() == 0)
		{
			return 0.f;
		}
		Values.Sort();
		const int32 n = Values.Num();
		return (n & 1) ? Values[n / 2] : 0.5f * (Values[n / 2 - 1] + Values[n / 2]);
	}

	/** 1-(1-t)^3：起步快、收尾软，适合「飞出去落定」 */
	float EaseOutCubic(float T)
	{
		const float U = 1.f - FMath::Clamp(T, 0.f, 1.f);
		return 1.f - U * U * U;
	}

	/** 0→1：两头慢、中间快，适合「稳稳收回原位」 */
	float EaseInOutCubic(float T)
	{
		const float U = FMath::Clamp(T, 0.f, 1.f);
		return (U < 0.5f)
			? (4.f * U * U * U)
			: (1.f - FMath::Pow(-2.f * U + 2.f, 3.f) * 0.5f);
	}

	/** 0→1 平滑过渡，用于文字淡入淡出 */
	float SmoothStep01(float T)
	{
		const float U = FMath::Clamp(T, 0.f, 1.f);
		return U * U * (3.f - 2.f * U);
	}

	/** 二次贝塞尔：A 起点、B 控制点、C 终点 */
	FVector Bezier2(const FVector& A, const FVector& B, const FVector& C, float T)
	{
		const FVector AB = FMath::Lerp(A, B, T);
		const FVector BC = FMath::Lerp(B, C, T);
		return FMath::Lerp(AB, BC, T);
	}
}

ACalliCalligraphyActor::ACalliCalligraphyActor()
{
	PrimaryActorTick.bCanEverTick = true;

	USceneComponent* RootComp = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComp->SetMobility(EComponentMobility::Movable);
	SetRootComponent(RootComp);

	// 默认材质 = 水墨 M_CalliInk（由 Scripts/create_calli3d_ink_material.py 生成）。
	// 之所以在 C++ 里给默认值：GlyphMaterial 为空时网格会用引擎的灰格默认材质。
	// 打包靠 DefaultGame.ini 的 DirectoriesToAlwaysCook 保证这个资产进 Android 包。
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> CalliInkMat(
		TEXT("/Game/Calli3D/Materials/M_CalliInk.M_CalliInk"));
	if (CalliInkMat.Succeeded())
	{
		GlyphMaterial = CalliInkMat.Object;
	}

	// 原图平面材质（无光照 + 贴图参数 ImageTex），同样由脚本生成
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> ImagePlaneMat(
		TEXT("/Game/Calli3D/Materials/M_CalliImagePlane.M_CalliImagePlane"));
	if (ImagePlaneMat.Succeeded())
	{
		ImagePlaneMaterial = ImagePlaneMat.Object;
	}

	// 阶段 2：字块贴源图材质（同样由脚本生成）
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> GlyphSourceMat(
		TEXT("/Game/Calli3D/Materials/M_CalliGlyphInk.M_CalliGlyphInk"));
	if (GlyphSourceMat.Succeeded())
	{
		GlyphSourceMaterial = GlyphSourceMat.Object;
	}
}

void ACalliCalligraphyActor::BeginPlay()
{
	Super::BeginPlay();

	if (bAutoPlaceInFront)
	{
		PlaceInFrontOfPlayer();
	}
	Rebuild();
}

void ACalliCalligraphyActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	UpdateTextFade(DeltaSeconds);
	UpdateFlights(DeltaSeconds);
	UpdateReturns(DeltaSeconds);
	UpdateTitleReveal(DeltaSeconds);
}

// ======================================================================
// 图片文字：隐藏 / 恢复
// ======================================================================

void ACalliCalligraphyActor::HideImageText()
{
	for (int32 Region = 0; Region < 3; ++Region)
	{
		StartTextFade(Region, 1.f, TextHideSeconds);
	}
	bTextFadeDirty = true;

	if (!IsValid(ImagePlaneMID))
	{
		UE_LOG(LogCalli3D, Log,
			TEXT("[Calli3D] HideImageText：原图平面还没建好，目标值已记下，重建完成后会自动生效"));
	}
}

void ACalliCalligraphyActor::RestoreImageText(ECalliTextRegion Region)
{
	switch (Region)
	{
	case ECalliTextRegion::All:
		StartTextFade(0, 0.f, TextRestoreSeconds);
		StartTextFade(1, 0.f, TextRestoreSeconds);
		StartTextFade(2, 0.f, TextRestoreSeconds);
		break;
	case ECalliTextRegion::Left:
		StartTextFade(0, 0.f, TextRestoreSeconds);
		break;
	case ECalliTextRegion::Middle:
		StartTextFade(1, 0.f, TextRestoreSeconds);
		break;
	case ECalliTextRegion::Right:
		StartTextFade(2, 0.f, TextRestoreSeconds);
		break;
	default:
		break;
	}
	bTextFadeDirty = true;
}

void ACalliCalligraphyActor::StartTextFade(int32 Region, float Target, float Duration)
{
	FCalliTextFade& F = TextFade[Region];
	F.StartValue = F.Value;
	F.Target = Target;
	F.Elapsed = 0.f;
	F.Duration = FMath::Max(Duration, 0.f);
	if (F.Duration <= KINDA_SMALL_NUMBER)
	{
		F.Value = Target;
	}
}

void ACalliCalligraphyActor::UpdateTextFade(float DeltaSeconds)
{
	bool bChanged = false;

	for (int32 Region = 0; Region < 3; ++Region)
	{
		FCalliTextFade& F = TextFade[Region];
		if (F.Duration <= 0.f)
		{
			continue;
		}

		F.Elapsed += DeltaSeconds;
		const float T = FMath::Clamp(F.Elapsed / F.Duration, 0.f, 1.f);
		F.Value = FMath::Lerp(F.StartValue, F.Target, SmoothStep01(T));
		bChanged = true;

		if (T >= 1.f)
		{
			F.Value = F.Target;
			F.Duration = 0.f;
		}
	}

	if (bChanged)
	{
		bTextFadeDirty = true;
	}
	if (bTextFadeDirty)
	{
		ApplyTextFadeParameters();
	}
}

void ACalliCalligraphyActor::ApplyTextFadeParameters()
{
	bTextFadeDirty = false;

	if (!IsValid(ImagePlaneMID))
	{
		return;
	}

	ImagePlaneMID->SetScalarParameterValue(TEXT("HideLeft"), TextFade[0].Value);
	ImagePlaneMID->SetScalarParameterValue(TEXT("HideMiddle"), TextFade[1].Value);
	ImagePlaneMID->SetScalarParameterValue(TEXT("HideRight"), TextFade[2].Value);

	if (IsValid(TextMaskTexture))
	{
		ImagePlaneMID->SetTextureParameterValue(TEXT("TextMaskTex"), TextMaskTexture);
	}
}

// ======================================================================
// 遮挡面片
// ======================================================================

void ACalliCalligraphyActor::CoverInk()
{
	if (!CachedResult.bSuccess || Columns.Num() == 0)
	{
		UE_LOG(LogCalli3D, Warning, TEXT("[Calli3D] CoverInk：重建还没完成（或这张图没分出列），请等 IsBuildReady 为 true"));
		return;
	}
	if (!IsValid(ImagePlaneComponent))
	{
		UE_LOG(LogCalli3D, Warning, TEXT("[Calli3D] CoverInk：原图平面不存在"));
		return;
	}

	ClearInkCovers();

	const float ImgCenterX = 0.5f * float(CachedResult.ImageWidth);
	const float ImgCenterY = 0.5f * float(CachedResult.ImageHeight);
	const float Pad = 1.f + FMath::Max(0.f, OccluderPaddingRatio);
	// 原图平面在 X=+1px、3D 字块背面在 X=0；面片放在中间，既盖住墨迹又不和字打架
	const float CoverX = 0.5f;

	// 只盖中间正文列，两端（最右标题列 / 最左署名列）不盖
	TArray<int32> CoverGlyphs;
	TArray<int32> CoverColumns;
	int32 CoverColumnCount = 0;
	for (int32 ColumnIndex = 0; ColumnIndex < Columns.Num(); ++ColumnIndex)
	{
		if (GetRegionForColumn(ColumnIndex) != 1)
		{
			continue;
		}
		++CoverColumnCount;
		for (int32 GlyphIndex : Columns[ColumnIndex].GlyphIndices)
		{
			if (CachedResult.Boxes.IsValidIndex(GlyphIndex))
			{
				CoverGlyphs.Add(GlyphIndex);
				CoverColumns.Add(ColumnIndex);
			}
		}
	}

	if (CoverGlyphs.Num() == 0)
	{
		UE_LOG(LogCalli3D, Log, TEXT("[Calli3D] 遮挡面片：0 块（这张图没有正文列）"));
		return;
	}

	// 统一尺寸 = 所有被盖字块的中位宽高 × 外扩：
	// 逐字用各自 bbox 会让「一个框里挤了两个字」「碎片框」这类异常框明显偏大/偏小，
	// 看上去就是一张参差不齐的格子；统一取中位数后每一块长得一样。
	TArray<float> CoverWidths;
	TArray<float> CoverHeights;
	CoverWidths.Reserve(CoverGlyphs.Num());
	CoverHeights.Reserve(CoverGlyphs.Num());
	for (const int32 GlyphIndex : CoverGlyphs)
	{
		const FCalliGlyphBox& Box = CachedResult.Boxes[GlyphIndex];
		CoverWidths.Add(float(FMath::Max(1, Box.Width())));
		CoverHeights.Add(float(FMath::Max(1, Box.Height())));
	}
	const float UniformW = FMath::Max(1.f, MedianOf(CoverWidths) * Pad);
	const float UniformH = FMath::Max(1.f, MedianOf(CoverHeights) * Pad);

	// —— 对齐成网格：同一列的每块面片共用同一个 Y，同一行的共用同一个 Z。
	// 原来每块都居中在自己字块 bbox 中心，而字块中心本身有 ±几像素的抖动（笔迹偏左/偏下），
	// 于是行与行、列与列的边缘看上去参差；把中心吸到行列中心上，横竖就都严格对齐了。
	TArray<FVector2D> CoverCenters; // (Y, Z)，已对齐到网格
	CoverCenters.SetNumUninitialized(CoverGlyphs.Num());

	// 列中心：同一列取所有字块中心 Y 的中位数（列分组直接用 Columns，天然就是「同一列」）
	TArray<float> ColumnCenterY;
	ColumnCenterY.Init(0.f, Columns.Num());
	for (int32 ColumnIndex = 0; ColumnIndex < Columns.Num(); ++ColumnIndex)
	{
		TArray<float> Ys;
		for (int32 GlyphIndex : Columns[ColumnIndex].GlyphIndices)
		{
			if (CachedResult.Boxes.IsValidIndex(GlyphIndex))
			{
				Ys.Add(float(CachedResult.Boxes[GlyphIndex].CenterX()) - ImgCenterX);
			}
		}
		ColumnCenterY[ColumnIndex] = (Ys.Num() > 0) ? MedianOf(Ys) : 0.f;
	}

	// 行中心：全部字块按 Z 排序，相邻间隔小于半个面片高就归成同一行（跨列共用同一个 Z）
	TArray<int32> ByZ;
	ByZ.SetNumUninitialized(CoverGlyphs.Num());
	TArray<float> GlyphCenterZ;
	GlyphCenterZ.SetNumUninitialized(CoverGlyphs.Num());
	for (int32 i = 0; i < CoverGlyphs.Num(); ++i)
	{
		ByZ[i] = i;
		GlyphCenterZ[i] = ImgCenterY - float(CachedResult.Boxes[CoverGlyphs[i]].CenterY());
	}
	ByZ.Sort([&GlyphCenterZ](int32 L, int32 R) { return GlyphCenterZ[L] < GlyphCenterZ[R]; });

	TArray<TArray<float>> RowValues;
	TArray<int32> RowOf;
	RowOf.Init(0, CoverGlyphs.Num());
	int32 RowIndex = INDEX_NONE;
	float LastZ = 0.f;
	for (int32 k = 0; k < ByZ.Num(); ++k)
	{
		const int32 Index = ByZ[k];
		const float Z = GlyphCenterZ[Index];
		if (RowIndex == INDEX_NONE || (Z - LastZ) > 0.5f * UniformH)
		{
			RowValues.AddDefaulted();
			RowIndex = RowValues.Num() - 1;
		}
		RowValues[RowIndex].Add(Z);
		RowOf[Index] = RowIndex;
		LastZ = Z;
	}

	// 行中心取该行成员 Z 的中位数（比平均更抗「一个大框跨了两行」这种离群值）
	TArray<float> RowZ;
	RowZ.SetNumUninitialized(RowValues.Num());
	for (int32 Row = 0; Row < RowValues.Num(); ++Row)
	{
		RowZ[Row] = MedianOf(RowValues[Row]);
	}

	for (int32 i = 0; i < CoverGlyphs.Num(); ++i)
	{
		CoverCenters[i] = FVector2D(ColumnCenterY[CoverColumns[i]], RowZ[RowOf[i]]);
	}

	// 统一尺寸后还要保证互不重叠：面片居中在各自网格中心，两块重叠 ⟺ |ΔY| < W 且 |ΔZ| < H。
	// 对每一对求出「缩到多小才分得开」，取最严格的那个等比缩放 —— 缩完仍然大小一致。
	float Shrink = 1.f;
	int32 TightA = INDEX_NONE;
	int32 TightB = INDEX_NONE;
	for (int32 A = 0; A < CoverGlyphs.Num(); ++A)
	{
		for (int32 B = A + 1; B < CoverGlyphs.Num(); ++B)
		{
			const float DY = FMath::Abs(CoverCenters[A].X - CoverCenters[B].X);
			const float DZ = FMath::Abs(CoverCenters[A].Y - CoverCenters[B].Y);
			if (DY >= UniformW || DZ >= UniformH)
			{
				continue;
			}
			const float Need = FMath::Max(DY / UniformW, DZ / UniformH);
			if (Need < Shrink)
			{
				Shrink = Need;
				TightA = CoverGlyphs[A];
				TightB = CoverGlyphs[B];
			}
		}
	}
	Shrink = FMath::Clamp(Shrink, 0.05f, 1.f);

	if (Shrink < 0.98f)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] 遮挡面片：字块 #%d 与 #%d 挨得太近，统一尺寸等比缩到 %.0f%% 才不重叠"),
			TightA, TightB, Shrink * 100.f);
	}

	const float HalfW = 0.5f * UniformW * Shrink;
	const float HalfH = 0.5f * UniformH * Shrink;

	int32 CoverCount = 0;

	for (int32 i = 0; i < CoverGlyphs.Num(); ++i)
	{
		const int32 GlyphIndex = CoverGlyphs[i];
		const float CenterY = CoverCenters[i].X;
		const float CenterZ = CoverCenters[i].Y;

		// 几何以组件自身原点为中心：组件位置 = 面板中心，
		// 这样蓝图里 GetWorldLocation / GetComponentTransform 拿到的就是这块面板的世界位置，
		// 想往面片上挂子组件、特效、空间音效也都在正确的位置。
		TArray<FVector> Verts;
		Verts.Add(FVector(0.f, -HalfW, HalfH)); // 左上
		Verts.Add(FVector(0.f, HalfW, HalfH)); // 右上
		Verts.Add(FVector(0.f, HalfW, -HalfH)); // 右下
		Verts.Add(FVector(0.f, -HalfW, -HalfH)); // 左下

		TArray<int32> Tris;
		Tris.Add(0); Tris.Add(3); Tris.Add(2);
		Tris.Add(0); Tris.Add(2); Tris.Add(1);

		TArray<FVector> Normals;
		Normals.Init(-FVector::ForwardVector, 4);

		TArray<FVector2D> UVs;
		UVs.Add(FVector2D(0.f, 0.f));
		UVs.Add(FVector2D(1.f, 0.f));
		UVs.Add(FVector2D(1.f, 1.f));
		UVs.Add(FVector2D(0.f, 1.f));

		UProceduralMeshComponent* Cover = NewObject<UProceduralMeshComponent>(this);
		Cover->SetupAttachment(ImagePlaneComponent);
		Cover->SetMobility(EComponentMobility::Movable);
		Cover->SetRelativeLocation(FVector(CoverX, CenterY, CenterZ));
		Cover->RegisterComponent();

		// 最后参数 bCreateCollision=true：面片只有 2 个三角，碰撞开销可以忽略
		Cover->CreateMeshSection_LinearColor(
			0, Verts, Tris, Normals, UVs,
			TArray<FLinearColor>(), TArray<FProcMeshTangent>(), true);

		// 每块面片一份独立的动态材质实例：蓝图可以单独改这一块的参数（颜色/透明度/发光）
		// Outer 用面片组件：面片被销毁时 MID 跟着一起回收，不会残留
		UMaterialInstanceDynamic* CoverMID = nullptr;
		if (IsValid(OccluderMaterial))
		{
			CoverMID = UMaterialInstanceDynamic::Create(OccluderMaterial, Cover);
			Cover->SetMaterial(0, CoverMID);
		}
		else if (CoverCount == 0)
		{
			UE_LOG(LogCalli3D, Warning,
				TEXT("[Calli3D] OccluderMaterial 未指定，面片会用引擎默认灰格材质（只适合调试），也没有动态材质实例"));
		}

		Cover->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
		Cover->SetCollisionObjectType(ECC_WorldDynamic);
		Cover->SetCollisionResponseToAllChannels(ECR_Block);
		Cover->SetVisibility(true, true);

		InkCoverComponents.Add(Cover);
		InkCoverMIDs.Add(CoverMID);
		OccluderGlyphIndices.Add(GlyphIndex);
		++CoverCount;
	}

	UE_LOG(LogCalli3D, Log,
		TEXT("[Calli3D] 遮挡面片：%d 块（%d 列 × %d 行，已按行列对齐），统一尺寸 %.0f × %.0f px，缩放 %.0f%%"),
		CoverCount, CoverColumnCount, RowValues.Num(), HalfW * 2.f, HalfH * 2.f, Shrink * 100.f);
}

void ACalliCalligraphyActor::ClearInkCovers()
{
	for (TWeakObjectPtr<UProceduralMeshComponent>& Cover : InkCoverComponents)
	{
		if (Cover.IsValid())
		{
			// 先摘掉材质再销毁组件，MID 的 Outer 跟着组件走，随后一起被回收
			Cover->SetMaterial(0, nullptr);
			Cover->DestroyComponent();
		}
	}
	InkCoverComponents.Reset();
	InkCoverMIDs.Reset();
	OccluderGlyphIndices.Reset();
}

UMaterialInstanceDynamic* ACalliCalligraphyActor::GetCoverMaterialInstance(UProceduralMeshComponent* Cover) const
{
	if (!IsValid(Cover))
	{
		return nullptr;
	}

	for (int32 i = 0; i < InkCoverComponents.Num(); ++i)
	{
		if (InkCoverComponents[i].Get() != Cover)
		{
			continue;
		}
		if (InkCoverMIDs.IsValidIndex(i) && InkCoverMIDs[i].IsValid())
		{
			return InkCoverMIDs[i].Get();
		}

		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] GetCoverMaterialInstance：面片 %s 没有动态材质实例（OccluderMaterial 未指定）"),
			*Cover->GetName());
		return nullptr;
	}

	UE_LOG(LogCalli3D, Warning,
		TEXT("[Calli3D] GetCoverMaterialInstance：传进来的组件不是本 Actor 的遮挡面片（可能已重建）"));
	return nullptr;
}

UMaterialInstanceDynamic* ACalliCalligraphyActor::GetGlyphMaterialInstance(UCalliGlyphComponent* Glyph) const
{
	if (!IsValid(Glyph))
	{
		return nullptr;
	}

	const int32 GlyphIndex = Glyph->GlyphIndex;
	if (!GlyphComponents.IsValidIndex(GlyphIndex) || GlyphComponents[GlyphIndex] != Glyph)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] GetGlyphMaterialInstance：传进来的组件不是本 Actor 的字块（可能已重建）"));
		return nullptr;
	}

	if (GlyphMIDs.IsValidIndex(GlyphIndex) && GlyphMIDs[GlyphIndex].IsValid())
	{
		return GlyphMIDs[GlyphIndex].Get();
	}

	UE_LOG(LogCalli3D, Warning,
		TEXT("[Calli3D] GetGlyphMaterialInstance：字块 #%d 没有动态材质实例（GlyphMaterial / GlyphSourceMaterial 未指定）"),
		GlyphIndex);
	return nullptr;
}

UCalliGlyphComponent* ACalliCalligraphyActor::FindGlyphForCover(UProceduralMeshComponent* Cover) const
{
	if (!Cover)
	{
		return nullptr;
	}
	// 逐项比较而不是 IndexOfByKey：面片数量很少，避免 TObjectPtr 与裸指针比较的版本差异
	int32 Index = INDEX_NONE;
	for (int32 i = 0; i < InkCoverComponents.Num(); ++i)
	{
		if (InkCoverComponents[i].Get() == Cover)
		{
			Index = i;
			break;
		}
	}
	if (Index == INDEX_NONE || !OccluderGlyphIndices.IsValidIndex(Index))
	{
		return nullptr;
	}
	const int32 GlyphIndex = OccluderGlyphIndices[Index];
	return GlyphComponents.IsValidIndex(GlyphIndex) ? GlyphComponents[GlyphIndex].Get() : nullptr;
}

// ======================================================================
// 同字判定（几何相似度）
// ======================================================================

void ACalliCalligraphyActor::BuildGlyphSignatures()
{
	GlyphSignatures.Reset();

	const int32 ImageW = CachedResult.ImageWidth;
	const int32 ImageH = CachedResult.ImageHeight;
	if (ImageW <= 0 || ImageH <= 0 || CachedResult.Mask.Num() != ImageW * ImageH)
	{
		return;
	}

	const int32 Grid = GlyphSignatureGrid;
	GlyphSignatures.Reserve(CachedResult.Boxes.Num());

	for (int32 BoxIndex = 0; BoxIndex < CachedResult.Boxes.Num(); ++BoxIndex)
	{
		const FCalliGlyphBox& Box = CachedResult.Boxes[BoxIndex];
		TArray<uint8> Sig;
		Sig.Init(0, Grid * Grid);

		const float BoxW = float(FMath::Max(Box.Width(), 1));
		const float BoxH = float(FMath::Max(Box.Height(), 1));

		// 等比缩放 + 居中留白：这样宽度不同的字（一 / 圆）比较时不会被拉变形
		const float Fit = FMath::Min(float(Grid) / BoxW, float(Grid) / BoxH);
		const int32 CellsX = FMath::Clamp(FMath::RoundToInt(BoxW * Fit), 1, Grid);
		const int32 CellsY = FMath::Clamp(FMath::RoundToInt(BoxH * Fit), 1, Grid);
		const int32 OffsetX = (Grid - CellsX) / 2;
		const int32 OffsetY = (Grid - CellsY) / 2;

		for (int32 CY = 0; CY < CellsY; ++CY)
		{
			// 取每个格子的中心像素（最近邻），避免插值把细笔画抹掉
			const int32 PY = Box.Y0 + FMath::Clamp(
				FMath::RoundToInt((float(CY) + 0.5f) * BoxH / float(CellsY)), 0, FMath::Max(Box.Height() - 1, 0));
			const int32 ClampedY = FMath::Clamp(PY, 0, ImageH - 1);
			for (int32 CX = 0; CX < CellsX; ++CX)
			{
				const int32 PX = Box.X0 + FMath::Clamp(
					FMath::RoundToInt((float(CX) + 0.5f) * BoxW / float(CellsX)), 0, FMath::Max(Box.Width() - 1, 0));
				const int32 ClampedX = FMath::Clamp(PX, 0, ImageW - 1);
				Sig[(OffsetY + CY) * Grid + OffsetX + CX] = CachedResult.Mask[ClampedY * ImageW + ClampedX] ? 1 : 0;
			}
		}

		GlyphSignatures.Add(MoveTemp(Sig));
	}
}

float ACalliCalligraphyActor::GetGlyphSimilarity(UCalliGlyphComponent* GlyphA, UCalliGlyphComponent* GlyphB) const
{
	if (!GlyphA || !GlyphB)
	{
		return 0.f;
	}

	// 只认本 Actor 建的组件：逐项比较（面片/字块数量很少，也避开 TObjectPtr 比较的版本差异）
	bool bHasA = false;
	bool bHasB = false;
	for (int32 i = 0; i < GlyphComponents.Num(); ++i)
	{
		if (GlyphComponents[i].Get() == GlyphA)
		{
			bHasA = true;
		}
		if (GlyphComponents[i].Get() == GlyphB)
		{
			bHasB = true;
		}
	}
	if (!bHasA || !bHasB)
	{
		UE_LOG(LogCalli3D, Warning, TEXT("[Calli3D] GetGlyphSimilarity：传入的组件不属于本 Actor"));
		return 0.f;
	}

	const int32 IndexA = GlyphA->GlyphIndex;
	const int32 IndexB = GlyphB->GlyphIndex;
	if (!GlyphSignatures.IsValidIndex(IndexA) || !GlyphSignatures.IsValidIndex(IndexB))
	{
		return 0.f;
	}
	if (IndexA == IndexB)
	{
		return 1.f;
	}

	const TArray<uint8>& SigA = GlyphSignatures[IndexA];
	const TArray<uint8>& SigB = GlyphSignatures[IndexB];
	const int32 Grid = GlyphSignatureGrid;
	if (SigA.Num() != Grid * Grid || SigB.Num() != Grid * Grid)
	{
		return 0.f;
	}

	// 统计墨迹格数；同时统计「该墨迹格周围 3×3 范围内对方有没有墨」
	auto CountMatched = [Grid](const TArray<uint8>& Self, const TArray<uint8>& Other, int32& OutInk)
	{
		int32 Ink = 0;
		int32 Matched = 0;
		for (int32 Y = 0; Y < Grid; ++Y)
		{
			for (int32 X = 0; X < Grid; ++X)
			{
				if (!Self[Y * Grid + X])
				{
					continue;
				}
				++Ink;
				bool bHit = false;
				for (int32 DY = -1; DY <= 1 && !bHit; ++DY)
				{
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						const int32 NY = Y + DY;
						const int32 NX = X + DX;
						if (NY < 0 || NY >= Grid || NX < 0 || NX >= Grid)
						{
							continue;
						}
						if (Other[NY * Grid + NX])
						{
							bHit = true;
							break;
						}
					}
				}
				Matched += bHit ? 1 : 0;
			}
		}
		OutInk = Ink;
		return Matched;
	};

	int32 InkA = 0;
	int32 InkB = 0;
	const int32 MatchedA = CountMatched(SigA, SigB, InkA);
	const int32 MatchedB = CountMatched(SigB, SigA, InkB);
	if (InkA + InkB == 0)
	{
		return 0.f;
	}

	// 对称平均：只在 A 里比对、只在 B 里比对都算进去，避免「大框吃掉小框」得高分
	return float(MatchedA + MatchedB) / float(InkA + InkB);
}

bool ACalliCalligraphyActor::AreGlyphsSameCharacter(UCalliGlyphComponent* GlyphA, UCalliGlyphComponent* GlyphB) const
{
	return GetGlyphSimilarity(GlyphA, GlyphB) >= GlyphSameCharThreshold;
}

// ======================================================================
// 3D 字块
// ======================================================================

void ACalliCalligraphyActor::ActivateGlyphs()
{
	if (!CachedResult.bSuccess || CachedResult.Meshes.Num() == 0)
	{
		UE_LOG(LogCalli3D, Warning, TEXT("[Calli3D] ActivateGlyphs：重建还没完成，请等 IsBuildReady 为 true"));
		return;
	}
	if (GlyphComponents.Num() > 0)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] ActivateGlyphs：3D 字块已存在，忽略本次调用（要重来先调 ClearGlyphs）"));
		return;
	}
	if (Columns.Num() == 0)
	{
		BuildColumns(CachedResult.Boxes);
	}

	CreateGlyphComponents();

	TitleGlyphIndices.Reset();
	Flights.Reset();
	GlyphReturns.Reset();
	PendingReturns.Reset();
	PendingReturnGlyphs.Reset();
	VacantSlotGlyphs.Reset();
	ScatteredGlyphIndices.Reset();
	// 没飞出过的字块本来就在原位，一律先记为「已归位」；飞到纸边的下面改成 false
	GlyphReturnedHome.Init(true, GlyphComponents.Num());
	bAllGlyphsReturnedNotified = false;
	GlyphOutward.Init(FVector2D::ZeroVector, GlyphComponents.Num());
	bScatterFlightsDone = false;
	OverlapResolvePass = 0;

	FRandomStream Rand(ScatterSeed != 0 ? ScatterSeed : FMath::Rand());
	TArray<FVector2D> UsedTargets;

	const float ImgW = float(FMath::Max(1, CachedResult.ImageWidth));
	const float ImgH = float(FMath::Max(1, CachedResult.ImageHeight));
	const float MinSide = FMath::Min(ImgW, ImgH);
	const float MaxRadius = 0.5f * FMath::Sqrt(ImgW * ImgW + ImgH * ImgH);

	for (int32 ColumnIndex = 0; ColumnIndex < Columns.Num(); ++ColumnIndex)
	{
		const int32 Region = GetRegionForColumn(ColumnIndex);

		for (int32 GlyphIndex : Columns[ColumnIndex].GlyphIndices)
		{
			if (!GlyphComponents.IsValidIndex(GlyphIndex))
			{
				continue;
			}
			UCalliGlyphComponent* Comp = GlyphComponents[GlyphIndex];

			if (Region == 2 && Columns.Num() >= 2)
			{
				// 最右列（标题/作者）：建好但先藏起来，等 ShowTitleGlyphs
				SetGlyphVisible(Comp, false);
				TitleGlyphIndices.Add(GlyphIndex);
			}
			else if (Region == 1)
			{
				// 中间列：从原位飞到图片边缘的随机落点
				const FCalliGlyphBox& Box = CachedResult.Boxes[GlyphIndex];

				// 「未归位」统计只在飞出过的字里做，它刚起飞，先记为未归位
				ScatteredGlyphIndices.Add(GlyphIndex);
				if (GlyphReturnedHome.IsValidIndex(GlyphIndex))
				{
					GlyphReturnedHome[GlyphIndex] = false;
				}
				// 归位队列：字迹进「还没归位」，同一批字迹也进「出生位置还空着」（两个数组同步递减）
				PendingReturnGlyphs.Add(GlyphComponents[GlyphIndex]);
				VacantSlotGlyphs.Add(GlyphComponents[GlyphIndex]);

				FCalliGlyphFlight Flight;
				Flight.GlyphIndex = GlyphIndex;
				Flight.bActive = true;
				Flight.Start = Comp->GetRelativeLocation();
				FVector2D Outward = FVector2D::ZeroVector;
				Flight.Target = MakeEdgeTarget(Box, Rand, UsedTargets, Outward);
				// 记下落点所在边的向外方向：落定后推重叠时沿这个方向往外走
				if (GlyphOutward.IsValidIndex(GlyphIndex))
				{
					GlyphOutward[GlyphIndex] = Outward;
				}
				Flight.Duration = FMath::Max(FlightSeconds, 0.f);
				Flight.SpinDeg = Rand.FRandRange(-FlightSpinDegrees, FlightSpinDegrees);

				// 控制点：沿「图心 → 中点」方向外凸，同时朝观察者（-X）抬起
				const FVector Mid = 0.5f * (Flight.Start + Flight.Target);
				FVector2D Dir(Mid.Y, Mid.Z);
				if (Dir.SizeSquared() < 1.f)
				{
					Dir = FVector2D(Flight.Target.Y, Flight.Target.Z);
				}
				if (Dir.SizeSquared() < 1.f)
				{
					Dir = FVector2D(1.f, 0.f);
				}
				Dir.Normalize();
				Flight.Control = FVector(
					-FlightLiftRatio * MinSide,
					Mid.Y + Dir.X * FlightArcRatio * MinSide,
					Mid.Z + Dir.Y * FlightArcRatio * MinSide);

				// 离图心越远越晚起飞：由内向外推开的一波
				const float Radius = FVector2D(Flight.Start.Y, Flight.Start.Z).Size();
				Flight.Delay = FlightStaggerSeconds * FMath::Clamp(Radius / MaxRadius, 0.f, 1.f)
					+ Rand.FRandRange(0.f, FlightStaggerSeconds * 0.15f);

				Comp->SetRelativeScale3D(FVector(1.f));
				Comp->SetRelativeRotation(FRotator::ZeroRotator);
				Flights.Add(Flight);
			}
			else
			{
				// 最左列（署名/印章）：原地显示
				SetGlyphVisible(Comp, true);
			}
		}
	}

	UE_LOG(LogCalli3D, Log,
		TEXT("[Calli3D] 3D 化完成：%d 个字块，标题列隐藏 %d 个，飞行 %d 个，共 %d 面"),
		GlyphComponents.Num(), TitleGlyphIndices.Num(), Flights.Num(), LastTotalTriangles);
}

void ACalliCalligraphyActor::ShowTitleGlyphs()
{
	if (TitleGlyphIndices.Num() == 0)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] ShowTitleGlyphs：最右列没有可显示的字块（先调 ActivateGlyphs）"));
		return;
	}

	for (int32 GlyphIndex : TitleGlyphIndices)
	{
		if (GlyphComponents.IsValidIndex(GlyphIndex))
		{
			SetGlyphVisible(GlyphComponents[GlyphIndex], true);
		}
	}

	bTitleRevealing = TitleRevealSeconds > KINDA_SMALL_NUMBER;
	TitleRevealElapsed = 0.f;

	const float StartScale = bTitleRevealing ? TitleRevealScaleFrom : 1.f;
	for (int32 GlyphIndex : TitleGlyphIndices)
	{
		if (GlyphComponents.IsValidIndex(GlyphIndex) && IsValid(GlyphComponents[GlyphIndex]))
		{
			GlyphComponents[GlyphIndex]->SetRelativeScale3D(FVector(StartScale));
		}
	}
}

void ACalliCalligraphyActor::SetGlyphVisible(UCalliGlyphComponent* Comp, bool bVisible)
{
	if (!IsValid(Comp))
	{
		return;
	}
	Comp->SetVisibility(bVisible, true);

	// 碰撞不再跟可见性挂钩：只有落到纸边的字块由 EnableGlyphGrab 打开。
	// 隐藏（标题列初始 / 消散）时顺手把抓取关掉，免得手上还抓着一个看不见的字块。
	if (!bVisible)
	{
		const int32 GlyphIndex = FindGlyphIndex(Comp);
		if (GlyphIndex != INDEX_NONE)
		{
			DisableGlyphGrab(GlyphIndex);
		}
	}
}

// ======================================================================
// 手势抓取
// ======================================================================

bool ACalliCalligraphyActor::IsGlyphGrabbableNow(int32 GlyphIndex) const
{
	if (!GlyphComponents.IsValidIndex(GlyphIndex) || !IsValid(GlyphComponents[GlyphIndex]))
	{
		return false;
	}
	// 「向外方向」只有飞到纸边的字块才有；回位时会被清零，所以它同时代表「在纸边、还没回位」
	if (!GlyphOutward.IsValidIndex(GlyphIndex) || GlyphOutward[GlyphIndex].IsNearlyZero())
	{
		return false;
	}
	if (GlyphReturnedHome.IsValidIndex(GlyphIndex) && GlyphReturnedHome[GlyphIndex])
	{
		return false;
	}
	// 还在飞 / 还在回位 / 排着队等回位
	for (const FCalliGlyphFlight& Flight : Flights)
	{
		if (Flight.GlyphIndex == GlyphIndex && Flight.bActive)
		{
			return false;
		}
	}
	for (const FCalliGlyphReturn& Returning : GlyphReturns)
	{
		if (Returning.GlyphIndex == GlyphIndex)
		{
			return false;
		}
	}
	for (const FCalliPendingReturn& Pending : PendingReturns)
	{
		if (Pending.GlyphIndex == GlyphIndex)
		{
			return false;
		}
	}
	return true;
}

bool ACalliCalligraphyActor::IsGlyphBeingGrabbed(int32 GlyphIndex) const
{
	if (!GlyphComponents.IsValidIndex(GlyphIndex) || !IsValid(GlyphPicoGrabber))
	{
		return false;
	}
	return GlyphPicoGrabber->IsGrabbed(GlyphComponents[GlyphIndex]);
}

void ACalliCalligraphyActor::EnableGlyphGrab(int32 GlyphIndex)
{
	if (!IsGlyphGrabbableNow(GlyphIndex))
	{
		return;
	}
	// 已经抓在手上时不要再重置 target / collider
	if (IsGlyphBeingGrabbed(GlyphIndex))
	{
		return;
	}

	UCalliGlyphComponent* Comp = GlyphComponents[GlyphIndex];
	const int32 Num = GlyphComponents.Num();
	if (GlyphGrabColliders.Num() < Num)
	{
		GlyphGrabColliders.SetNum(Num);
	}

	// 1) 字块自身的三角网格碰撞：落到纸边后才打开（射线/其它 overlap 用法仍然可用）
	if (bEnableGlyphCollision)
	{
		Comp->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
		Comp->SetGenerateOverlapEvents(true);
	}

	// 2) 代理碰撞盒：PICO 捏合抓取用它判定「捏合点有没有落在字块上」。
	//    细笔画用三角网格容易被捏合点漏检，用略放大的包围盒更稳。
	UBoxComponent* GrabBox = GlyphGrabColliders[GlyphIndex];
	if (!IsValid(GrabBox))
	{
		GrabBox = NewObject<UBoxComponent>(
			this, *FString::Printf(TEXT("GlyphGrabBox_%d"), GlyphIndex));
		GrabBox->SetupAttachment(Comp);
		GrabBox->SetMobility(EComponentMobility::Movable);
		GrabBox->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
		GrabBox->SetCollisionObjectType(ECC_WorldDynamic);
		GrabBox->SetCollisionResponseToAllChannels(ECR_Overlap);
		GrabBox->SetGenerateOverlapEvents(true);
		GrabBox->SetHiddenInGame(true);
		GrabBox->RegisterComponent();

		// 字块顶点在局部空间；CalcBounds(Identity) 得到的就是「相对字块原点」的包围盒，
		// 这样父级缩放、字块翻滚角都不用再换算。
		const FBoxSphereBounds LocalBounds = Comp->CalcBounds(FTransform::Identity);
		GrabBox->SetBoxExtent(LocalBounds.BoxExtent * 1.05f, false);
		GrabBox->SetRelativeLocation(LocalBounds.Origin);

		GlyphGrabColliders[GlyphIndex] = GrabBox;
	}

	// 3) PICO 捏合抓取：确保驱动组件存在，并登记这个字块
	if (!IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber = NewObject<UCalliPicoGrabComponent>(this, TEXT("GlyphPicoGrabber"));
		GlyphPicoGrabber->RegisterComponent();
	}
	GlyphPicoGrabber->RegisterGlyph(Comp, GrabBox);
}

void ACalliCalligraphyActor::DisableGlyphGrab(int32 GlyphIndex)
{
	if (!GlyphComponents.IsValidIndex(GlyphIndex))
	{
		return;
	}

	// 正被手抓着：先强制松开并注销，否则回位 / 隐藏时手的变换还会继续写回来
	if (IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber->UnregisterGlyph(GlyphComponents[GlyphIndex]);
	}

	if (UCalliGlyphComponent* Comp = GlyphComponents[GlyphIndex])
	{
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Comp->SetGenerateOverlapEvents(false);
	}

	if (GlyphGrabColliders.IsValidIndex(GlyphIndex) && IsValid(GlyphGrabColliders[GlyphIndex]))
	{
		GlyphGrabColliders[GlyphIndex]->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		GlyphGrabColliders[GlyphIndex]->SetGenerateOverlapEvents(false);
	}
}

void ACalliCalligraphyActor::RefreshGlyphGrabState()
{
	for (int32 i = 0; i < GlyphComponents.Num(); ++i)
	{
		if (IsGlyphGrabbableNow(i))
		{
			EnableGlyphGrab(i);
		}
		else if (!IsGlyphBeingGrabbed(i))
		{
			DisableGlyphGrab(i);
		}
	}
}

void ACalliCalligraphyActor::ClearGlyphGrabComponents()
{
	if (IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber->ForceReleaseAll();
	}

	for (int32 i = 0; i < GlyphGrabColliders.Num(); ++i)
	{
		UBoxComponent* Box = GlyphGrabColliders[i];
		if (!IsValid(Box))
		{
			continue;
		}
		if (IsValid(GlyphPicoGrabber) && GlyphComponents.IsValidIndex(i))
		{
			GlyphPicoGrabber->UnregisterGlyph(GlyphComponents[i]);
		}
		Box->DestroyComponent();
	}
	GlyphGrabColliders.Reset();
}

bool ACalliCalligraphyActor::ReturnGlyphHome(
	UCalliGlyphComponent* GlyphToMove, UCalliGlyphComponent* TargetGlyph, float Duration)
{
	if (!IsValid(GlyphToMove))
	{
		UE_LOG(LogCalli3D, Warning, TEXT("[Calli3D] ReturnGlyphHome：传进来的「要移动的字块」是空的"));
		return false;
	}

	// 逐项比较而不是 IndexOfByKey：避免 TObjectPtr 与裸指针比较的版本差异
	const int32 GlyphIndex = FindGlyphIndex(GlyphToMove);
	if (GlyphIndex == INDEX_NONE)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] ReturnGlyphHome：要移动的组件不属于本 Actor（或不是 3D 字块）"));
		return false;
	}
	if (!GlyphHomeLocations.IsValidIndex(GlyphIndex))
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] ReturnGlyphHome：还没记下字块 %d 的出生位置（先 ActivateGlyphs）"), GlyphIndex);
		return false;
	}

	// 目标位置：参照字的出生位置；参照字留空 / 就是自己时，回自己的出生位置
	int32 TargetIndex = GlyphIndex;
	if (IsValid(TargetGlyph))
	{
		TargetIndex = FindGlyphIndex(TargetGlyph);
		if (TargetIndex == INDEX_NONE)
		{
			UE_LOG(LogCalli3D, Warning,
				TEXT("[Calli3D] ReturnGlyphHome：作为目标位置的组件不属于本 Actor（或不是 3D 字块）"));
			return false;
		}
	}
	if (!GlyphHomeLocations.IsValidIndex(TargetIndex))
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] ReturnGlyphHome：还没记下目标字块 %d 的出生位置（先 ActivateGlyphs）"), TargetIndex);
		return false;
	}

	const FVector Home = GlyphHomeLocations[TargetIndex];
	const float Seconds = (Duration < 0.f) ? GlyphReturnSeconds : Duration;

	// 回位前先脱离手、关碰撞：回位动画每帧写相对变换，抓着不放会互相覆盖
	DisableGlyphGrab(GlyphIndex);

	// 同一个字块重复调用：只留最新这一次，从「现在这一刻的位置」重新起弧
	for (int32 i = GlyphReturns.Num() - 1; i >= 0; --i)
	{
		if (GlyphReturns[i].GlyphIndex == GlyphIndex)
		{
			GlyphReturns.RemoveAt(i);
		}
	}
	// 它自己要飞了，之前替它排的延时触发就作废
	for (int32 i = PendingReturns.Num() - 1; i >= 0; --i)
	{
		if (PendingReturns[i].GlyphIndex == GlyphIndex)
		{
			PendingReturns.RemoveAt(i);
		}
	}

	// —— 「最后两个字」的连带归位 ——
	// 两个数组同步递减：本次这个字迹从「还没归位」里移走；这次被占的那一格从「还空着」里移走。
	//   - 移走后「还没归位」还剩 1 个 → 它就是最后一个字迹，
	//     把它送到「还空着」里剩下的那一个（可能不是它自己的格子，重复字时正是如此）；
	//   - 两个数组都空了 → 本次就是最后一个；
	//   - 还剩 2 个以上 → 不动。
	const bool bWasPending = TakePendingReturnGlyph(GlyphToMove);
	TakeVacantSlotGlyph(TargetIndex);

	// 落点那一格的面片：按「格子位置」查，不看是哪个字 — 重复字也不会拿错
	UProceduralMeshComponent* ReturnCover = GetCoverForGlyphIndex(TargetIndex);

	auto IsGlyphReturning = [this](int32 Index) -> bool
	{
		for (const FCalliGlyphReturn& Returning : GlyphReturns)
		{
			if (Returning.GlyphIndex == Index)
			{
				return true;
			}
		}
		for (const FCalliPendingReturn& Pending : PendingReturns)
		{
			if (Pending.GlyphIndex == Index)
			{
				return true;
			}
		}
		return false;
	};

	if (bWasPending && PendingReturnGlyphs.Num() == 1)
	{
		const int32 LastGlyph = FindGlyphIndex(PendingReturnGlyphs[0].Get());
		const int32 LastSlot = (VacantSlotGlyphs.Num() > 0)
			? FindGlyphIndex(VacantSlotGlyphs[0].Get())
			: LastGlyph;
		if (LastGlyph != INDEX_NONE && LastSlot != INDEX_NONE
			&& GlyphHomeLocations.IsValidIndex(LastSlot) && !IsGlyphReturning(LastGlyph))
		{
			FCalliPendingReturn Pending;
			Pending.GlyphIndex = LastGlyph;
			Pending.TargetIndex = LastSlot;
			Pending.Remaining = FMath::Max(0.f, Seconds) * 0.5f;
			// 时长沿用本次手动调用的秒数，保证两次动画看起来一样快
			Pending.Duration = Seconds;
			PendingReturns.Add(Pending);

			// 两个都排进队列了，立刻清空，避免之后被当成「还没归位 / 还有空位」
			PendingReturnGlyphs.Reset();
			VacantSlotGlyphs.Reset();

			UE_LOG(LogCalli3D, Log,
				TEXT("[Calli3D] 最后两个字：字块 %d 飞一半（%.2fs）后，自动把字块 %d 送回字块 %d 的格子（%.2fs）"),
				GlyphIndex, Pending.Remaining, LastGlyph, LastSlot, Seconds);
		}
	}

	// 打断它正在进行的散开飞行：只把这一条置为不活跃，不清队列
	// （Flights 里还留着记录，UpdateFlights 才不会误以为「从来没发生过飞行」）
	for (FCalliGlyphFlight& Flight : Flights)
	{
		if (Flight.GlyphIndex == GlyphIndex)
		{
			Flight.bActive = false;
		}
	}
	// 回位后它就在纸面内部了，不再参与落点重叠的外推
	if (GlyphOutward.IsValidIndex(GlyphIndex))
	{
		GlyphOutward[GlyphIndex] = FVector2D::ZeroVector;
	}

	SetGlyphVisible(GlyphToMove, true);

	const FVector Start = GlyphToMove->GetRelativeLocation();
	const float StartRoll = GlyphToMove->GetRelativeRotation().Roll;
	const float StartScale = GlyphToMove->GetRelativeScale3D().X;

	if (Seconds <= KINDA_SMALL_NUMBER || Start.Equals(Home, 1.f))
	{
		GlyphToMove->SetRelativeLocation(Home);
		GlyphToMove->SetRelativeRotation(FRotator::ZeroRotator);
		GlyphToMove->SetRelativeScale3D(FVector(1.f));
		if (GlyphReturnedHome.IsValidIndex(GlyphIndex))
		{
			GlyphReturnedHome[GlyphIndex] = true;
		}
		UE_LOG(LogCalli3D, Log, TEXT("[Calli3D] 字块 %d 回位：瞬间落到目标位置（字块 %d 的出生位置）"),
			GlyphIndex, TargetIndex);
		NotifyGlyphReturned(GlyphIndex, ReturnCover);
		return true;
	}

	FCalliGlyphReturn Return;
	Return.GlyphIndex = GlyphIndex;
	Return.TargetGlyphIndex = TargetIndex;
	Return.Cover = ReturnCover;
	Return.Duration = Seconds;
	Return.Elapsed = 0.f;
	Return.Start = Start;
	Return.Target = Home;
	Return.StartRollDeg = StartRoll;
	Return.RollDeltaDeg = FMath::FindDeltaAngleDegrees(StartRoll, 0.f);
	Return.StartScale = StartScale;

	// 控制点：起点与目标位置的中点，在纸面（Y/Z）里朝「上」垂直拱出去。
	// 拱高按本次路程算（不是按图片大小），所以近的字轻微一弯、远的字才明显绕。
	const FVector Mid = 0.5f * (Start + Home);
	const FVector2D Delta(Home.Y - Start.Y, Home.Z - Start.Z);
	const float Dist = Delta.Size();
	FVector2D Perp(0.f, 1.f);
	if (Dist > KINDA_SMALL_NUMBER)
	{
		Perp = FVector2D(-Delta.Y / Dist, Delta.X / Dist);
		if (Perp.Y < 0.f)
		{
			Perp = -Perp;
		}
	}
	const float Arc = FMath::Max(0.f, GlyphReturnArcRatio) * Dist;
	Return.Control = FVector(Mid.X, Mid.Y + Perp.X * Arc, Mid.Z + Perp.Y * Arc);

	GlyphReturns.Add(Return);

	UE_LOG(LogCalli3D, Log,
		TEXT("[Calli3D] 字块 %d 回位：起点 (%.0f,%.0f,%.0f) → 目标位置 (%.0f,%.0f,%.0f)，%.2fs"),
		GlyphIndex, Start.X, Start.Y, Start.Z, Home.X, Home.Y, Home.Z, Seconds);
	return true;
}

void ACalliCalligraphyActor::UpdateReturns(float DeltaSeconds)
{
	// 先处理「最后两个字」的延时触发：等当前那个飞到一半，再把另一个也送回去
	for (int32 i = PendingReturns.Num() - 1; i >= 0; --i)
	{
		FCalliPendingReturn& Pending = PendingReturns[i];
		Pending.Remaining -= DeltaSeconds;
		if (Pending.Remaining > 0.f)
		{
			continue;
		}

		const int32 PendingGlyph = Pending.GlyphIndex;
		const int32 PendingTarget = Pending.TargetIndex;
		const float PendingDuration = Pending.Duration;
		PendingReturns.RemoveAt(i);

		if (!GlyphComponents.IsValidIndex(PendingGlyph) || !IsValid(GlyphComponents[PendingGlyph]))
		{
			continue;
		}
		UCalliGlyphComponent* TargetComp =
			(GlyphComponents.IsValidIndex(PendingTarget) && PendingTarget != PendingGlyph)
				? GlyphComponents[PendingTarget]
				: nullptr;
		ReturnGlyphHome(GlyphComponents[PendingGlyph], TargetComp, PendingDuration);
	}

	for (int32 i = GlyphReturns.Num() - 1; i >= 0; --i)
	{
		FCalliGlyphReturn& Return = GlyphReturns[i];
		if (!GlyphComponents.IsValidIndex(Return.GlyphIndex) || !IsValid(GlyphComponents[Return.GlyphIndex]))
		{
			GlyphReturns.RemoveAt(i);
			continue;
		}

		UCalliGlyphComponent* Comp = GlyphComponents[Return.GlyphIndex];

		Return.Elapsed += DeltaSeconds;
		const float T = (Return.Duration > 0.f)
			? FMath::Clamp(Return.Elapsed / Return.Duration, 0.f, 1.f)
			: 1.f;
		const float E = EaseInOutCubic(T);

		Comp->SetRelativeLocation(Bezier2(Return.Start, Return.Control, Return.Target, E));
		// 翻滚角按最短路径转回 0：不管它落定时被翻成多少度，都不会兜一整圈
		Comp->SetRelativeRotation(FRotator(0.f, 0.f, Return.StartRollDeg + Return.RollDeltaDeg * E));

		// 途中轻轻鼓一下再收住（T=1 时正好回到 1，落定不会突然跳一下）
		const float Pop = 1.f + FlightOvershoot * FMath::Sin(PI * T) * (1.f - T);
		Comp->SetRelativeScale3D(FVector(FMath::Lerp(Return.StartScale, 1.f, E) * Pop));

		if (T >= 1.f)
		{
			Comp->SetRelativeLocation(Return.Target);
			Comp->SetRelativeRotation(FRotator::ZeroRotator);
			Comp->SetRelativeScale3D(FVector(1.f));
			if (GlyphReturnedHome.IsValidIndex(Return.GlyphIndex))
			{
				GlyphReturnedHome[Return.GlyphIndex] = true;
			}
			const int32 ReturnedGlyph = Return.GlyphIndex;
			UProceduralMeshComponent* ReturnedCover = Return.Cover.Get();
			GlyphReturns.RemoveAt(i);
			NotifyGlyphReturned(ReturnedGlyph, IsValid(ReturnedCover) ? ReturnedCover : nullptr);
		}
	}
}

UProceduralMeshComponent* ACalliCalligraphyActor::GetCoverForGlyphIndex(int32 GlyphIndex) const
{
	if (GlyphIndex == INDEX_NONE)
	{
		return nullptr;
	}
	for (int32 i = 0; i < OccluderGlyphIndices.Num(); ++i)
	{
		if (OccluderGlyphIndices[i] == GlyphIndex
			&& InkCoverComponents.IsValidIndex(i) && IsValid(InkCoverComponents[i].Get()))
		{
			return InkCoverComponents[i].Get();
		}
	}
	return nullptr;
}

int32 ACalliCalligraphyActor::FindGlyphIndex(UCalliGlyphComponent* Glyph) const
{
	// 逐项比较而不是 IndexOfByKey：避免 TObjectPtr 与裸指针比较的版本差异
	for (int32 i = 0; i < GlyphComponents.Num(); ++i)
	{
		if (GlyphComponents[i].Get() == Glyph)
		{
			return i;
		}
	}
	return INDEX_NONE;
}

int32 ACalliCalligraphyActor::IndexOfPendingReturnGlyph(int32 GlyphIndex) const
{
	for (int32 i = 0; i < PendingReturnGlyphs.Num(); ++i)
	{
		if (FindGlyphIndex(PendingReturnGlyphs[i].Get()) == GlyphIndex)
		{
			return i;
		}
	}
	return INDEX_NONE;
}

bool ACalliCalligraphyActor::TakePendingReturnGlyph(UCalliGlyphComponent* Glyph)
{
	const int32 GlyphIndex = FindGlyphIndex(Glyph);
	if (GlyphIndex == INDEX_NONE)
	{
		return false;
	}
	const int32 Slot = IndexOfPendingReturnGlyph(GlyphIndex);
	if (Slot == INDEX_NONE)
	{
		return false;
	}
	PendingReturnGlyphs.RemoveAt(Slot);
	return true;
}

bool ACalliCalligraphyActor::TakeVacantSlotGlyph(int32 SlotGlyphIndex)
{
	for (int32 i = 0; i < VacantSlotGlyphs.Num(); ++i)
	{
		if (FindGlyphIndex(VacantSlotGlyphs[i].Get()) == SlotGlyphIndex)
		{
			VacantSlotGlyphs.RemoveAt(i);
			return true;
		}
	}
	return false;
}

bool ACalliCalligraphyActor::AreAllScatteredGlyphsReturned() const
{
	// 一个飞出字都没有 = 这张图没有「收字」任务，不算完成
	if (ScatteredGlyphIndices.Num() == 0)
	{
		return false;
	}
	for (int32 GlyphIndex : ScatteredGlyphIndices)
	{
		if (!GlyphReturnedHome.IsValidIndex(GlyphIndex) || !GlyphReturnedHome[GlyphIndex])
		{
			return false;
		}
	}
	return true;
}

void ACalliCalligraphyActor::NotifyGlyphReturned(int32 GlyphIndex, UProceduralMeshComponent* Cover)
{
	if (!GlyphComponents.IsValidIndex(GlyphIndex) || !IsValid(GlyphComponents[GlyphIndex]))
	{
		return;
	}

	OnGlyphReturned.Broadcast(GlyphComponents[GlyphIndex], Cover);

	// 完成事件：必须排在上面的单字回调之后，且整场只报一次
	if (bAllGlyphsReturnedNotified || !AreAllScatteredGlyphsReturned())
	{
		return;
	}
	bAllGlyphsReturnedNotified = true;
	OnAllGlyphsReturned();
	UE_LOG(LogCalli3D, Log,
		TEXT("[Calli3D] 全部 %d 个飞出字块已归位，触发任务完成事件"), ScatteredGlyphIndices.Num());
}

void ACalliCalligraphyActor::UpdateFlights(float DeltaSeconds)
{
	bool bAnyActive = false;
	bool bResolveLanded = false;

	for (FCalliGlyphFlight& Flight : Flights)
	{
		if (!Flight.bActive)
		{
			continue;
		}
		if (!GlyphComponents.IsValidIndex(Flight.GlyphIndex) || !IsValid(GlyphComponents[Flight.GlyphIndex]))
		{
			Flight.bActive = false;
			continue;
		}

		UCalliGlyphComponent* Comp = GlyphComponents[Flight.GlyphIndex];

		Flight.Elapsed += DeltaSeconds;
		const float LocalTime = Flight.Elapsed - Flight.Delay;
		if (LocalTime <= 0.f)
		{
			bAnyActive = true;
			continue;
		}

		const float T = (Flight.Duration > 0.f)
			? FMath::Clamp(LocalTime / Flight.Duration, 0.f, 1.f)
			: 1.f;
		const float E = EaseOutCubic(T);

		Comp->SetRelativeLocation(Bezier2(Flight.Start, Flight.Control, Flight.Target, E));

		if (!Flight.bOverlapResolve)
		{
			Comp->SetRelativeRotation(FRotator(0.f, 0.f, Flight.SpinDeg * E));

			// 飞的过程中稍微鼓一下，落定回 1
			const float Pop = 1.f + FlightOvershoot * FMath::Sin(PI * T) * (1.f - T);
			Comp->SetRelativeScale3D(FVector(Pop));
		}

		if (T >= 1.f)
		{
			Flight.bActive = false;
			Comp->SetRelativeLocation(Flight.Target);
			if (!Flight.bOverlapResolve)
			{
				Comp->SetRelativeRotation(FRotator(0.f, 0.f, Flight.SpinDeg));
				Comp->SetRelativeScale3D(FVector(1.f));
			}
			else
			{
				bResolveLanded = true;
			}
		}
		else
		{
			bAnyActive = true;
		}
	}

	if (bAnyActive)
	{
		return;
	}

	// 到这里所有飞行都落定了
	const bool bHadFlights = Flights.Num() > 0;
	Flights.Reset();

	if (!bScatterFlightsDone)
	{
		if (!bHadFlights)
		{
			return;
		}
		// 初始散开刚结束：做第一次落点重叠检查
		bScatterFlightsDone = true;
		OverlapResolvePass = 0;
		ResolveLandingOverlap();
		// 没有新的外推补位 → 这就是最终落点，开放手势抓取
		if (Flights.Num() == 0)
		{
			RefreshGlyphGrabState();
		}
		return;
	}

	if (bResolveLanded)
	{
		// 外推补位落定：再查一次（这就是「移动到位后又触发一次重叠检测」）
		ResolveLandingOverlap();
		if (Flights.Num() == 0)
		{
			RefreshGlyphGrabState();
		}
	}
}

void ACalliCalligraphyActor::UpdateTitleReveal(float DeltaSeconds)
{
	if (!bTitleRevealing)
	{
		return;
	}

	TitleRevealElapsed += DeltaSeconds;
	const float T = FMath::Clamp(TitleRevealElapsed / FMath::Max(TitleRevealSeconds, KINDA_SMALL_NUMBER), 0.f, 1.f);
	const float Scale = FMath::Lerp(TitleRevealScaleFrom, 1.f, EaseOutCubic(T));

	for (int32 GlyphIndex : TitleGlyphIndices)
	{
		if (GlyphComponents.IsValidIndex(GlyphIndex) && IsValid(GlyphComponents[GlyphIndex]))
		{
			GlyphComponents[GlyphIndex]->SetRelativeScale3D(FVector(Scale));
		}
	}

	if (T >= 1.f)
	{
		bTitleRevealing = false;
	}
}

FVector ACalliCalligraphyActor::MakeEdgeTarget(
	const FCalliGlyphBox& Box, FRandomStream& Stream, TArray<FVector2D>& UsedCenters, FVector2D& OutOutward)
{
	const float ImgW = float(FMath::Max(1, CachedResult.ImageWidth));
	const float ImgH = float(FMath::Max(1, CachedResult.ImageHeight));
	const float HalfW = 0.5f * ImgW;
	const float HalfH = 0.5f * ImgH;
	const float MinSide = FMath::Min(ImgW, ImgH);
	const float Offset = EdgeScatterOffsetRatio * MinSide;
	const float Jitter = EdgeScatterJitterRatio * MinSide;
	const float GlyphHalf = 0.5f * float(FMath::Max(Box.Width(), Box.Height()));

	FVector2D Best(0.f, 0.f);
	FVector2D BestOutward(0.f, 1.f);

	// 纯随机取点；只做「别和已落点撞在一起」的有限重试，保持随机感
	for (int32 Attempt = 0; Attempt < 24; ++Attempt)
	{
		const float EdgePick = Stream.FRand();
		const float Along = Stream.FRandRange(-0.5f, 0.5f);

		FVector2D Point;
		FVector2D Outward;
		if (EdgePick < 0.25f)
		{
			Point = FVector2D(-HalfW - Offset, Along * ImgH);       // 左边
			Outward = FVector2D(-1.f, 0.f);
		}
		else if (EdgePick < 0.5f)
		{
			Point = FVector2D(HalfW + Offset, Along * ImgH);        // 右边
			Outward = FVector2D(1.f, 0.f);
		}
		else if (EdgePick < 0.75f)
		{
			Point = FVector2D(Along * ImgW, HalfH + Offset);        // 上边
			Outward = FVector2D(0.f, 1.f);
		}
		else
		{
			Point = FVector2D(Along * ImgW, -HalfH - Offset);       // 下边
			Outward = FVector2D(0.f, -1.f);
		}

		Point += FVector2D(
			Stream.FRandRange(-Jitter, Jitter),
			Stream.FRandRange(-Jitter, Jitter));

		bool bClear = true;
		for (const FVector2D& Used : UsedCenters)
		{
			if (FVector2D::Distance(Used, Point) < GlyphHalf * 2.2f)
			{
				bClear = false;
				break;
			}
		}

		Best = Point;
		BestOutward = Outward;
		if (bClear)
		{
			break;
		}
	}

	UsedCenters.Add(Best);
	OutOutward = BestOutward;

	// 局部坐标：Y = 右、Z = 上
	return FVector(0.f, Best.X, Best.Y);
}

void ACalliCalligraphyActor::ResolveLandingOverlap()
{
	if (!bResolveLandingOverlap || !CachedResult.bSuccess)
	{
		return;
	}

	const int32 MaxPasses = FMath::Max(0, MaxOverlapResolvePasses);
	if (MaxPasses <= 0)
	{
		return;
	}

	/** 一个字块在纸面（Y/Z）上的轴对齐包围盒：翻滚角并入半宽半高，偏保守但够用 */
	struct FGlyphRect
	{
		int32 Index = INDEX_NONE;
		FVector2D Center = FVector2D::ZeroVector;   // X = Y 坐标（右），Y = Z 坐标（上）
		FVector2D Half = FVector2D::ZeroVector;     // X = Y 方向半宽，Y = Z 方向半高
		FVector2D Outward = FVector2D::ZeroVector;  // 所在边的向外方向
		float GlyphSize = 0.f;                      // 字块短边，用来算额外间距
	};

	TArray<FGlyphRect> Rects;
	Rects.Reserve(GlyphComponents.Num());

	for (int32 i = 0; i < GlyphComponents.Num(); ++i)
	{
		if (!IsValid(GlyphComponents[i]) || !CachedResult.Boxes.IsValidIndex(i))
		{
			continue;
		}
		// 只有「飞到纸边」的字块有向外方向；原地字块和标题列不参与（它们本来就在纸面内部）
		if (!GlyphOutward.IsValidIndex(i) || GlyphOutward[i].IsNearlyZero())
		{
			continue;
		}
		// 正被手抓着的字块不参与外推：否则会把手里的字块推走
		if (IsGlyphBeingGrabbed(i))
		{
			continue;
		}

		const FCalliGlyphBox& Box = CachedResult.Boxes[i];
		const float HalfW = 0.5f * float(FMath::Max(1, Box.Width()));
		const float HalfH = 0.5f * float(FMath::Max(1, Box.Height()));
		const float Rad = FMath::DegreesToRadians(GlyphComponents[i]->GetRelativeRotation().Roll);
		const float AbsCos = FMath::Abs(FMath::Cos(Rad));
		const float AbsSin = FMath::Abs(FMath::Sin(Rad));
		const FVector Loc = GlyphComponents[i]->GetRelativeLocation();

		FGlyphRect Rect;
		Rect.Index = i;
		Rect.Center = FVector2D(Loc.Y, Loc.Z);
		Rect.Half = FVector2D(
			AbsCos * HalfW + AbsSin * HalfH,
			AbsSin * HalfW + AbsCos * HalfH);
		Rect.Outward = GlyphOutward[i];
		Rect.GlyphSize = 2.f * FMath::Min(HalfW, HalfH);
		Rects.Add(Rect);
	}

	if (Rects.Num() < 2)
	{
		return;
	}

	// 找穿透最深（重叠面积最大）的一对
	int32 BestA = INDEX_NONE;
	int32 BestB = INDEX_NONE;
	float BestPenY = 0.f;
	float BestPenZ = 0.f;
	float BestArea = 0.f;

	for (int32 A = 0; A < Rects.Num(); ++A)
	{
		for (int32 B = A + 1; B < Rects.Num(); ++B)
		{
			const float PenY =
				FMath::Min(Rects[A].Center.X + Rects[A].Half.X, Rects[B].Center.X + Rects[B].Half.X) -
				FMath::Max(Rects[A].Center.X - Rects[A].Half.X, Rects[B].Center.X - Rects[B].Half.X);
			const float PenZ =
				FMath::Min(Rects[A].Center.Y + Rects[A].Half.Y, Rects[B].Center.Y + Rects[B].Half.Y) -
				FMath::Max(Rects[A].Center.Y - Rects[A].Half.Y, Rects[B].Center.Y - Rects[B].Half.Y);
			if (PenY <= 0.f || PenZ <= 0.f)
			{
				continue;
			}

			const float Area = PenY * PenZ;
			// 面积门槛：包围盒擦碰一两像素不算重叠，否则每个擦边都会触发一次外推
			const float SmallerArea = 4.f * FMath::Min(
				Rects[A].Half.X * Rects[A].Half.Y,
				Rects[B].Half.X * Rects[B].Half.Y);
			if (Area < FMath::Max(0.f, OverlapToleranceRatio) * SmallerArea)
			{
				continue;
			}

			if (Area > BestArea)
			{
				BestArea = Area;
				BestA = A;
				BestB = B;
				BestPenY = PenY;
				BestPenZ = PenZ;
			}
		}
	}

	if (BestA == INDEX_NONE)
	{
		UE_LOG(LogCalli3D, Log,
			TEXT("[Calli3D] 落点重叠检查（第 %d 次）：%d 个飞出字块，无重叠"),
			OverlapResolvePass + 1, Rects.Num());
		return;
	}

	if (OverlapResolvePass >= MaxPasses)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] 落点重叠：已外推 %d 次仍有重叠，停止（可调大 MaxOverlapResolvePasses，或减小 EdgeScatterJitterRatio）"),
			OverlapResolvePass);
		return;
	}

	// 选其中离图心更远的那个来移动：让已经在外圈的那个继续待在外圈，把重叠往外圈让开
	FGlyphRect Mover = Rects[BestA];
	FGlyphRect Other = Rects[BestB];
	if (Other.Center.SizeSquared() > Mover.Center.SizeSquared())
	{
		Swap(Mover, Other);
	}

	// 方向：在「落点所在边的向外方向」±OverlapResolveMaxAngleDeg 的锥内，取尽量「远离对方中心」的角度。
	// 斜着擦碰时按轴硬推要推一大段，多推几次就越弹越远；允许斜着推，推力短得多。
	FVector2D Outward = Mover.Outward;
	if (Outward.IsNearlyZero())
	{
		Outward = FVector2D(0.f, Mover.Center.Y >= 0.f ? 1.f : -1.f);
	}
	Outward = Outward.GetSafeNormal();
	const float OutAngle = FMath::Atan2(Outward.Y, Outward.X);
	const float MaxRad = FMath::DegreesToRadians(FMath::Clamp(OverlapResolveMaxAngleDeg, 0.f, 60.f));

	float UseAngle = OutAngle;
	const FVector2D FromOther = Mover.Center - Other.Center;
	if (!FromOther.IsNearlyZero())
	{
		const float Desired = FMath::Atan2(FromOther.Y, FromOther.X);
		UseAngle = OutAngle + FMath::Clamp(
			FMath::FindDeltaAngleRadians(OutAngle, Desired), -MaxRad, MaxRad);
	}
	const FVector2D Dir(FMath::Cos(UseAngle), FMath::Sin(UseAngle));

	// 沿 Dir 走多远才完全离开对方：把对方当成「半轴 = 两框半宽半高之和」的盒子，
	// 求射线从盒内穿出的最短参数（等价于原来的「完全越过」公式，只是方向不再限死正交）
	const FVector2D Rel = Mover.Center - Other.Center;
	const FVector2D Sum = Mover.Half + Other.Half;
	float ExitT = TNumericLimits<float>::Max();
	if (FMath::Abs(Dir.X) > KINDA_SMALL_NUMBER)
	{
		ExitT = FMath::Min(ExitT, (FMath::Sign(Dir.X) * Sum.X - Rel.X) / Dir.X);
	}
	if (FMath::Abs(Dir.Y) > KINDA_SMALL_NUMBER)
	{
		ExitT = FMath::Min(ExitT, (FMath::Sign(Dir.Y) * Sum.Y - Rel.Y) / Dir.Y);
	}
	if (ExitT == TNumericLimits<float>::Max())
	{
		ExitT = 0.f;
	}

	// 只推「刚好分开」的距离，再多留一点空隙，避免落定后又判成重叠
	const float PushDist = FMath::Max(0.f, ExitT)
		+ FMath::Max(1.f, OverlapResolveGapRatio * FMath::Max(1.f, Mover.GlyphSize));

	UCalliGlyphComponent* Comp = GlyphComponents[Mover.Index];
	if (!IsValid(Comp))
	{
		return;
	}

	FCalliGlyphFlight Flight;
	Flight.GlyphIndex = Mover.Index;
	Flight.bActive = true;
	Flight.bOverlapResolve = true;
	Flight.Delay = 0.f;
	Flight.Duration = FMath::Max(OverlapResolveSeconds, 0.f);
	Flight.Start = Comp->GetRelativeLocation();
	Flight.Target = Flight.Start + FVector(0.f, Dir.X * PushDist, Dir.Y * PushDist);
	Flight.Control = 0.5f * (Flight.Start + Flight.Target);   // 直线滑出去，不绕弧
	Flight.SpinDeg = Comp->GetRelativeRotation().Roll;        // 补位不重播翻转
	Flights.Add(Flight);

	const TCHAR* DirName = (Outward.X < 0.f) ? TEXT("左(-Y)")
		: (Outward.X > 0.f) ? TEXT("右(+Y)")
		: (Outward.Y > 0.f) ? TEXT("上(+Z)")
		: TEXT("下(-Z)");
	const float OffsetDeg = FMath::RadiansToDegrees(FMath::FindDeltaAngleRadians(OutAngle, UseAngle));

	UE_LOG(LogCalli3D, Log,
		TEXT("[Calli3D] 落点重叠：第 %d 次检查，字块 #%d 与 #%d 重叠（穿透 %.0f × %.0fpx），把 #%d 沿 %s 偏 %.0f° 外推 %.0fpx"),
		OverlapResolvePass + 1, Mover.Index, Other.Index, BestPenY, BestPenZ,
		Mover.Index, DirName, OffsetDeg, PushDist);

	++OverlapResolvePass;
}

// ======================================================================
// 分列
// ======================================================================

void ACalliCalligraphyActor::BuildColumns(const TArray<FCalliGlyphBox>& Boxes)
{
	Columns.Reset();

	const int32 Num = Boxes.Num();
	if (Num == 0)
	{
		return;
	}

	const bool bVertical = bVerticalTextLayout;

	// 提取阶段已经按「墨量投影列带」给每个字块标了列号，直接照它聚列。
	// 不要再按 bbox 重叠自己聚一次：一个宽框越过隔壁列（标题列的小字被并进正文字块），
	// 就会把相邻两列并成一列，最后少一整列（23.png 就是这么丢的）。
	if (CachedResult.GlyphColumns.Num() == Num)
	{
		TMap<int32, int32> SlotBySource;
		for (int32 GlyphIndex = 0; GlyphIndex < Num; ++GlyphIndex)
		{
			const FCalliGlyphBox& Box = Boxes[GlyphIndex];
			const int32 Lo = bVertical ? Box.X0 : Box.Y0;
			const int32 Hi = bVertical ? Box.X1 : Box.Y1;
			const float Center = bVertical ? Box.CenterX() : Box.CenterY();
			const int32 Source = CachedResult.GlyphColumns[GlyphIndex];

			int32 Slot = INDEX_NONE;
			if (const int32* Found = SlotBySource.Find(Source))
			{
				Slot = *Found;
			}
			else
			{
				Columns.AddDefaulted();
				Slot = Columns.Num() - 1;
				SlotBySource.Add(Source, Slot);
				FCalliColumn& NewColumn = Columns[Slot];
				NewColumn.MinAlong = Lo;
				NewColumn.MaxAlong = Hi;
			}

			FCalliColumn& Column = Columns[Slot];
			Column.MinAlong = FMath::Min(Column.MinAlong, Lo);
			Column.MaxAlong = FMath::Max(Column.MaxAlong, Hi);
			Column.SumCenter += Center;
			Column.GlyphIndices.Add(GlyphIndex);
		}

		for (FCalliColumn& Column : Columns)
		{
			Column.Center = Column.SumCenter / float(FMath::Max(1, Column.GlyphIndices.Num()));
			Column.GlyphIndices.Sort([&Boxes, bVertical](int32 A, int32 B)
				{
					return bVertical
						? Boxes[A].CenterY() < Boxes[B].CenterY()
						: Boxes[A].CenterX() < Boxes[B].CenterX();
				});
		}

		Columns.Sort([bVertical](const FCalliColumn& A, const FCalliColumn& B)
			{
				return bVertical ? (A.Center > B.Center) : (A.Center < B.Center);
			});
		return;
	}

	TArray<int32> Order;
	Order.Reserve(Num);
	for (int32 i = 0; i < Num; ++i)
	{
		Order.Add(i);
	}
	Order.Sort([&Boxes, bVertical](int32 A, int32 B)
		{
			return bVertical
				? Boxes[A].CenterX() < Boxes[B].CenterX()
				: Boxes[A].CenterY() < Boxes[B].CenterY();
		});

	for (int32 GlyphIndex : Order)
	{
		const FCalliGlyphBox& Box = Boxes[GlyphIndex];
		const int32 Lo = bVertical ? Box.X0 : Box.Y0;
		const int32 Hi = bVertical ? Box.X1 : Box.Y1;
		const float Center = bVertical ? Box.CenterX() : Box.CenterY();

		int32 BestColumn = INDEX_NONE;
		float BestOverlap = 0.f;

		for (int32 ColumnIndex = 0; ColumnIndex < Columns.Num(); ++ColumnIndex)
		{
			const FCalliColumn& Column = Columns[ColumnIndex];
			const int32 Overlap = FMath::Min(Hi, Column.MaxAlong) - FMath::Max(Lo, Column.MinAlong);
			const int32 MinLength = FMath::Min(Hi - Lo, Column.MaxAlong - Column.MinAlong);
			if (Overlap > 0 && MinLength > 0
				&& float(Overlap) > ColumnOverlapRatio * float(MinLength)
				&& float(Overlap) > BestOverlap)
			{
				BestOverlap = float(Overlap);
				BestColumn = ColumnIndex;
			}
		}

		if (BestColumn == INDEX_NONE)
		{
			FCalliColumn NewColumn;
			NewColumn.MinAlong = Lo;
			NewColumn.MaxAlong = Hi;
			NewColumn.SumCenter = Center;
			NewColumn.GlyphIndices.Add(GlyphIndex);
			Columns.Add(NewColumn);
		}
		else
		{
			FCalliColumn& Column = Columns[BestColumn];
			Column.MinAlong = FMath::Min(Column.MinAlong, Lo);
			Column.MaxAlong = FMath::Max(Column.MaxAlong, Hi);
			Column.SumCenter += Center;
			Column.GlyphIndices.Add(GlyphIndex);
		}
	}

	for (FCalliColumn& Column : Columns)
	{
		Column.Center = Column.SumCenter / float(FMath::Max(1, Column.GlyphIndices.Num()));
		Column.GlyphIndices.Sort([&Boxes, bVertical](int32 A, int32 B)
			{
				return bVertical
					? Boxes[A].CenterY() < Boxes[B].CenterY()
					: Boxes[A].CenterX() < Boxes[B].CenterX();
			});
	}

	// 竖排：列按 X 从右到左；横排：行按 Y 从上到下
	Columns.Sort([bVertical](const FCalliColumn& A, const FCalliColumn& B)
		{
			return bVertical ? A.Center > B.Center : A.Center < B.Center;
		});
}

int32 ACalliCalligraphyActor::GetRegionForColumn(int32 ColumnIndex) const
{
	const int32 Num = Columns.Num();
	if (Num <= 1)
	{
		// 只有一列时没有「两端」可言，按保留列处理
		return 0;
	}
	if (ColumnIndex <= 0)
	{
		return 2;
	}
	if (ColumnIndex >= Num - 1)
	{
		return 0;
	}
	return 1;
}

void ACalliCalligraphyActor::BuildTextMaskTexture(
	const TArray<uint8>& Mask, int32 ImageW, int32 ImageH, float StrokeWidthPx)
{
	TextMaskTexture = nullptr;

	if (!bShowSourceImage || ImageW <= 0 || ImageH <= 0)
	{
		return;
	}
	if (Mask.Num() != ImageW * ImageH || Columns.Num() == 0)
	{
		return;
	}

	const bool bVertical = bVerticalTextLayout;

	TArray<float> ColumnCenters;
	TArray<int32> ColumnRegions;
	ColumnCenters.Reserve(Columns.Num());
	ColumnRegions.Reserve(Columns.Num());
	for (int32 ColumnIndex = 0; ColumnIndex < Columns.Num(); ++ColumnIndex)
	{
		ColumnCenters.Add(Columns[ColumnIndex].Center);
		ColumnRegions.Add(GetRegionForColumn(ColumnIndex));
	}

	// 1) 每个墨迹像素归到最近的一列，记下区域号（255 = 非墨迹）
	TArray<uint8> RegionOf;
	RegionOf.Init(255, ImageW * ImageH);
	TArray<int32> InkPixels;
	InkPixels.Reserve(ImageW * ImageH / 10);

	for (int32 Y = 0; Y < ImageH; ++Y)
	{
		const int32 Row = Y * ImageW;
		for (int32 X = 0; X < ImageW; ++X)
		{
			const int32 Index = Row + X;
			if (!Mask[Index])
			{
				continue;
			}

			const float Axis = bVertical ? float(X) : float(Y);
			int32 Best = 0;
			float BestDist = TNumericLimits<float>::Max();
			for (int32 ColumnIndex = 0; ColumnIndex < ColumnCenters.Num(); ++ColumnIndex)
			{
				const float Dist = FMath::Abs(Axis - ColumnCenters[ColumnIndex]);
				if (Dist < BestDist)
				{
					BestDist = Dist;
					Best = ColumnIndex;
				}
			}

			RegionOf[Index] = uint8(ColumnRegions[Best]);
			InkPixels.Add(Index);
		}
	}

	// 2) 往外胀 1~4 像素：把墨迹的抗锯齿边缘一起盖住，避免隐藏后留一圈灰边
	//    半径 = 实测笔画宽 × 0.3：笔画越粗，边缘那圈过渡像素越宽，胀得也要多一点。
	const int32 Radius = FMath::Clamp(FMath::RoundToInt(StrokeWidthPx * 0.3f), 1, 4);
	TArray<uint8> Final = RegionOf;
	for (int32 Index : InkPixels)
	{
		const int32 X = Index % ImageW;
		const int32 Y = Index / ImageW;
		const uint8 Region = RegionOf[Index];

		for (int32 Dy = -Radius; Dy <= Radius; ++Dy)
		{
			const int32 Ny = Y + Dy;
			if (Ny < 0 || Ny >= ImageH)
			{
				continue;
			}
			for (int32 Dx = -Radius; Dx <= Radius; ++Dx)
			{
				const int32 Nx = X + Dx;
				if (Nx < 0 || Nx >= ImageW)
				{
					continue;
				}
				uint8& Target = Final[Ny * ImageW + Nx];
				if (Target == 255)
				{
					Target = Region;
				}
			}
		}
	}

	// 3) 写进贴图：R=最左列、G=中间列、B=最右列（线性空间，不带 sRGB）
	UTexture2D* Tex = UTexture2D::CreateTransient(ImageW, ImageH, PF_B8G8R8A8);
	if (!Tex)
	{
		return;
	}
	Tex->SRGB = false;
	Tex->Filter = TF_Bilinear;
	Tex->AddressX = TA_Clamp;
	Tex->AddressY = TA_Clamp;
	Tex->NeverStream = true;

	if (Tex->GetPlatformData() && Tex->GetPlatformData()->Mips.Num() > 0)
	{
		FTexture2DMipMap& Mip = Tex->GetPlatformData()->Mips[0];
		if (uint8* Dst = static_cast<uint8*>(Mip.BulkData.Lock(LOCK_READ_WRITE)))
		{
			FMemory::Memzero(Dst, int64(ImageW) * int64(ImageH) * 4);

			const int32 PixelCount = ImageW * ImageH;
			for (int32 Index = 0; Index < PixelCount; ++Index)
			{
				const uint8 Region = Final[Index];
				// FColor / PF_B8G8R8A8 的内存顺序是 B,G,R,A
				if (Region == 0)
				{
					Dst[Index * 4 + 2] = 255; // R
				}
				else if (Region == 1)
				{
					Dst[Index * 4 + 1] = 255; // G
				}
				else if (Region == 2)
				{
					Dst[Index * 4 + 0] = 255; // B
				}
				Dst[Index * 4 + 3] = 255;
			}

			Mip.BulkData.Unlock();
		}
	}

	Tex->UpdateResource();
	TextMaskTexture = Tex;
}

// ======================================================================
// 摆放 / 路径
// ======================================================================

void ACalliCalligraphyActor::PlaceInFrontOfPlayer()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	APlayerController* PC = World->GetFirstPlayerController();
	if (!PC)
	{
		UE_LOG(LogCalli3D, Warning, TEXT("[Calli3D] 没有 PlayerController，跳过自动摆放"));
		return;
	}

	FVector CamLoc = FVector::ZeroVector;
	FRotator CamRot = FRotator::ZeroRotator;
	PC->GetPlayerViewPoint(CamLoc, CamRot);

	// 只对齐 yaw：面板保持竖直，像一幅挂起来的字
	const FRotator YawOnly(0.f, CamRot.Yaw, 0.f);
	const FVector Loc = CamLoc + YawOnly.Vector() * PlaceDistanceCm + FVector(0.f, 0.f, PlaceHeightOffsetCm);

	SetActorLocationAndRotation(Loc, YawOnly, false, nullptr, ETeleportType::TeleportPhysics);
	UE_LOG(LogCalli3D, Log, TEXT("[Calli3D] 面板摆到 %s（yaw=%.1f）"), *Loc.ToString(), YawOnly.Yaw);
}

void ACalliCalligraphyActor::ClearGlyphs()
{
	// 先拆抓取组件（代理盒是字块的子组件，字块销毁后盒子会变成孤儿）
	ClearGlyphGrabComponents();

	for (TObjectPtr<UCalliGlyphComponent>& Comp : GlyphComponents)
	{
		if (IsValid(Comp))
		{
			Comp->DestroyComponent();
		}
	}
	GlyphComponents.Reset();
	GlyphSignatures.Reset();
	GlyphMIDs.Reset();

	ClearInkCovers();

	TitleGlyphIndices.Reset();
	Flights.Reset();
	GlyphHomeLocations.Reset();
	GlyphReturns.Reset();
	PendingReturns.Reset();
	PendingReturnGlyphs.Reset();
	VacantSlotGlyphs.Reset();
	ScatteredGlyphIndices.Reset();
	GlyphReturnedHome.Reset();
	bAllGlyphsReturnedNotified = false;
	GlyphOutward.Reset();
	bScatterFlightsDone = false;
	OverlapResolvePass = 0;
	bTitleRevealing = false;
	TitleRevealElapsed = 0.f;

	if (IsValid(ImagePlaneComponent))
	{
		ImagePlaneComponent->ClearAllMeshSections();
	}
	ImagePlaneMID = nullptr;
	LastTotalTriangles = 0;
}

FString ACalliCalligraphyActor::ResolveImagePath(const FString& InPath) const
{
	if (InPath.IsEmpty())
	{
		return FString();
	}

	TArray<FString> Candidates;
	const FString Trimmed = InPath.TrimStartAndEnd();

	if (FPaths::IsRelative(Trimmed))
	{
		// 运行时随包分发的图片放在 Content 下（DefaultGame.ini 里声明为 NonUFS）
		Candidates.Add(FPaths::Combine(FPaths::ProjectContentDir(), Trimmed));
		Candidates.Add(FPaths::Combine(FPaths::ProjectDir(), Trimmed));
	}
	else
	{
		Candidates.Add(Trimmed);
		Candidates.Add(FPaths::Combine(FPaths::ProjectContentDir(), Trimmed));
	}

	for (const FString& Candidate : Candidates)
	{
		if (FPaths::FileExists(Candidate))
		{
			return FPaths::ConvertRelativePathToFull(Candidate);
		}
	}

	UE_LOG(LogCalli3D, Error, TEXT("[Calli3D] 找不到图片：%s（试过：%s）"), *InPath,
		*FString::Join(Candidates, TEXT(" | ")));
	return FString();
}

// ======================================================================
// 重建
// ======================================================================

void ACalliCalligraphyActor::Rebuild()
{
	// 作废上一次还没回来的任务（同一个 Actor 连点两次时，旧结果直接丢掉）
	const int32 Gen = ++BuildGeneration;

	// 关卡里已有的 Actor 实例可能序列化着空的材质指针（这两个属性是后加的默认值），
	// 但构造函数里的默认值只影响新建实例，所以这里再兜一次，避免又回退成引擎灰格材质。
	if (!GlyphMaterial)
	{
		GlyphMaterial = LoadObject<UMaterialInterface>(
			nullptr, TEXT("/Game/Calli3D/Materials/M_CalliInk.M_CalliInk"));
	}
	if (!ImagePlaneMaterial)
	{
		ImagePlaneMaterial = LoadObject<UMaterialInterface>(
			nullptr, TEXT("/Game/Calli3D/Materials/M_CalliImagePlane.M_CalliImagePlane"));
	}

	// 挂了数据资产：图片路径优先用资产里的，正文列数 / 每列字数一起带进提取参数。
	// 资产里的路径留空时回落到 Actor 自己的 SourceImagePath（方便临时换图调试）。
	FString ImagePath = SourceImagePath;
	int32 InBodyColumnCount = 0;
	int32 InCharactersPerColumn = 0;
	if (ArtworkAsset)
	{
		if (!ArtworkAsset->SourceImagePath.IsEmpty())
		{
			ImagePath = ArtworkAsset->SourceImagePath;
		}
		InBodyColumnCount = ArtworkAsset->BodyColumnCount;
		InCharactersPerColumn = ArtworkAsset->CharactersPerColumn;
	}

	const FString Path = ResolveImagePath(ImagePath);
	if (Path.IsEmpty())
	{
		LastDiagnostic = FString::Printf(TEXT("找不到图片：%s"), *ImagePath);
		return;
	}

	// 参数全部拷成副本塞进后台任务：后台线程只读这些副本，绝不碰 this / 任何 UObject
	FCalliExtractParams Params;
	Params.bAutoKernelSize = bAutoKernelSize;
	Params.ClosingKernel = ClosingKernel;
	Params.SauvolaWindow = SauvolaWindow;
	Params.SauvolaK = SauvolaK;
	Params.DensitySpillRatio = DensitySpillRatio;
	Params.WeakDensityFloor = WeakDensityFloor;
	Params.DensityBgKernelRatio = DensityBgKernelRatio;
	Params.MinBlobStrokeSquares = MinBlobStrokeSquares;
	Params.MaxBlobCoverage = MaxBlobCoverage;
	Params.bForcePolarity = bForcePolarity;
	Params.bInvertImage = bInvertImage;
	Params.bUseConnectedCluster = bUseConnectedCluster;
	Params.MaxGlyphs = MaxGlyphs;
	Params.GlyphDedupMinNovelRatio = GlyphDedupMinNovelRatio;
	Params.bMergeGlyphFragments = bMergeGlyphFragments;
	Params.bVerticalTextLayout = bVerticalTextLayout;
	Params.FragmentMergeGapRatio = FragmentMergeGapRatio;
	Params.FragmentMergeMaxSizeRatio = FragmentMergeMaxSizeRatio;
	Params.SmallStrokeAdoptPerpRatio = SmallStrokeAdoptPerpRatio;
	Params.BodyColumnCount = InBodyColumnCount;
	Params.CharactersPerColumn = InCharactersPerColumn;

	FCalliMeshParams MeshParams;
	MeshParams.ReliefHeightRatio = ReliefHeightRatio;
	MeshParams.BaseThicknessRatio = BaseThicknessRatio;
	MeshParams.EdgeRoundRatio = EdgeRoundRatio;
	MeshParams.ReliefWidthRatio = ReliefWidthRatio;
	MeshParams.DomeHeightRatio = DomeHeightRatio;
	MeshParams.EdgeSmoothRatio = EdgeSmoothRatio;
	MeshParams.OutlineDensity = OutlineDensity;
	MeshParams.MinDensityHeightFactor = MinDensityHeightFactor;
	MeshParams.DensityHeightGamma = DensityHeightGamma;
	MeshParams.DensityNormPercentile = DensityNormPercentile;
	MeshParams.TriangleBudget = TriangleBudgetPerGlyph;
	MeshParams.MinCellsPerStroke = MinCellsPerStroke;
	MeshParams.PixelStep = ForcedPixelStep;

	const int32 InMaxSide = MaxSidePixels;
	const int32 InPerGlyphBudget = TriangleBudgetPerGlyph;
	const int32 InTotalBudget = MaxTotalTriangles;

	TSharedPtr<FCalliBuildResult> Out = MakeShared<FCalliBuildResult>();
	Out->Generation = Gen;
	TWeakObjectPtr<ACalliCalligraphyActor> WeakThis(this);

	UE_LOG(LogCalli3D, Log, TEXT("[Calli3D] 开始后台重建（第 %d 代）：%s"), Gen, *Path);
	if (InBodyColumnCount > 0 && InCharactersPerColumn > 0)
	{
		UE_LOG(LogCalli3D, Log,
			TEXT("[Calli3D] 数据资产生效：正文 %d 列 × %d 字（共 %d 字），按字数强制切字"),
			InBodyColumnCount, InCharactersPerColumn, InBodyColumnCount * InCharactersPerColumn);
	}

	AsyncTask(ENamedThreads::AnyBackgroundHiPriTask,
		[Out, WeakThis, Path, InMaxSide, InPerGlyphBudget, InTotalBudget, Params, MeshParams]()
		{
			const double T0 = FPlatformTime::Seconds();

			// 算完（不管成功失败）一律回游戏线程交作业
			auto Finish = [&Out, &WeakThis]()
			{
				AsyncTask(ENamedThreads::GameThread, [WeakThis, Out]()
				{
					if (ACalliCalligraphyActor* Actor = WeakThis.Get())
					{
						Actor->ApplyBuildResult(MoveTemp(*Out));
					}
				});
			};

			FCalliGrayImage Gray;
			FCalliColorImage Color;
			FString LoadError;
			if (!FCalliExtractor::LoadGrayImage(Path, InMaxSide, Gray, LoadError, &Color))
			{
				Out->Error = LoadError;
				Finish();
				return;
			}

			FCalliExtractResult Result;
			if (!FCalliExtractor::Extract(Gray, Params, Result))
			{
				Out->Error = FString::Printf(TEXT("提取失败：%s"), *Result.Diagnostic);
				Finish();
				return;
			}

			Out->ImageWidth = Result.Width;
			Out->ImageHeight = Result.Height;
			Out->StrokeWidthPx = Result.StrokeWidthPx;
			Out->Diagnostic = Result.Diagnostic;
			Out->Source = MoveTemp(Gray);
			Out->Color = MoveTemp(Color);

			// 每字预算：总预算开着就按字数平分（两者取小），兜底不低于 64
			int32 EffectiveBudget = FMath::Max(InPerGlyphBudget, 64);
			if (InTotalBudget > 0 && Result.Glyphs.Num() > 0)
			{
				EffectiveBudget = FMath::Min(EffectiveBudget,
					FMath::Max(InTotalBudget / Result.Glyphs.Num(), 64));
			}
			Out->EffectiveBudgetPerGlyph = EffectiveBudget;

			FCalliMeshParams JobMeshParams = MeshParams;
			JobMeshParams.TriangleBudget = EffectiveBudget;

			Out->Boxes.Reserve(Result.Glyphs.Num());
			Out->Meshes.Reserve(Result.Glyphs.Num());

			// 列号要跟 Boxes 一一对应：某个字块网格建失败被跳过时，列号也要跟着跳
			const bool bHasColumnMap = (Result.GlyphColumns.Num() == Result.Glyphs.Num());
			if (bHasColumnMap)
			{
				Out->GlyphColumns.Reserve(Result.Glyphs.Num());
			}

			for (int32 BoxIndex = 0; BoxIndex < Result.Glyphs.Num(); ++BoxIndex)
			{
				const FCalliGlyphBox& Box = Result.Glyphs[BoxIndex];

				TArray<float> GlyphDensity;
				int32 GlyphW = 0;
				int32 GlyphH = 0;
				FCalliExtractor::ExtractGlyphDensity(Result, Box, BoxIndex, GlyphDensity, GlyphW, GlyphH);

				FCalliMeshData Mesh;
				if (!FCalliMeshBuilder::Build(GlyphDensity, GlyphW, GlyphH, JobMeshParams, Mesh))
				{
					continue;
				}

				const int32 Tris = Mesh.Triangles.Num() / 3;
				if (Tris > EffectiveBudget)
				{
					++Out->OverBudgetCount;
				}
				Out->TotalTriangles += Tris;
				Out->Boxes.Add(Box);
				Out->Meshes.Add(MoveTemp(Mesh));
				if (bHasColumnMap)
				{
					Out->GlyphColumns.Add(Result.GlyphColumns[BoxIndex]);
				}
			}

			// 建完网格后才能把墨迹遮罩搬走（ExtractGlyphDensity 还要用 Result）
			Out->Mask = MoveTemp(Result.Mask);

			Out->bSuccess = true;
			UE_LOG(LogCalli3D, Log,
				TEXT("[Calli3D] 后台重建完成（第 %d 代）：%d 个字 %d 面，每字预算 %d，耗时 %.0f ms（游戏线程未阻塞）"),
				Out->Generation, Out->Meshes.Num(), Out->TotalTriangles, EffectiveBudget,
				(FPlatformTime::Seconds() - T0) * 1000.0);

			Finish();
		});
}

void ACalliCalligraphyActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// 让还在跑的后台任务回来时直接丢弃（它只通过 WeakThis 摸到 Actor）
	++BuildGeneration;
	Super::EndPlay(EndPlayReason);
}

void ACalliCalligraphyActor::ApplyBuildResult(FCalliBuildResult In)
{
	if (In.Generation != BuildGeneration)
	{
		UE_LOG(LogCalli3D, Log, TEXT("[Calli3D] 丢弃过期的重建结果（第 %d 代，当前第 %d 代）"),
			In.Generation, BuildGeneration);
		return;
	}

	if (!In.bSuccess)
	{
		LastDiagnostic = In.Error;
		UE_LOG(LogCalli3D, Error, TEXT("[Calli3D] %s"), *In.Error);
		return;
	}

	const double TimeStart = FPlatformTime::Seconds();

	LastDiagnostic = In.Diagnostic;
	UE_LOG(LogCalli3D, Log, TEXT("[Calli3D] 提取完成：%s"), *In.Diagnostic);

	// 旧字块/面片/平面留到新数据到齐才清
	ClearGlyphs();

	// 先按新数据重新分列、生成遮罩，再建平面（平面 MID 要拿到遮罩贴图）
	// 列号必须在 BuildColumns 之前就位：BuildColumns 直接照提取阶段的列号聚列
	CachedResult.GlyphColumns = MoveTemp(In.GlyphColumns);
	BuildColumns(In.Boxes);

	// 遮罩膨胀用「各字实测笔画宽的中位数」：全局粗估的 In.StrokeWidthPx 会被纸面亮度带偏
	// （实测常常只有 1.0px，导致遮罩只胀 1px，隐藏文字后笔迹边上留一圈灰边）。
	// 每个字的 Mesh.StrokeWidthPx 是在该字自己的密度场上量出来的，可靠得多。
	{
		TArray<float> GlyphStrokes;
		GlyphStrokes.Reserve(In.Meshes.Num());
		for (const FCalliMeshData& Mesh : In.Meshes)
		{
			if (Mesh.StrokeWidthPx > 0.f)
			{
				GlyphStrokes.Add(Mesh.StrokeWidthPx);
			}
		}
		const float MedianStroke = (GlyphStrokes.Num() > 0)
			? MedianOf(GlyphStrokes)
			: FMath::Max(In.StrokeWidthPx, 1.f);
		if (!FMath::IsNearlyEqual(MedianStroke, In.StrokeWidthPx, 0.15f))
		{
			UE_LOG(LogCalli3D, Log,
				TEXT("[Calli3D] 遮罩膨胀改用各字实测笔画宽中位数=%.1fpx（全局粗估=%.1fpx）"),
				MedianStroke, In.StrokeWidthPx);
		}
		BuildTextMaskTexture(In.Mask, In.ImageWidth, In.ImageHeight, MedianStroke);
	}

	CreateImagePlaneAndTextures(In);

	// 缓存长期留用的部分；源图/彩色像素建完贴图就释放
	CachedResult = FCalliBuildResult();
	CachedResult.Generation = In.Generation;
	CachedResult.bSuccess = In.bSuccess;
	CachedResult.Error = In.Error;
	CachedResult.Diagnostic = In.Diagnostic;
	CachedResult.ImageWidth = In.ImageWidth;
	CachedResult.ImageHeight = In.ImageHeight;
	CachedResult.StrokeWidthPx = In.StrokeWidthPx;
	CachedResult.EffectiveBudgetPerGlyph = In.EffectiveBudgetPerGlyph;
	CachedResult.OverBudgetCount = In.OverBudgetCount;
	CachedResult.TotalTriangles = In.TotalTriangles;
	CachedResult.Boxes = MoveTemp(In.Boxes);
	CachedResult.Meshes = MoveTemp(In.Meshes);
	CachedResult.Mask = MoveTemp(In.Mask);

	// 平面建好后再把「已经记下的隐藏进度」刷进材质
	ApplyTextFadeParameters();

	if (CachedResult.OverBudgetCount > 0)
	{
		UE_LOG(LogCalli3D, Warning,
			TEXT("[Calli3D] %d/%d 个字超出面预算 %d（步长已被 MinCellsPerStroke=%d 封顶；想再省面就把它调小）"),
			CachedResult.OverBudgetCount, CachedResult.Meshes.Num(),
			CachedResult.EffectiveBudgetPerGlyph, MinCellsPerStroke);
	}

	UE_LOG(LogCalli3D, Log,
		TEXT("[Calli3D] 游戏线程建原图平面：%d 列 %d 个字块缓存就绪，耗时 %.0f ms（3D 字块等 ActivateGlyphs）"),
		Columns.Num(), CachedResult.Meshes.Num(), (FPlatformTime::Seconds() - TimeStart) * 1000.0);
}

void ACalliCalligraphyActor::CreateImagePlaneAndTextures(const FCalliBuildResult& In)
{
	// 参考尺度用字块高度中位数：保留原图里大小字之间的比例
	TArray<float> Heights;
	Heights.Reserve(In.Boxes.Num());
	for (const FCalliGlyphBox& Box : In.Boxes)
	{
		Heights.Add(float(Box.Height()));
	}
	const float MedianHeight = FMath::Max(MedianOf(Heights), 1.f);
	const float Scale = GlyphHeightCm / MedianHeight;

	// ---------------------------------------------------------------- 原图平面
	// 几何直接用源图像素坐标、组件缩放 = Scale，所以它和字块落在同一套坐标系里；
	// 字块组件挂在这个平面下面，以后缩放平面（或在编辑器里缩放 Actor），
	// 图片和字块会一起缩放，相对位置永远不变。
	if (!IsValid(ImagePlaneComponent))
	{
		ImagePlaneComponent = NewObject<UProceduralMeshComponent>(this);
		ImagePlaneComponent->SetupAttachment(RootComponent);
		ImagePlaneComponent->RegisterComponent();
	}
	ImagePlaneComponent->SetMobility(EComponentMobility::Movable);
	ImagePlaneComponent->SetRelativeLocation(FVector::ZeroVector);
	ImagePlaneComponent->SetRelativeScale3D(FVector(Scale));
	ImagePlaneComponent->ClearAllMeshSections();

	// 源图纹理同时供「原图平面」和「阶段 2 的字块贴图」使用，所以两者任一需要就建。
	if (!(bShowSourceImage || bGlyphUseSourceImage) || !In.Source.IsValid())
	{
		ImagePlaneComponent->SetVisibility(false);
		return;
	}

	// 优先喂彩色像素：图片平面和字块都按原图颜色显示；灰度图只用于提取
	const bool bHasColor = In.Color.IsValid()
		&& In.Color.Width == In.Source.Width && In.Color.Height == In.Source.Height;

	if (UTexture2D* Tex = UTexture2D::CreateTransient(In.Source.Width, In.Source.Height, PF_B8G8R8A8))
	{
		Tex->SRGB = true;
		Tex->Filter = TF_Bilinear;
		Tex->AddressX = TA_Clamp;
		Tex->AddressY = TA_Clamp;
		Tex->NeverStream = true;

		if (Tex->GetPlatformData() && Tex->GetPlatformData()->Mips.Num() > 0)
		{
			FTexture2DMipMap& Mip = Tex->GetPlatformData()->Mips[0];
			if (uint8* Dst = static_cast<uint8*>(Mip.BulkData.Lock(LOCK_READ_WRITE)))
			{
				if (bHasColor)
				{
					// FColor 的内存布局就是 B,G,R,A，与 PF_B8G8R8A8 一致
					FMemory::Memcpy(Dst, In.Color.Data.GetData(),
						int64(In.Source.Width) * int64(In.Source.Height) * 4);
				}
				else
				{
					for (int32 i = 0; i < In.Source.Width * In.Source.Height; ++i)
					{
						const uint8 G = uint8(FMath::Clamp(In.Source.Data[i], 0.f, 255.f));
						Dst[i * 4 + 0] = G;     // B
						Dst[i * 4 + 1] = G;     // G
						Dst[i * 4 + 2] = G;     // R
						Dst[i * 4 + 3] = 255;   // A
					}
				}
				Mip.BulkData.Unlock();
			}
		}
		Tex->UpdateResource();
		SourceImageTexture = Tex;
	}

	if (bShowSourceImage && IsValid(ImagePlaneMaterial))
	{
		if (UMaterialInstanceDynamic* PlaneMID = UMaterialInstanceDynamic::Create(ImagePlaneMaterial, this))
		{
			PlaneMID->SetTextureParameterValue(TEXT("ImageTex"), SourceImageTexture);
			PlaneMID->SetTextureParameterValue(TEXT("TextMaskTex"), TextMaskTexture);
			ImagePlaneComponent->SetMaterial(0, PlaneMID);
			ImagePlaneMID = PlaneMID;
		}
	}

	const float HalfW = 0.5f * float(In.ImageWidth);
	const float HalfH = 0.5f * float(In.ImageHeight);
	// 相机在 -X 侧：字块的浮雕朝 -X 鼓，背面平贴在 X=0，
	// 所以图放在 X=+1px（字的背后）既不会盖住字，也不会和字块背面 z-fighting
	const float BackX = 1.f;

	TArray<FVector> PlaneVerts;
	PlaneVerts.Add(FVector(BackX, -HalfW, HalfH));    // 左上
	PlaneVerts.Add(FVector(BackX, HalfW, HalfH));     // 右上
	PlaneVerts.Add(FVector(BackX, HalfW, -HalfH));    // 右下
	PlaneVerts.Add(FVector(BackX, -HalfW, -HalfH));   // 左下

	// 绕序按「Cross(P2-P0, P1-P0) == 外法线」= 正面；这里外法线朝 -X（面向相机）
	TArray<int32> PlaneTris;
	PlaneTris.Add(0); PlaneTris.Add(3); PlaneTris.Add(2);
	PlaneTris.Add(0); PlaneTris.Add(2); PlaneTris.Add(1);

	TArray<FVector> PlaneNormals;
	PlaneNormals.Init(-FVector::ForwardVector, 4);

	TArray<FVector2D> PlaneUVs;
	PlaneUVs.Add(FVector2D(0.f, 0.f));
	PlaneUVs.Add(FVector2D(1.f, 0.f));
	PlaneUVs.Add(FVector2D(1.f, 1.f));
	PlaneUVs.Add(FVector2D(0.f, 1.f));

	ImagePlaneComponent->CreateMeshSection_LinearColor(
		0, PlaneVerts, PlaneTris, PlaneNormals, PlaneUVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);
	ImagePlaneComponent->SetVisibility(bShowSourceImage && IsValid(ImagePlaneMaterial), true);
}

void ACalliCalligraphyActor::CreateGlyphComponents()
{
	if (CachedResult.Meshes.Num() == 0 || !IsValid(ImagePlaneComponent))
	{
		return;
	}

	const float ImgCenterX = 0.5f * float(CachedResult.ImageWidth);
	const float ImgCenterY = 0.5f * float(CachedResult.ImageHeight);

	// 阶段 2：是否用「源图案材质 + 源图 UV」。
	// 注意：每个字块的 MID 必须直接从 GlyphSourceMaterial（基础材质）复制 ——
	// 不能套在另一个 MID 上再复制：MID 套 MID 时贴图参数（ImageTex）不会按预期继承，
	// 字块会退回默认贴图，看上去发灰/发白，和以前不一样。
	const bool bUseSourceGlyphUV =
		bGlyphUseSourceImage && IsValid(GlyphSourceMaterial) && IsValid(SourceImageTexture);

	// 几何和网格都已在后台算好，这里只负责把组件建起来（游戏线程）
	GlyphComponents.Reserve(CachedResult.Meshes.Num());
	GlyphHomeLocations.Reset();
	GlyphHomeLocations.Reserve(CachedResult.Meshes.Num());
	GlyphMIDs.Reset();
	GlyphMIDs.Reserve(CachedResult.Meshes.Num());
	LastTotalTriangles = 0;

	for (int32 GlyphIndex = 0; GlyphIndex < CachedResult.Meshes.Num(); ++GlyphIndex)
	{
		const FCalliGlyphBox& Box = CachedResult.Boxes[GlyphIndex];
		const FCalliMeshData& Mesh = CachedResult.Meshes[GlyphIndex];

		UCalliGlyphComponent* Comp = NewObject<UCalliGlyphComponent>(this);
		Comp->GlyphIndex = GlyphIndex;
		Comp->TriangleCount = Mesh.Triangles.Num() / 3;
		Comp->PixelStep = Mesh.PixelStep;
		// 挂在原图平面下面：位置用像素坐标（和平面几何同一套单位），
		// 缩放交给父平面的 Scale 统一换算成 cm。这样图片和字块永远锁在一起，
		// 缩放平面（或在编辑器里缩放 Actor）时两者同步放大缩小，相对位置不变。
		Comp->SetupAttachment(ImagePlaneComponent);
		Comp->SetMobility(EComponentMobility::Movable);
		Comp->RegisterComponent();

		// 网格已在字块内部居中，这里只需把字块中心搬到整幅图的相对位置（像素）
		const FVector HomeLocation(
			0.f,
			Box.CenterX() - ImgCenterX,
			ImgCenterY - Box.CenterY());
		Comp->SetRelativeLocation(HomeLocation);
		Comp->SetRelativeScale3D(FVector(1.f));

		// 每块字迹一份独立的动态材质实例（Outer 挂在该字块组件上，字块销毁时 MID 一起回收）。
		// 直接从句素材质复制，并把贴图参数单独设一次（和以前「共用一个 MID」的渲染结果一致）。
		UMaterialInstanceDynamic* GlyphMID = nullptr;
		if (bUseSourceGlyphUV)
		{
			GlyphMID = UMaterialInstanceDynamic::Create(GlyphSourceMaterial, Comp);
			if (IsValid(GlyphMID))
			{
				GlyphMID->SetTextureParameterValue(TEXT("ImageTex"), SourceImageTexture);
			}
		}
		else if (GlyphMaterial)
		{
			GlyphMID = UMaterialInstanceDynamic::Create(GlyphMaterial, Comp);
		}
		if (GlyphMID)
		{
			Comp->SetMaterial(0, GlyphMID);
		}
		GlyphMIDs.Add(GlyphMID);

		// 阶段 2：把网格自带的「字块内 0..1 UV」换成源图 UV。
		// 网格 UV 是 (u = 字块内 x / 字块宽, v = 字块内 y / 字块高)，原点在字块左上；
		// 源图 UV 只要把 bbox 的像素偏移加回去再除以全图宽高即可（平面的 UV 也是左上为 (0,0)）。
		TArray<FVector2D> SourceUVs;
		const TArray<FVector2D>* UVToSend = &Mesh.UVs;
		if (bUseSourceGlyphUV && Mesh.UVs.Num() > 0)
		{
			const float InvW = 1.f / float(FMath::Max(1, CachedResult.ImageWidth));
			const float InvH = 1.f / float(FMath::Max(1, CachedResult.ImageHeight));
			const float BoxW = float(FMath::Max(1, Box.Width()));
			const float BoxH = float(FMath::Max(1, Box.Height()));
			SourceUVs.Reserve(Mesh.UVs.Num());
			for (const FVector2D& UV : Mesh.UVs)
			{
				SourceUVs.Add(FVector2D(
					(float(Box.X0) + UV.X * BoxW) * InvW,
					(float(Box.Y0) + UV.Y * BoxH) * InvH));
			}
			UVToSend = &SourceUVs;
		}

		Comp->CreateMeshSection_LinearColor(
			0,
			Mesh.Vertices,
			Mesh.Triangles,
			Mesh.Normals,
			*UVToSend,
			TArray<FLinearColor>(),
			TArray<FProcMeshTangent>(),
			bEnableGlyphCollision);

		// 碰撞默认关闭：只有「飞到纸边并落定」的字块才由 EnableGlyphGrab 打开。
		// bEnableGlyphCollision 只决定这里是否烘焙三角网格碰撞数据。
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Comp->SetGenerateOverlapEvents(false);
		if (bEnableGlyphCollision)
		{
			Comp->SetCollisionObjectType(ECC_WorldDynamic);
			Comp->SetCollisionResponseToAllChannels(ECR_Block);
		}

		Comp->SetVisibility(true, true);

		GlyphComponents.Add(Comp);
		// 出生位置：ReturnGlyphHome 就是把它送回这里
		GlyphHomeLocations.Add(HomeLocation);
		LastTotalTriangles += Comp->TriangleCount;

		UE_LOG(LogCalli3D, Log,
			TEXT("[Calli3D] 字块 %d：bbox=(%d,%d)-(%d,%d) 实测笔画宽=%.1fpx 网格步长=%d 三角面=%d"),
			GlyphIndex, Box.X0, Box.Y0, Box.X1, Box.Y1, Mesh.StrokeWidthPx, Mesh.PixelStep, Comp->TriangleCount);
	}

	// 同字判定用的墨迹签名（32×32）：建组件时一次算好，之后蓝图比较两个字只是 32×32 的比对
	BuildGlyphSignatures();
}
