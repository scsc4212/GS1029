// 书法 3D 化插件：纸张作品 Actor 实现

#include "CalliMountActor.h"

#include "Calli3DMeshBuilder.h"
#include "CalliGlyphComponent.h"
#include "CalliMountSubsystem.h"
#include "CalliPicoGrabComponent.h"
#include "PICO_HandTrackingFunctionLibrary.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/SceneComponent.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/GameplayStatics.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "ProceduralMeshComponent.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliMountActor, Log, All);

namespace
{
	/** 纸张/墨迹默认材质：Unlit + Masked，参数 ImageTex（RGB=颜色，A=覆盖度） */
	const TCHAR* DefaultPaperMaterialPath =
		TEXT("/Game/Calli3D/Materials/M_CalliSticker.M_CalliSticker");

	/** 墨迹材质兜底：无光照贴图平面 */
	const TCHAR* DefaultInkMaterialPath =
		TEXT("/Game/Calli3D/Materials/M_CalliImagePlane.M_CalliImagePlane");

	/** 高亮边框宽度（厘米） */
	constexpr float HighlightBarWidthCm = 0.35f;

	/** 高亮边框离纸面的抬升（厘米） */
	constexpr float HighlightSurfaceOffsetCm = 0.06f;

	/** 手里 3D 字吸附到纸面时的预览抬升（厘米）：字块鼓起的厚度不会插进纸里 */
	constexpr float HeldGlyphPreviewLiftCm = 2.0f;

	/** 挂墙预览：材质回退 */
	const TCHAR* GhostMaterialPath =
		TEXT("/Engine/EngineDebugMaterials/M_SimpleUnlitTranslucent.M_SimpleUnlitTranslucent");

	/** 取玩家头显位姿（悬浮纸 + 挂墙预览都用头部，避免眼动漂移） */
	bool GetHeadView(const AActor* Context, FVector& OutLocation, FVector& OutDirection, FVector& OutUp)
	{
		if (const APlayerController* PC = UGameplayStatics::GetPlayerController(Context, 0))
		{
			if (const APlayerCameraManager* CameraManager = PC->PlayerCameraManager)
			{
				OutLocation = CameraManager->GetCameraLocation();
				const FRotator CameraRotation = CameraManager->GetCameraRotation();
				OutDirection = CameraRotation.Vector();
				OutUp = FRotationMatrix(CameraRotation).GetUnitAxis(EAxis::Z);
				return true;
			}
		}
		return false;
	}

	/** 悬浮按钮配色 */
	const FLinearColor DestroyButtonColor(0.78f, 0.12f, 0.10f, 1.0f);
	const FLinearColor LibraryButtonColor(0.12f, 0.42f, 0.78f, 1.0f);
	const FLinearColor ButtonIconColor(1.0f, 1.0f, 1.0f, 1.0f);
	const FLinearColor DestroyRingColor(1.0f, 0.62f, 0.10f, 1.0f);
	/** 编辑按钮：默认（可进入编辑） */
	const FLinearColor EditButtonIdleColor(0.10f, 0.55f, 0.32f, 1.0f);
	/** 编辑按钮：正在编辑（再点一次锁定） */
	const FLinearColor EditButtonActiveColor(0.92f, 0.62f, 0.10f, 1.0f);
	/** 编辑按钮：已锁定（再点一次解锁并回到编辑） */
	const FLinearColor EditButtonLockedColor(0.36f, 0.42f, 0.55f, 1.0f);

	/** 往 Y-Z 平面网格里加一个圆盘（双面，法线 +X） */
	void AppendButtonDisc(TArray<FVector>& Vertices, TArray<int32>& Triangles,
		float RadiusCm, int32 Segments, float PlaneX)
	{
		const int32 CenterIndex = Vertices.Num();
		Vertices.Add(FVector(PlaneX, 0.0f, 0.0f));
		for (int32 i = 0; i < Segments; ++i)
		{
			const float Angle = 2.0f * PI * static_cast<float>(i) / Segments;
			Vertices.Add(FVector(PlaneX, RadiusCm * FMath::Cos(Angle), RadiusCm * FMath::Sin(Angle)));
		}

		for (int32 i = 0; i < Segments; ++i)
		{
			const int32 Current = CenterIndex + 1 + i;
			const int32 Next = CenterIndex + 1 + ((i + 1) % Segments);
			// 正反两面都生成，按钮从背面也可见
			Triangles.Append({ CenterIndex, Current, Next });
			Triangles.Append({ CenterIndex, Next, Current });
		}
	}

	/** 往 Y-Z 平面网格里加一条矩形条（图标用；双面） */
	void AppendButtonBar(TArray<FVector>& Vertices, TArray<int32>& Triangles,
		const FVector2D& Center, float HalfLengthCm, float HalfWidthCm, float AngleRad, float PlaneX)
	{
		const FVector2D Axis(FMath::Cos(AngleRad), FMath::Sin(AngleRad));
		const FVector2D Perp(-Axis.Y, Axis.X);
		const FVector2D P0 = Center - Axis * HalfLengthCm - Perp * HalfWidthCm;
		const FVector2D P1 = Center + Axis * HalfLengthCm - Perp * HalfWidthCm;
		const FVector2D P2 = Center + Axis * HalfLengthCm + Perp * HalfWidthCm;
		const FVector2D P3 = Center - Axis * HalfLengthCm + Perp * HalfWidthCm;

		const int32 Base = Vertices.Num();
		Vertices.Add(FVector(PlaneX, P0.X, P0.Y));
		Vertices.Add(FVector(PlaneX, P1.X, P1.Y));
		Vertices.Add(FVector(PlaneX, P2.X, P2.Y));
		Vertices.Add(FVector(PlaneX, P3.X, P3.Y));

		Triangles.Append({ Base, Base + 2, Base + 1, Base, Base + 3, Base + 2 });
		Triangles.Append({ Base, Base + 1, Base + 2, Base, Base + 2, Base + 3 });
	}
}

ACalliMountActor::ACalliMountActor()
{
	PrimaryActorTick.bCanEverTick = true;

	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	RootComponent = SceneRoot;

	ContentRoot = CreateDefaultSubobject<USceneComponent>(TEXT("ContentRoot"));
	ContentRoot->SetupAttachment(SceneRoot);

	PaperMesh = CreateDefaultSubobject<UProceduralMeshComponent>(TEXT("PaperMesh"));
	PaperMesh->SetupAttachment(ContentRoot);
	PaperMesh->SetCastShadow(false);
	PaperMesh->bUseAsyncCooking = false;
	PaperMesh->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	PaperMesh->SetCollisionResponseToAllChannels(ECR_Ignore);
	PaperMesh->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block);

	HighlightMesh = CreateDefaultSubobject<UProceduralMeshComponent>(TEXT("HighlightMesh"));
	HighlightMesh->SetupAttachment(ContentRoot);
	HighlightMesh->SetCastShadow(false);
	HighlightMesh->bUseAsyncCooking = false;
	HighlightMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	HighlightMesh->SetVisibility(false);

	GlyphRoot = CreateDefaultSubobject<USceneComponent>(TEXT("GlyphRoot"));
	GlyphRoot->SetupAttachment(ContentRoot);
}

void ACalliMountActor::BeginPlay()
{
	Super::BeginPlay();

	// 墙面交互需要手部关节；已经在跑时是空操作
	UCalliPicoGrabComponent::EnsurePicoHandTracking();
}

void ACalliMountActor::InitFromRecord(const FCalliPaperRecord& InRecord,
	UMaterialInterface* InPaperMaterial, UMaterialInterface* InInkMaterial)
{
	Record = InRecord;
	Record.Sanitize();
	if (!Record.LocalId.IsValid())
	{
		Record.LocalId = FGuid::NewGuid();
	}
	if (Record.CreatedUtc.GetTicks() == 0)
	{
		Record.CreatedUtc = FDateTime::UtcNow();
	}

	// ---- 材质 ----
	PaperMaterialParent = InPaperMaterial;
	if (!IsValid(PaperMaterialParent) && !Record.PaperMaterialPath.IsEmpty())
	{
		PaperMaterialParent = LoadObject<UMaterialInterface>(nullptr, *Record.PaperMaterialPath);
	}
	if (!IsValid(PaperMaterialParent))
	{
		PaperMaterialParent = LoadObject<UMaterialInterface>(nullptr, DefaultPaperMaterialPath);
	}
	if (!IsValid(PaperMaterialParent))
	{
		PaperMaterialParent = UMaterial::GetDefaultMaterial(MD_Surface);
	}

	InkMaterialParent = InInkMaterial;
	if (!IsValid(InkMaterialParent))
	{
		InkMaterialParent = LoadObject<UMaterialInterface>(nullptr, DefaultInkMaterialPath);
	}
	if (!IsValid(InkMaterialParent))
	{
		InkMaterialParent = UMaterial::GetDefaultMaterial(MD_Surface);
	}

	// ---- 视觉 ----
	BuildPaperTexture();
	BuildPaperMesh();
	BuildHighlightMesh();
	BuildGlyphVisuals();

	bInitialized = true;
	PlayStampAnim();
}

void ACalliMountActor::SetAnchorComponent(UAnchorComponentPICO* InAnchorComponent)
{
	AnchorComponent = InAnchorComponent;
}

void ACalliMountActor::SetAnchorUuid(const FString& InAnchorUuid)
{
	Record.AnchorUuid = InAnchorUuid;
}

void ACalliMountActor::SetLastWorldTransform(const FTransform& InTransform)
{
	Record.LastWorldTransform = InTransform;
}

void ACalliMountActor::SetState(ECalliMountState NewState)
{
	State = NewState;

	// 摘下后默认不可编辑、也不可拾起：
	// 先点「编辑」进入编辑，编辑完成后点「锁定」，才能拿起纸张挂回墙上。
	SetEditingEnabled(false);
	bPaperLocked = false;
	RefreshEditButtonVisual();

	if (NewState != ECalliMountState::Mounted)
	{
		SetHighlighted(false);
		ResetPeelPreview();
		PaperSelectDwell = 0.0f;
		PaperSelectLost = 0.0f;
	}
}

void ACalliMountActor::SetHighlighted(bool bNewHighlighted)
{
	bHighlighted = bNewHighlighted;
	if (IsValid(HighlightMesh))
	{
		HighlightMesh->SetVisibility(bHighlighted);
	}
}

void ACalliMountActor::SetEditingEnabled(bool bEnabled)
{
	bEditingEnabled = bEnabled;
	if (!bEditingEnabled)
	{
		CancelGlyphPinchConfirm();
		SetHighlightedGlyph(INDEX_NONE);
	}
}

void ACalliMountActor::DestroyPaperVisual()
{
	Destroy();
}

void ACalliMountActor::PlayStampAnim()
{
	StampElapsed = 0.0f;
	if (IsValid(ContentRoot))
	{
		ContentRoot->SetRelativeScale3D(FVector(StampScale));
	}
}

void ACalliMountActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	UpdatePaperStamp(DeltaSeconds);
	UpdateGlyphPop(DeltaSeconds);

	// 墙上：整张纸交互（注视选中 / 捏合微调 / 外拉预览与揭下）
	if (State == ECalliMountState::Mounted)
	{
		UpdateMountedInteraction(DeltaSeconds);
		SetHeldButtonsVisible(false);
		CancelGlyphPinchConfirm();
		SetHighlightedGlyph(INDEX_NONE);
		return;
	}

	// 摘下后：悬浮眼前 / 手提 / 看墙挂回
	UpdateHeldInteraction(DeltaSeconds);

	// 手提过程中可能已经挂回墙上了
	if (State == ECalliMountState::Mounted)
	{
		SetHeldButtonsVisible(false);
		CancelGlyphPinchConfirm();
		SetHighlightedGlyph(INDEX_NONE);
		return;
	}

	// 纸悬浮时：下方三个按钮（编辑/锁定、整体销毁、放回作品库）
	UpdateHeldButtons(DeltaSeconds);

	// 只有「摘下的纸」才编辑单字；被手拿着走向墙面时先不弹字
	if (!bEditingEnabled || bCarryingInHand)
	{
		CancelGlyphPinchConfirm();
		SetHighlightedGlyph(INDEX_NONE);
		return;
	}

	UpdateGlyphEditInteraction(DeltaSeconds);
}

void ACalliMountActor::UpdatePaperStamp(float DeltaSeconds)
{
	if (StampElapsed < 0.0f || !IsValid(ContentRoot))
	{
		return;
	}

	StampElapsed += DeltaSeconds;
	const float Duration = FMath::Max(0.01f, StampDuration);
	const float Alpha = FMath::Clamp(StampElapsed / Duration, 0.0f, 1.0f);

	float Scale = 1.0f;
	if (Alpha < 0.72f)
	{
		Scale = FMath::Lerp(StampScale, 0.97f, Alpha / 0.72f);
	}
	else
	{
		Scale = FMath::Lerp(0.97f, 1.0f, (Alpha - 0.72f) / 0.28f);
	}

	ContentRoot->SetRelativeScale3D(FVector(Scale));

	if (Alpha >= 1.0f)
	{
		StampElapsed = -1.0f;
		ContentRoot->SetRelativeScale3D(FVector(1.0f));
	}
}

void ACalliMountActor::UpdateGlyphPop(float DeltaSeconds)
{
	for (FCalliPaperGlyphVisual& Visual : GlyphVisuals)
	{
		if (!Visual.bRevealed || !IsValid(Visual.Glyph3D) || Visual.PopElapsed < 0.0f)
		{
			continue;
		}

		Visual.PopElapsed += DeltaSeconds;
		const float Duration = FMath::Max(0.01f, Visual.PopDuration);
		const float Alpha = FMath::Clamp(Visual.PopElapsed / Duration, 0.0f, 1.0f);
		const float Ease = 1.0f - FMath::Pow(1.0f - Alpha, 3.0f);

		Visual.Glyph3D->SetRelativeLocation(
			FMath::Lerp(Visual.PopStartLocation, Visual.PopTargetLocation, Ease));
		Visual.Glyph3D->SetRelativeRotation(
			FQuat::Slerp(Visual.PopStartRotation, Visual.PopTargetRotation, Ease));

		const float ThicknessFactor = FMath::Lerp(Visual.PopStartThicknessFactor, 1.0f, Ease);
		Visual.Glyph3D->SetRelativeScale3D(FVector(
			Visual.PopBaseScale.X * ThicknessFactor,
			Visual.PopBaseScale.Y,
			Visual.PopBaseScale.Z));

		if (Alpha >= 1.0f)
		{
			Visual.PopElapsed = -1.0f;
			Visual.Glyph3D->SetRelativeLocation(Visual.PopTargetLocation);
			Visual.Glyph3D->SetRelativeRotation(Visual.PopTargetRotation);
			Visual.Glyph3D->SetRelativeScale3D(Visual.PopBaseScale);
		}
	}

	// 与贴纸一致：弹出后长时间无操作，自动压回平面 2D
	if (AutoRestickSeconds > 0.0f)
	{
		for (int32 Index = 0; Index < GlyphVisuals.Num(); ++Index)
		{
			FCalliPaperGlyphVisual& Visual = GlyphVisuals[Index];
			if (!Visual.bRevealed || Visual.PopElapsed >= 0.0f)
			{
				continue;
			}

			Visual.RevealIdleSeconds += DeltaSeconds;
			if (Visual.RevealIdleSeconds >= AutoRestickSeconds)
			{
				RestoreGlyph3D(Index);
			}
		}
	}
}

int32 ACalliMountActor::AddGlyph(const FCalliPaperGlyph& Glyph)
{
	FCalliPaperGlyph Clean = Glyph;
	Clean.UvCenter.X = FMath::Clamp(Clean.UvCenter.X, 0.0f, 1.0f);
	Clean.UvCenter.Y = FMath::Clamp(Clean.UvCenter.Y, 0.0f, 1.0f);
	Clean.Scale = FMath::Clamp(Clean.Scale, 0.05f, 20.0f);

	Record.Glyphs.Add(Clean);
	const int32 NewIndex = Record.Glyphs.Num() - 1;

	if (bInitialized)
	{
		GlyphVisuals.SetNum(Record.Glyphs.Num());
		BuildGlyphVisual(NewIndex);
	}
	return NewIndex;
}

bool ACalliMountActor::CanReceivePlacedGlyph() const
{
	// 摘下悬浮、没被手提走、也没锁定：锁定后纸面内容不再改动
	return State == ECalliMountState::Held && !bCarryingInHand && !bPaperLocked;
}

bool ACalliMountActor::TrySnapGlyphToPaper(const FTransform& GlyphWorld, float MaxDistanceCm,
	FTransform& OutSnapped) const
{
	if (!CanReceivePlacedGlyph())
	{
		return false;
	}

	const FTransform PaperTransform = GetActorTransform();
	const FVector LocalCenter = PaperTransform.InverseTransformPosition(GlyphWorld.GetLocation());

	// 只从纸面前方靠近才吸附
	if (LocalCenter.X < 0.0f || LocalCenter.X > FMath::Max(1.0f, MaxDistanceCm))
	{
		return false;
	}

	const float HalfWidth = FMath::Max(0.5f, Record.PaperSizeCm.X) * 0.5f;
	const float HalfHeight = FMath::Max(0.5f, Record.PaperSizeCm.Y) * 0.5f;
	if (FMath::Abs(LocalCenter.Y) > HalfWidth || FMath::Abs(LocalCenter.Z) > HalfHeight)
	{
		return false;
	}

	// 纸面内旋转：字的局部 +Y（墨迹 U 方向）投影到纸面，得到绕纸面法线的滚转角
	const FVector PaperRight = PaperTransform.GetUnitAxis(EAxis::Y);
	const FVector PaperUp = PaperTransform.GetUnitAxis(EAxis::Z);
	const FVector GlyphRight = GlyphWorld.GetUnitAxis(EAxis::Y);
	const float RollRad = FMath::Atan2(
		FVector::DotProduct(GlyphRight, PaperUp),
		FVector::DotProduct(GlyphRight, PaperRight));

	const FQuat SnappedRotation = PaperTransform.GetRotation()
		* FQuat(FVector::ForwardVector, RollRad);

	// 贴到纸面前方一点，避免 3D 字块鼓起的那一侧插进纸里
	const FVector SnappedLocation = PaperTransform.TransformPosition(FVector(
		Record.ThicknessCm * 0.5f + HeldGlyphPreviewLiftCm,
		LocalCenter.Y,
		LocalCenter.Z));

	OutSnapped = FTransform(SnappedRotation, SnappedLocation, GlyphWorld.GetScale3D());
	return true;
}

int32 ACalliMountActor::PlaceGlyphFromWorld(const FCalliStickerRecord& Ink, const FTransform& GlyphWorld,
	float NaturalScale)
{
	if (!Ink.IsValid() || !CanReceivePlacedGlyph())
	{
		return INDEX_NONE;
	}

	const FTransform PaperTransform = GetActorTransform();
	const FVector LocalCenter = PaperTransform.InverseTransformPosition(GlyphWorld.GetLocation());

	const float Width = FMath::Max(0.5f, Record.PaperSizeCm.X);
	const float Height = FMath::Max(0.5f, Record.PaperSizeCm.Y);
	if (FMath::Abs(LocalCenter.Y) > Width * 0.5f || FMath::Abs(LocalCenter.Z) > Height * 0.5f)
	{
		return INDEX_NONE;
	}

	// 与吸附预览同一套滚转角算法，保证落纸后和预览朝向一致
	const FVector PaperRight = PaperTransform.GetUnitAxis(EAxis::Y);
	const FVector PaperUp = PaperTransform.GetUnitAxis(EAxis::Z);
	const FVector GlyphRight = GlyphWorld.GetUnitAxis(EAxis::Y);
	const float RollDeg = FMath::RadiansToDegrees(FMath::Atan2(
		FVector::DotProduct(GlyphRight, PaperUp),
		FVector::DotProduct(GlyphRight, PaperRight)));

	FCalliPaperGlyph NewGlyph;
	NewGlyph.Ink = Ink;
	// 纸面 UV：左上角 (0,0)，V 向下
	NewGlyph.UvCenter = FVector2D(
		LocalCenter.Y / Width + 0.5f,
		0.5f - LocalCenter.Z / Height);
	NewGlyph.RotationDeg = RollDeg;
	NewGlyph.Scale = FMath::Clamp(NaturalScale, 0.05f, 20.0f);

	return AddGlyph(NewGlyph);
}

bool ACalliMountActor::IsGlyphRevealed(int32 GlyphIndex) const
{
	return GlyphVisuals.IsValidIndex(GlyphIndex) && GlyphVisuals[GlyphIndex].bRevealed;
}

bool ACalliMountActor::RevealGlyph3D(int32 GlyphIndex)
{
	if (!Record.Glyphs.IsValidIndex(GlyphIndex) || !GlyphVisuals.IsValidIndex(GlyphIndex))
	{
		return false;
	}

	FCalliPaperGlyphVisual& Visual = GlyphVisuals[GlyphIndex];
	if (Visual.bRevealed)
	{
		return true;
	}

	if (!EnsureGlyph3D(GlyphIndex))
	{
		return false;
	}

	Visual.bRevealed = true;
	Visual.RevealIdleSeconds = 0.0f;
	if (IsValid(Visual.InkQuad))
	{
		Visual.InkQuad->SetVisibility(false);
	}
	return true;
}

void ACalliMountActor::RestoreGlyph3D(int32 GlyphIndex)
{
	if (!GlyphVisuals.IsValidIndex(GlyphIndex))
	{
		return;
	}

	FCalliPaperGlyphVisual& Visual = GlyphVisuals[GlyphIndex];
	Visual.bRevealed = false;
	Visual.PopElapsed = -1.0f;
	Visual.RevealIdleSeconds = 0.0f;
	if (IsValid(Visual.Glyph3D))
	{
		Visual.Glyph3D->SetVisibility(false);
	}
	if (IsValid(Visual.InkQuad))
	{
		Visual.InkQuad->SetVisibility(true);
	}
}

void ACalliMountActor::RestoreAllGlyphs()
{
	for (int32 Index = 0; Index < GlyphVisuals.Num(); ++Index)
	{
		RestoreGlyph3D(Index);
	}
}

bool ACalliMountActor::GetGlyphRing(int32 GlyphIndex, FVector& OutCenter, FVector& OutNormal,
	FVector& OutRight, FVector& OutUp, float& OutRadiusCm) const
{
	if (!Record.Glyphs.IsValidIndex(GlyphIndex))
	{
		return false;
	}

	FVector LocalCenter;
	float HalfW = 0.0f;
	float HalfH = 0.0f;
	float RollDeg = 0.0f;
	GetGlyphLocalPlacement(GlyphIndex, LocalCenter, HalfW, HalfH, RollDeg);

	const FTransform WorldTransform = GetActorTransform();
	OutNormal = WorldTransform.GetUnitAxis(EAxis::X);
	OutRight = WorldTransform.GetUnitAxis(EAxis::Y);
	OutUp = WorldTransform.GetUnitAxis(EAxis::Z);

	// 圆环略抬离纸面：避免和平面墨迹重叠
	OutCenter = WorldTransform.TransformPosition(LocalCenter) + OutNormal * 0.30f;
	OutRadiusCm = FMath::Sqrt(HalfW * HalfW + HalfH * HalfH) + GlyphEdgeMarginCm;
	return true;
}

int32 ACalliMountActor::FindGlyphByWorldRay(const FVector& Origin, const FVector& Direction) const
{
	if (!bInitialized || Record.Glyphs.Num() == 0)
	{
		return INDEX_NONE;
	}

	const FTransform WorldTransform = GetActorTransform();
	const FTransform InvTransform = WorldTransform.Inverse();

	const FVector LocalOrigin = InvTransform.TransformPosition(Origin);
	const FVector LocalDirection = InvTransform.TransformVectorNoScale(Direction).GetSafeNormal();
	if (LocalDirection.IsNearlyZero() || FMath::Abs(LocalDirection.X) < 1.0e-4f)
	{
		return INDEX_NONE;
	}

	const float InkPlaneX = Record.ThicknessCm * 0.5f + InkSurfaceOffsetCm;
	const float T = (InkPlaneX - LocalOrigin.X) / LocalDirection.X;
	if (T < 0.0f)
	{
		return INDEX_NONE;
	}

	const FVector HitPoint = LocalOrigin + LocalDirection * T;

	int32 BestIndex = INDEX_NONE;
	float BestDistanceSq = TNumericLimits<float>::Max();

	for (int32 Index = 0; Index < Record.Glyphs.Num(); ++Index)
	{
		if (!Record.Glyphs[Index].IsValid())
		{
			continue;
		}
		// 已经弹成 3D 的字不再被「平面注视」命中
		if (GlyphVisuals.IsValidIndex(Index) && GlyphVisuals[Index].bRevealed)
		{
			continue;
		}

		FVector LocalCenter;
		float HalfW = 0.0f;
		float HalfH = 0.0f;
		float RollDeg = 0.0f;
		GetGlyphLocalPlacement(Index, LocalCenter, HalfW, HalfH, RollDeg);

		// 平面内先把命中点转回「字迹未旋转」的局部坐标系
		const float Rad = FMath::DegreesToRadians(-RollDeg);
		const float CosA = FMath::Cos(Rad);
		const float SinA = FMath::Sin(Rad);
		const float DeltaY = static_cast<float>(HitPoint.Y - LocalCenter.Y);
		const float DeltaZ = static_cast<float>(HitPoint.Z - LocalCenter.Z);
		const float LocalY = DeltaY * CosA - DeltaZ * SinA;
		const float LocalZ = DeltaY * SinA + DeltaZ * CosA;

		const float Margin = GlyphEdgeMarginCm;
		if (FMath::Abs(LocalY) > HalfW + Margin || FMath::Abs(LocalZ) > HalfH + Margin)
		{
			continue;
		}

		const float DistanceSq = DeltaY * DeltaY + DeltaZ * DeltaZ;
		if (DistanceSq < BestDistanceSq)
		{
			BestDistanceSq = DistanceSq;
			BestIndex = Index;
		}
	}

	return BestIndex;
}

void ACalliMountActor::UpdateGazeRay(const FVector& Origin, const FVector& Direction)
{
	LastGazeOrigin = Origin;
	LastGazeDirection = Direction.GetSafeNormal();
	bHasGazeOverride = !LastGazeDirection.IsNearlyZero();
}

bool ACalliMountActor::GetCurrentGazeRay(FVector& OutOrigin, FVector& OutDirection) const
{
	if (bUsePlayerCameraGaze)
	{
		if (const APlayerController* PC = UGameplayStatics::GetPlayerController(this, 0))
		{
			if (const APlayerCameraManager* CameraManager = PC->PlayerCameraManager)
			{
				OutOrigin = CameraManager->GetCameraLocation();
				OutDirection = CameraManager->GetCameraRotation().Vector();
				return true;
			}
		}
	}

	if (bHasGazeOverride)
	{
		OutOrigin = LastGazeOrigin;
		OutDirection = LastGazeDirection;
		return true;
	}
	return false;
}

void ACalliMountActor::UpdateGlyphEditInteraction(float DeltaSeconds)
{
	FVector GazeOrigin;
	FVector GazeDirection;
	if (!GetCurrentGazeRay(GazeOrigin, GazeDirection))
	{
		CancelGlyphPinchConfirm();
		SetHighlightedGlyph(INDEX_NONE);
		return;
	}

	// 视线命中的平面字迹（已经弹成 3D 的字不会被命中）
	const int32 HitGlyph = FindGlyphByWorldRay(GazeOrigin, GazeDirection);
	if (HitGlyph == INDEX_NONE)
	{
		CancelGlyphPinchConfirm();
		SetHighlightedGlyph(INDEX_NONE);
		return;
	}

	// 注视即高亮，不做停留计时
	SetHighlightedGlyph(HitGlyph);

	// 刚生成过一个字：必须先松开右手，避免一直捏着连续弹字
	if (bWaitPinchRelease)
	{
		if (!bHandPinch[1])
		{
			bWaitPinchRelease = false;
		}
		return;
	}

	// 进行中的捏合确认：目标变了或松手就立即取消
	if (PinchConfirmGlyphIndex != INDEX_NONE)
	{
		if (HitGlyph != PinchConfirmGlyphIndex || !bHandPinch[1])
		{
			CancelGlyphPinchConfirm();
			return;
		}

		PinchConfirmElapsed += DeltaSeconds;
		const float HoldSeconds = FMath::Max(0.1f, GlyphPinchHoldSeconds);
		const float Progress = FMath::Clamp(PinchConfirmElapsed / HoldSeconds, 0.0f, 1.0f);
		BuildGlyphConfirmRingMesh(PinchConfirmGlyphIndex, Progress);

		if (Progress >= 1.0f)
		{
			const int32 ConfirmedIndex = PinchConfirmGlyphIndex;
			CancelGlyphPinchConfirm();
			SetHighlightedGlyph(INDEX_NONE);
			if (RevealGlyph3D(ConfirmedIndex))
			{
				// 松手后才能开始下一笔
				bWaitPinchRelease = true;
			}
		}
		return;
	}

	// 右手在注视的字迹上开始捏合 -> 进入 2 秒确认
	if (bHandPinchStarted[1])
	{
		PinchConfirmGlyphIndex = HitGlyph;
		PinchConfirmElapsed = 0.0f;
		BuildGlyphConfirmRingMesh(HitGlyph, 0.0f);
	}
}

void ACalliMountActor::SetHighlightedGlyph(int32 GlyphIndex)
{
	if (HighlightedGlyphIndex == GlyphIndex)
	{
		return;
	}
	HighlightedGlyphIndex = GlyphIndex;

	if (GlyphIndex == INDEX_NONE)
	{
		if (IsValid(GlyphHighlightMesh))
		{
			GlyphHighlightMesh->SetVisibility(false);
		}
		return;
	}

	BuildGlyphHighlightMesh(GlyphIndex);
}

void ACalliMountActor::BuildGlyphHighlightMesh(int32 GlyphIndex)
{
	if (!Record.Glyphs.IsValidIndex(GlyphIndex))
	{
		if (IsValid(GlyphHighlightMesh))
		{
			GlyphHighlightMesh->SetVisibility(false);
		}
		return;
	}

	EnsureGlyphOverlayVisuals();
	if (!IsValid(GlyphHighlightMesh))
	{
		return;
	}

	FVector LocalCenter;
	float HalfW = 0.0f;
	float HalfH = 0.0f;
	float RollDeg = 0.0f;
	GetGlyphLocalPlacement(GlyphIndex, LocalCenter, HalfW, HalfH, RollDeg);

	// 框比字迹外接矩形略大一圈
	const float Margin = FMath::Max(0.1f, GlyphEdgeMarginCm);
	const float OuterW = HalfW + Margin;
	const float OuterH = HalfH + Margin;
	const float InnerW = HalfW;
	const float InnerH = HalfH;
	// 略高于平面墨迹，避免 z-fighting
	const float X = Record.ThicknessCm * 0.5f + HighlightSurfaceOffsetCm + 0.02f;

	const FQuat RollRotation = FRotator(0.0f, 0.0f, RollDeg).Quaternion();

	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;

	// 一根矩形条：输入字迹未旋转时的 (Y,Z) 范围
	auto AddBar = [&](float YMin, float YMax, float ZMin, float ZMax)
	{
		const FVector2D Corners[4] = {
			FVector2D(YMin, ZMax), FVector2D(YMax, ZMax),
			FVector2D(YMax, ZMin), FVector2D(YMin, ZMin) };

		const int32 Base = Vertices.Num();
		for (const FVector2D& Corner : Corners)
		{
			const FVector Rotated = RollRotation.RotateVector(FVector(0.0f, Corner.X, Corner.Y));
			Vertices.Add(FVector(X, LocalCenter.Y + Rotated.Y, LocalCenter.Z + Rotated.Z));
			Normals.Add(FVector::ForwardVector);
		}
		UVs.Add(FVector2D(0.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 1.0f));
		UVs.Add(FVector2D(0.0f, 1.0f));

		// 正反两套绕序：材质不一定是双面的
		Triangles.Append({ Base + 0, Base + 2, Base + 1, Base + 0, Base + 3, Base + 2 });
		Triangles.Append({ Base + 0, Base + 1, Base + 2, Base + 0, Base + 2, Base + 3 });
	};

	AddBar(-OuterW, -InnerW, -OuterH, OuterH);
	AddBar(InnerW, OuterW, -OuterH, OuterH);
	AddBar(-OuterW, OuterW, InnerH, OuterH);
	AddBar(-OuterW, OuterW, -OuterH, -InnerH);

	GlyphHighlightMesh->ClearAllMeshSections();
	GlyphHighlightMesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);
	if (IsValid(HighlightMID))
	{
		GlyphHighlightMesh->SetMaterial(0, HighlightMID);
	}
	GlyphHighlightMesh->SetVisibility(true);
}

void ACalliMountActor::CancelGlyphPinchConfirm()
{
	PinchConfirmGlyphIndex = INDEX_NONE;
	PinchConfirmElapsed = 0.0f;
	SetGlyphConfirmRingVisible(false);
}

void ACalliMountActor::EnsureGlyphOverlayVisuals()
{
	if (!IsValid(GlyphHighlightMesh) && IsValid(GlyphRoot))
	{
		GlyphHighlightMesh = NewObject<UProceduralMeshComponent>(this, TEXT("GlyphHighlightMesh"));
		GlyphHighlightMesh->SetupAttachment(GlyphRoot);
		GlyphHighlightMesh->bUseAsyncCooking = false;
		GlyphHighlightMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		GlyphHighlightMesh->SetCastShadow(false);
		GlyphHighlightMesh->SetVisibility(false);
		AddInstanceComponent(GlyphHighlightMesh);
		GlyphHighlightMesh->RegisterComponent();
	}

	if (IsValid(GlyphHighlightMesh) && IsValid(HighlightMID))
	{
		GlyphHighlightMesh->SetMaterial(0, HighlightMID);
	}

	if (!IsValid(GlyphConfirmRingMesh))
	{
		GlyphConfirmRingMesh = NewObject<UProceduralMeshComponent>(this, TEXT("GlyphConfirmRingMesh"));
		GlyphConfirmRingMesh->SetupAttachment(SceneRoot);
		GlyphConfirmRingMesh->bUseAsyncCooking = false;
		GlyphConfirmRingMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		GlyphConfirmRingMesh->SetCastShadow(false);
		GlyphConfirmRingMesh->SetVisibility(false);
		AddInstanceComponent(GlyphConfirmRingMesh);
		GlyphConfirmRingMesh->RegisterComponent();

		UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, GhostMaterialPath);
		if (!IsValid(Material))
		{
			Material = UMaterial::GetDefaultMaterial(MD_Surface);
		}
		if (IsValid(Material))
		{
			GlyphConfirmRingMID = UMaterialInstanceDynamic::Create(Material, this);
			GlyphConfirmRingMesh->SetMaterial(0, GlyphConfirmRingMID);
		}
	}
}

void ACalliMountActor::BuildGlyphConfirmRingMesh(int32 GlyphIndex, float Progress)
{
	EnsureGlyphOverlayVisuals();
	if (!IsValid(GlyphConfirmRingMesh))
	{
		return;
	}

	FVector Center;
	FVector Normal;
	FVector Right;
	FVector Up;
	float Radius = 0.0f;
	if (!GetGlyphRing(GlyphIndex, Center, Normal, Right, Up, Radius))
	{
		SetGlyphConfirmRingVisible(false);
		return;
	}

	// 整圆 96 段；进度未满时按比例画弧
	constexpr int32 RingSegments = 96;
	constexpr float RingThicknessCm = 0.22f;
	const float Arc = FMath::Clamp(Progress, 0.0f, 1.0f);
	const int32 UsedSegments = Arc >= 1.0f
		? RingSegments
		: FMath::Max(2, FMath::CeilToInt(Arc * RingSegments));

	const float HalfThickness = RingThicknessCm * 0.5f;
	const float InnerRadius = FMath::Max(0.1f, Radius - HalfThickness);
	const float OuterRadius = Radius + HalfThickness;

	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;
	TArray<FLinearColor> Colors;
	TArray<FProcMeshTangent> Tangents;

	// 顶点写在组件局部空间（Y=右，Z=上），组件朝向由纸面法线决定
	const float StartAngle = -PI * 0.5f;
	const float Sweep = FMath::Max(0.002f, Arc) * 2.0f * PI;
	for (int32 Index = 0; Index < UsedSegments; ++Index)
	{
		const float A0 = StartAngle + Sweep * (static_cast<float>(Index) / static_cast<float>(UsedSegments));
		const float A1 = StartAngle + Sweep * (static_cast<float>(Index + 1) / static_cast<float>(UsedSegments));

		const FVector Dir0(0.0f, FMath::Cos(A0), FMath::Sin(A0));
		const FVector Dir1(0.0f, FMath::Cos(A1), FMath::Sin(A1));

		const int32 Base = Vertices.Num();
		Vertices.Add(Dir0 * InnerRadius);
		Vertices.Add(Dir0 * OuterRadius);
		Vertices.Add(Dir1 * InnerRadius);
		Vertices.Add(Dir1 * OuterRadius);

		for (int32 V = 0; V < 4; ++V)
		{
			Normals.Add(FVector::ForwardVector);
			UVs.Add(FVector2D(V == 1 || V == 3 ? 1.0f : 0.0f, V >= 2 ? 1.0f : 0.0f));
			Colors.Add(FLinearColor::White);
		}

		Triangles.Append({ Base + 0, Base + 1, Base + 2 });
		Triangles.Append({ Base + 1, Base + 3, Base + 2 });
		Triangles.Append({ Base + 2, Base + 1, Base + 0 });
		Triangles.Append({ Base + 2, Base + 3, Base + 1 });
	}

	GlyphConfirmRingMesh->ClearAllMeshSections();
	GlyphConfirmRingMesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
		Colors, Tangents, false);

	const FQuat RingRotation = FRotationMatrix::MakeFromXZ(Normal, Up).ToQuat();
	GlyphConfirmRingMesh->SetWorldLocationAndRotation(Center, RingRotation);
	GlyphConfirmRingMesh->SetWorldScale3D(FVector::OneVector);

	if (IsValid(GlyphConfirmRingMID))
	{
		GlyphConfirmRingMID->SetVectorParameterValue(TEXT("Color"), FLinearColor(1.0f, 0.78f, 0.15f, 1.0f));
		GlyphConfirmRingMID->SetScalarParameterValue(TEXT("Opacity"), 0.9f);
	}
	SetGlyphConfirmRingVisible(true);
}

void ACalliMountActor::SetGlyphConfirmRingVisible(bool bVisible)
{
	if (IsValid(GlyphConfirmRingMesh))
	{
		GlyphConfirmRingMesh->SetVisibility(bVisible);
	}
}

// ======================================================================
// 视觉构建
// ======================================================================

void ACalliMountActor::BuildPaperTexture()
{
	PaperTexture = UTexture2D::CreateTransient(8, 8, PF_B8G8R8A8);
	if (!IsValid(PaperTexture))
	{
		return;
	}

	PaperTexture->SRGB = true;
	PaperTexture->Filter = TF_Bilinear;
	PaperTexture->AddressX = TA_Clamp;
	PaperTexture->AddressY = TA_Clamp;
	PaperTexture->NeverStream = true;

	FTexturePlatformData* PlatformData = PaperTexture->GetPlatformData();
	if (!PlatformData || PlatformData->Mips.Num() == 0)
	{
		return;
	}

	FColor* Pixels = static_cast<FColor*>(PlatformData->Mips[0].BulkData.Lock(LOCK_READ_WRITE));
	if (!Pixels)
	{
		PlatformData->Mips[0].BulkData.Unlock();
		return;
	}

	const FColor PaperColor = Record.PaperColor.ToFColor(true);
	for (int32 Index = 0; Index < 8 * 8; ++Index)
	{
		Pixels[Index] = FColor(PaperColor.R, PaperColor.G, PaperColor.B, 255);
	}

	PlatformData->Mips[0].BulkData.Unlock();
	PaperTexture->UpdateResource();

	PaperMID = CreateTextureMaterial(PaperTexture, PaperMaterialParent, TEXT("Paper"));
}

void ACalliMountActor::BuildPaperMesh()
{
	if (!IsValid(PaperMesh))
	{
		return;
	}

	const float HalfW = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.X)) * 0.5f;
	const float HalfH = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;
	const float HalfT = FMath::Max(0.005f, Record.ThicknessCm) * 0.5f;

	// 正反两个面：正面 +X（朝观者），背面 -X
	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;
	TArray<FLinearColor> Colors;

	// front
	Vertices.Add(FVector(HalfT, -HalfW, HalfH));
	Vertices.Add(FVector(HalfT, HalfW, HalfH));
	Vertices.Add(FVector(HalfT, HalfW, -HalfH));
	Vertices.Add(FVector(HalfT, -HalfW, -HalfH));
	// back
	Vertices.Add(FVector(-HalfT, -HalfW, HalfH));
	Vertices.Add(FVector(-HalfT, HalfW, HalfH));
	Vertices.Add(FVector(-HalfT, HalfW, -HalfH));
	Vertices.Add(FVector(-HalfT, -HalfW, -HalfH));

	Triangles = { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7 };

	Normals.Init(FVector::ForwardVector, 4);
	Normals.Add(FVector::BackwardVector);
	Normals.Add(FVector::BackwardVector);
	Normals.Add(FVector::BackwardVector);
	Normals.Add(FVector::BackwardVector);

	UVs.Add(FVector2D(0.0f, 0.0f));
	UVs.Add(FVector2D(1.0f, 0.0f));
	UVs.Add(FVector2D(1.0f, 1.0f));
	UVs.Add(FVector2D(0.0f, 1.0f));
	UVs.Add(FVector2D(0.0f, 0.0f));
	UVs.Add(FVector2D(1.0f, 0.0f));
	UVs.Add(FVector2D(1.0f, 1.0f));
	UVs.Add(FVector2D(0.0f, 1.0f));

	Colors.Init(Record.PaperColor, 8);

	PaperMesh->ClearAllMeshSections();
	PaperMesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs, Colors,
		TArray<FProcMeshTangent>(), true);

	if (IsValid(PaperMID))
	{
		PaperMesh->SetMaterial(0, PaperMID);
	}
}

void ACalliMountActor::BuildHighlightMesh()
{
	if (!IsValid(HighlightMesh))
	{
		return;
	}

	HighlightTexture = UTexture2D::CreateTransient(4, 4, PF_B8G8R8A8);
	if (IsValid(HighlightTexture))
	{
		HighlightTexture->SRGB = true;
		HighlightTexture->Filter = TF_Bilinear;
		HighlightTexture->AddressX = TA_Clamp;
		HighlightTexture->AddressY = TA_Clamp;
		HighlightTexture->NeverStream = true;

		if (FTexturePlatformData* PlatformData = HighlightTexture->GetPlatformData())
		{
			if (PlatformData->Mips.Num() > 0)
			{
				if (FColor* Pixels = static_cast<FColor*>(
					PlatformData->Mips[0].BulkData.Lock(LOCK_READ_WRITE)))
				{
					for (int32 Index = 0; Index < 4 * 4; ++Index)
					{
						Pixels[Index] = FColor(255, 205, 40, 255);
					}
					PlatformData->Mips[0].BulkData.Unlock();
					HighlightTexture->UpdateResource();
				}
			}
		}
		HighlightMID = CreateTextureMaterial(HighlightTexture, InkMaterialParent, TEXT("Highlight"));
	}

	const float HalfW = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.X)) * 0.5f;
	const float HalfH = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;
	const float BarW = HighlightBarWidthCm;
	const float X = Record.ThicknessCm * 0.5f + HighlightSurfaceOffsetCm;

	// 4 根细条拼成一个矩形外框
	struct FBar
	{
		float YMin;
		float YMax;
		float ZMin;
		float ZMax;
	};
	const FBar Bars[4] = {
		{ -HalfW - BarW, -HalfW,        -HalfH,        HalfH },
		{ HalfW,          HalfW + BarW,  -HalfH,        HalfH },
		{ -HalfW - BarW,  HalfW + BarW,  HalfH,         HalfH + BarW },
		{ -HalfW - BarW,  HalfW + BarW, -HalfH - BarW, -HalfH }
	};

	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;

	for (const FBar& Bar : Bars)
	{
		const int32 Base = Vertices.Num();
		Vertices.Add(FVector(X, Bar.YMin, Bar.ZMax));
		Vertices.Add(FVector(X, Bar.YMax, Bar.ZMax));
		Vertices.Add(FVector(X, Bar.YMax, Bar.ZMin));
		Vertices.Add(FVector(X, Bar.YMin, Bar.ZMin));

		Triangles.Append({ Base + 0, Base + 2, Base + 1, Base + 0, Base + 3, Base + 2 });

		for (int32 Index = 0; Index < 4; ++Index)
		{
			Normals.Add(FVector::ForwardVector);
		}
		UVs.Add(FVector2D(0.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 1.0f));
		UVs.Add(FVector2D(0.0f, 1.0f));
	}

	HighlightMesh->ClearAllMeshSections();
	HighlightMesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);

	if (IsValid(HighlightMID))
	{
		HighlightMesh->SetMaterial(0, HighlightMID);
	}
	HighlightMesh->SetVisibility(bHighlighted);
}

void ACalliMountActor::BuildGlyphVisuals()
{
	for (FCalliPaperGlyphVisual& Visual : GlyphVisuals)
	{
		if (IsValid(Visual.InkQuad))
		{
			Visual.InkQuad->DestroyComponent();
		}
		if (IsValid(Visual.Glyph3D))
		{
			Visual.Glyph3D->DestroyComponent();
		}
	}

	GlyphVisuals.Reset();
	GlyphVisuals.SetNum(Record.Glyphs.Num());

	for (int32 Index = 0; Index < Record.Glyphs.Num(); ++Index)
	{
		BuildGlyphVisual(Index);
	}
}

void ACalliMountActor::BuildGlyphVisual(int32 GlyphIndex)
{
	if (!Record.Glyphs.IsValidIndex(GlyphIndex) || !GlyphVisuals.IsValidIndex(GlyphIndex))
	{
		return;
	}

	const FCalliPaperGlyph& Glyph = Record.Glyphs[GlyphIndex];
	if (!Glyph.Ink.IsValid() || !IsValid(GlyphRoot))
	{
		return;
	}

	FCalliPaperGlyphVisual& Visual = GlyphVisuals[GlyphIndex];

	// ---- 墨迹贴图：RGB = 墨色，A = 密度 ----
	Visual.InkTexture = UTexture2D::CreateTransient(Glyph.Ink.Width, Glyph.Ink.Height, PF_B8G8R8A8);
	if (!IsValid(Visual.InkTexture))
	{
		return;
	}

	Visual.InkTexture->SRGB = true;
	Visual.InkTexture->Filter = TF_Bilinear;
	Visual.InkTexture->AddressX = TA_Clamp;
	Visual.InkTexture->AddressY = TA_Clamp;
	Visual.InkTexture->NeverStream = true;

	FTexturePlatformData* PlatformData = Visual.InkTexture->GetPlatformData();
	if (!PlatformData || PlatformData->Mips.Num() == 0)
	{
		return;
	}

	FColor* Pixels = static_cast<FColor*>(PlatformData->Mips[0].BulkData.Lock(LOCK_READ_WRITE));
	if (!Pixels)
	{
		PlatformData->Mips[0].BulkData.Unlock();
		return;
	}

	const FColor Ink = Glyph.Ink.InkColor.ToFColor(true);
	for (int32 Index = 0; Index < Glyph.Ink.Density.Num(); ++Index)
	{
		Pixels[Index] = FColor(Ink.R, Ink.G, Ink.B, Glyph.Ink.Density[Index]);
	}

	PlatformData->Mips[0].BulkData.Unlock();
	Visual.InkTexture->UpdateResource();

	// ---- 平面墨迹 quad ----
	Visual.InkQuad = NewObject<UProceduralMeshComponent>(this,
		*FString::Printf(TEXT("GlyphInkQuad_%d"), GlyphIndex));
	Visual.InkQuad->SetupAttachment(GlyphRoot);
	Visual.InkQuad->SetCastShadow(false);
	Visual.InkQuad->bUseAsyncCooking = false;
	Visual.InkQuad->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	Visual.InkQuad->SetCollisionResponseToAllChannels(ECR_Ignore);
	Visual.InkQuad->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block);
	AddInstanceComponent(Visual.InkQuad);
	Visual.InkQuad->RegisterComponent();

	FVector LocalCenter;
	float HalfW = 0.0f;
	float HalfH = 0.0f;
	float RollDeg = 0.0f;
	GetGlyphLocalPlacement(GlyphIndex, LocalCenter, HalfW, HalfH, RollDeg);

	TArray<FVector> Vertices;
	Vertices.Add(FVector(0.0f, -HalfW, HalfH));
	Vertices.Add(FVector(0.0f, HalfW, HalfH));
	Vertices.Add(FVector(0.0f, HalfW, -HalfH));
	Vertices.Add(FVector(0.0f, -HalfW, -HalfH));

	TArray<int32> Triangles = { 0, 2, 1, 0, 3, 2 };
	TArray<FVector> Normals;
	Normals.Init(FVector::ForwardVector, 4);
	TArray<FVector2D> UVs;
	UVs.Add(FVector2D(0.0f, 0.0f));
	UVs.Add(FVector2D(1.0f, 0.0f));
	UVs.Add(FVector2D(1.0f, 1.0f));
	UVs.Add(FVector2D(0.0f, 1.0f));

	Visual.InkQuad->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), true);
	Visual.InkQuad->SetRelativeLocation(LocalCenter);
	Visual.InkQuad->SetRelativeRotation(FRotator(0.0f, 0.0f, RollDeg));
	Visual.InkQuad->SetRelativeScale3D(FVector::OneVector);
	Visual.InkQuad->SetVisibility(true);

	Visual.InkMaterial = CreateTextureMaterial(Visual.InkTexture, InkMaterialParent,
		*FString::Printf(TEXT("GlyphInk_%d"), GlyphIndex));
	if (IsValid(Visual.InkMaterial))
	{
		Visual.InkQuad->SetMaterial(0, Visual.InkMaterial);
	}
}

bool ACalliMountActor::EnsureGlyph3D(int32 GlyphIndex)
{
	if (!Record.Glyphs.IsValidIndex(GlyphIndex) || !GlyphVisuals.IsValidIndex(GlyphIndex))
	{
		return false;
	}

	const FCalliPaperGlyph& Glyph = Record.Glyphs[GlyphIndex];
	if (!Glyph.Ink.IsValid() || !IsValid(GlyphRoot))
	{
		return false;
	}

	FCalliPaperGlyphVisual& Visual = GlyphVisuals[GlyphIndex];

	if (!IsValid(Visual.Glyph3D))
	{
		TArray<float> Density;
		Glyph.Ink.ToFloatDensity(Density);

		const FCalliMeshParams Params = Glyph.Ink.ToMeshParams();
		FCalliMeshData MeshData;

		bool bBuilt = false;
		if (Glyph.Ink.bUseMrRelief)
		{
			bBuilt = FCalliMeshBuilder::BuildMrRelief(Density, Glyph.Ink.Width, Glyph.Ink.Height,
				Params, MeshData);
		}
		if (!bBuilt)
		{
			bBuilt = FCalliMeshBuilder::Build(Density, Glyph.Ink.Width, Glyph.Ink.Height,
				Params, MeshData);
		}
		if (!bBuilt)
		{
			UE_LOG(LogCalliMountActor, Warning,
				TEXT("[CalliMount] 字迹 %d 的密度场无法生成 3D 网格"), GlyphIndex);
			return false;
		}

		UCalliGlyphComponent* Glyph3D = NewObject<UCalliGlyphComponent>(this,
			*FString::Printf(TEXT("Glyph3D_%d"), GlyphIndex));
		Glyph3D->SetupAttachment(GlyphRoot);
		Glyph3D->SetCastShadow(false);
		Glyph3D->bUseAsyncCooking = false;
		Glyph3D->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
		Glyph3D->SetCollisionResponseToAllChannels(ECR_Ignore);
		Glyph3D->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block);
		AddInstanceComponent(Glyph3D);
		Glyph3D->RegisterComponent();

		Glyph3D->CreateMeshSection_LinearColor(0, MeshData.Vertices, MeshData.Triangles,
			MeshData.Normals, MeshData.UVs, TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);

		if (IsValid(Visual.InkMaterial))
		{
			Glyph3D->SetMaterial(0, Visual.InkMaterial);
		}

		Glyph3D->GlyphIndex = GlyphIndex;
		Glyph3D->TriangleCount = MeshData.Triangles.Num() / 3;
		Glyph3D->PixelStep = MeshData.PixelStep;

		Visual.Glyph3D = Glyph3D;
	}

	// 每次都重置弹起动画：第一次创建 / 收起后重新弹起都走这里
	FVector LocalCenter;
	float HalfW = 0.0f;
	float HalfH = 0.0f;
	float RollDeg = 0.0f;
	GetGlyphLocalPlacement(GlyphIndex, LocalCenter, HalfW, HalfH, RollDeg);

	const float LiftMin = FMath::Min(GlyphLiftMinCm, GlyphLiftMaxCm);
	const float LiftMax = FMath::Max(GlyphLiftMinCm, GlyphLiftMaxCm);
	const float LiftCm = FMath::FRandRange(LiftMin, LiftMax);
	const float PaperFrontX = Record.ThicknessCm * 0.5f + InkSurfaceOffsetCm;

	const float TiltDeg = FMath::FRandRange(-GlyphPopTiltDeg, GlyphPopTiltDeg);
	const float UniformScale = FMath::Max(0.001f, Glyph.Ink.PixelToCm) * Glyph.Scale;

	Visual.PopBaseScale = FVector(UniformScale);
	Visual.PopStartLocation = FVector(PaperFrontX, LocalCenter.Y, LocalCenter.Z);
	Visual.PopTargetLocation = FVector(PaperFrontX + LiftCm, LocalCenter.Y, LocalCenter.Z);
	Visual.PopStartRotation = FRotator(TiltDeg, 0.0f, RollDeg).Quaternion();
	Visual.PopTargetRotation = FRotator(0.0f, 0.0f, RollDeg).Quaternion();
	Visual.PopStartThicknessFactor = FMath::Clamp(GlyphPopStartThickness, 0.05f, 1.0f);
	Visual.PopDuration = FMath::Max(0.01f, GlyphPopSeconds);
	Visual.PopElapsed = 0.0f;

	Visual.Glyph3D->SetRelativeLocation(Visual.PopStartLocation);
	Visual.Glyph3D->SetRelativeRotation(Visual.PopStartRotation);
	Visual.Glyph3D->SetRelativeScale3D(FVector(
		UniformScale * Visual.PopStartThicknessFactor, UniformScale, UniformScale));
	Visual.Glyph3D->SetVisibility(true);

	return true;
}

void ACalliMountActor::GetGlyphLocalPlacement(int32 GlyphIndex, FVector& OutCenter,
	float& OutHalfW, float& OutHalfH, float& OutRollDeg) const
{
	OutCenter = FVector::ZeroVector;
	OutHalfW = 0.5f;
	OutHalfH = 0.5f;
	OutRollDeg = 0.0f;

	if (!Record.Glyphs.IsValidIndex(GlyphIndex))
	{
		return;
	}

	const FCalliPaperGlyph& Glyph = Record.Glyphs[GlyphIndex];
	const float PaperW = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.X));
	const float PaperH = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y));

	OutCenter.X = Record.ThicknessCm * 0.5f + InkSurfaceOffsetCm;
	OutCenter.Y = (static_cast<float>(Glyph.UvCenter.X) - 0.5f) * PaperW;
	// 纸面 V 向下，本地 +Z 向上
	OutCenter.Z = (0.5f - static_cast<float>(Glyph.UvCenter.Y)) * PaperH;

	OutHalfW = FMath::Max(0.1f, static_cast<float>(Glyph.Ink.SizeCm.X) * Glyph.Scale * 0.5f);
	OutHalfH = FMath::Max(0.1f, static_cast<float>(Glyph.Ink.SizeCm.Y) * Glyph.Scale * 0.5f);
	OutRollDeg = Glyph.RotationDeg;
}

UMaterialInstanceDynamic* ACalliMountActor::CreateTextureMaterial(UTexture2D* Texture,
	UMaterialInterface* Parent, const TCHAR* DebugName)
{
	if (!IsValid(Texture) || !IsValid(Parent))
	{
		UE_LOG(LogCalliMountActor, Warning,
			TEXT("[CalliMount] %s 材质创建失败（贴图或父材质为空）"), DebugName);
		return nullptr;
	}

	UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(Parent, this);
	if (IsValid(Material))
	{
		Material->SetTextureParameterValue(InkTextureParam, Texture);
	}
	return Material;
}

FTransform ACalliMountActor::MakeSurfaceTransform(const FVector& SurfaceLocation,
	const FVector& SurfaceNormal, const FVector& UpHint)
{
	FVector Normal = SurfaceNormal.GetSafeNormal();
	if (Normal.IsNearlyZero())
	{
		Normal = FVector::ForwardVector;
	}

	FVector Up = UpHint.GetSafeNormal();
	if (Up.IsNearlyZero() || FMath::Abs(FVector::DotProduct(Up, Normal)) > 0.99f)
	{
		Up = FVector::UpVector;
	}
	if (FMath::Abs(FVector::DotProduct(Up, Normal)) > 0.99f)
	{
		Up = FVector::RightVector;
	}

	const FVector TangentZ = (Up - Normal * FVector::DotProduct(Up, Normal)).GetSafeNormal();
	const FQuat Rotation = FRotationMatrix::MakeFromXZ(Normal, TangentZ).ToQuat();

	return FTransform(Rotation, SurfaceLocation);
}

// ======================================================================
// 墙面整张纸交互
// ======================================================================

void ACalliMountActor::UpdateHandPinchStates()
{
	// 同一帧只刷新一次手部数据：多张纸同时 Tick 时共用
	static uint64 LastHandFrame = ~0ull;
	if (LastHandFrame != GFrameCounter)
	{
		UCalliPicoGrabComponent::UpdatePicoHandTracking();
		LastHandFrame = GFrameCounter;
	}

	for (int32 HandIndex = 0; HandIndex < 2; ++HandIndex)
	{
		bHandPinchStarted[HandIndex] = false;

		const EControllerHand Hand =
			(HandIndex == 0) ? EControllerHand::Left : EControllerHand::Right;

		FVector ThumbTip;
		FVector IndexTip;
		if (!UCalliPicoGrabComponent::GetHandTips(Hand, ThumbTip, IndexTip))
		{
			bHandPinchKnown[HandIndex] = false;
			bHandPinch[HandIndex] = false;
			continue;
		}

		const float TipDistanceCm = FVector::Dist(ThumbTip, IndexTip);
		const bool bWasPinching = bHandPinchKnown[HandIndex] && bHandPinch[HandIndex];
		const bool bNowPinching = bWasPinching
			? (TipDistanceCm <= PinchReleaseDistanceCm)
			: (TipDistanceCm <= PinchStartDistanceCm);

		bHandPinchStarted[HandIndex] = bNowPinching && !bWasPinching;
		bHandPinch[HandIndex] = bNowPinching;
		bHandPinchKnown[HandIndex] = true;
		HandPinchPointCache[HandIndex] = (ThumbTip + IndexTip) * 0.5f;
	}
}

bool ACalliMountActor::GetHandPinchPoint(int32 HandIndex, FVector& OutPoint) const
{
	if (HandIndex < 0 || HandIndex >= 2 || !bHandPinchKnown[HandIndex])
	{
		return false;
	}
	OutPoint = HandPinchPointCache[HandIndex];
	return true;
}

bool ACalliMountActor::RaycastPaperPlane(const FVector& Origin, const FVector& Direction,
	FVector& OutHit, FVector& OutLocalHit) const
{
	const FTransform PaperTransform = GetActorTransform();
	const FVector LocalOrigin = PaperTransform.InverseTransformPosition(Origin);
	const FVector LocalDirection = PaperTransform.InverseTransformVectorNoScale(Direction);

	if (FMath::Abs(LocalDirection.X) < 1e-4f)
	{
		return false;
	}

	const float HalfT = FMath::Max(0.0f, Record.ThicknessCm * 0.5f);
	const float PlaneX = HalfT + InkSurfaceOffsetCm;
	const float Distance = (PlaneX - LocalOrigin.X) / LocalDirection.X;
	if (Distance <= 0.0f)
	{
		return false;
	}

	const FVector LocalHit = LocalOrigin + LocalDirection * Distance;
	const float HalfW = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.X)) * 0.5f;
	const float HalfH = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;
	if (FMath::Abs(LocalHit.Y) > HalfW || FMath::Abs(LocalHit.Z) > HalfH)
	{
		return false;
	}

	OutLocalHit = LocalHit;
	OutHit = PaperTransform.TransformPosition(LocalHit);
	return true;
}

bool ACalliMountActor::RaycastWall(const FVector& Origin, const FVector& Direction,
	FVector& OutHit, FVector& OutNormal) const
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return false;
	}

	const FVector TraceDirection = Direction.GetSafeNormal();
	if (TraceDirection.IsNearlyZero())
	{
		return false;
	}

	FCollisionQueryParams QueryParams(SCENE_QUERY_STAT(CalliPaperWallTrace), false, this);
	const FVector TraceEnd = Origin + TraceDirection * GhostTraceDistanceCm;

	FHitResult HitResult;
	if (!World->LineTraceSingleByChannel(HitResult, Origin, TraceEnd, ECC_Visibility, QueryParams))
	{
		return false;
	}

	// 只接受大致正对观者的表面，避免吸到天花板/地面背面
	if (FVector::DotProduct(HitResult.ImpactNormal, TraceDirection) > -0.1f)
	{
		return false;
	}

	OutHit = HitResult.ImpactPoint;
	OutNormal = HitResult.ImpactNormal;
	return true;
}

void ACalliMountActor::UpdateMountedInteraction(float DeltaSeconds)
{
	UpdateHandPinchStates();

	FVector GazeOrigin;
	FVector GazeDirection;
	const bool bHasGaze = GetCurrentGazeRay(GazeOrigin, GazeDirection);

	FVector PaperHit = FVector::ZeroVector;
	FVector PaperLocalHit = FVector::ZeroVector;
	const bool bGazeOnPaper = bHasGaze
		&& RaycastPaperPlane(GazeOrigin, GazeDirection, PaperHit, PaperLocalHit);

	if (bGazeOnPaper)
	{
		LastPaperGazeHit = PaperHit;
		bHasLastPaperGazeHit = true;
	}

	if (WallGrabPhase == EWallGrabPhase::None)
	{
		// 注视停留 -> 整张纸高亮选中
		if (bGazeOnPaper)
		{
			PaperSelectLost = 0.0f;
			PaperSelectDwell += DeltaSeconds;
			if (!bHighlighted && PaperSelectDwell >= PaperSelectDwellSeconds)
			{
				SetHighlighted(true);
			}
		}
		else
		{
			PaperSelectDwell = 0.0f;
			if (bHighlighted)
			{
				PaperSelectLost += DeltaSeconds;
				if (PaperSelectLost >= PaperSelectLoseGraceSeconds)
				{
					SetHighlighted(false);
				}
			}
		}

		// 选中状态下捏合 -> 进入 150ms 锁定
		if (bHighlighted)
		{
			for (int32 HandIndex = 0; HandIndex < 2; ++HandIndex)
			{
				if (!bHandPinchStarted[HandIndex])
				{
					continue;
				}

				FVector PinchPoint;
				if (!GetHandPinchPoint(HandIndex, PinchPoint))
				{
					continue;
				}

				const FVector ReferencePoint = bGazeOnPaper
					? PaperHit
					: (bHasLastPaperGazeHit ? LastPaperGazeHit : GetActorLocation());
				if (FVector::Dist(PinchPoint, ReferencePoint) > GrabMaxHandDistanceCm)
				{
					continue;
				}

				StartWallGrab(HandIndex, PinchPoint, static_cast<float>(PaperLocalHit.Z));
				break;
			}
		}
		return;
	}

	if (WallGrabPhase == EWallGrabPhase::Locking)
	{
		if (!bHandPinch[ActiveHandIndex])
		{
			// 150ms 内松手 = 取消
			FinishWallGrab(false);
			return;
		}

		WallGrabElapsed += DeltaSeconds;
		if (WallGrabElapsed >= GrabLockSeconds)
		{
			WallGrabPhase = EWallGrabPhase::Dragging;
		}
		return;
	}

	TickWallGrab(DeltaSeconds);
}

void ACalliMountActor::StartWallGrab(int32 HandIndex, const FVector& PinchPoint, float LocalHitZ)
{
	WallGrabPhase = EWallGrabPhase::Locking;
	ActiveHandIndex = HandIndex;
	WallGrabElapsed = 0.0f;
	GrabStartPinch = PinchPoint;
	GrabStartLocation = GetActorLocation();
	GrabPaperRight = GetActorRightVector();
	GrabPaperUp = GetActorUpVector();
	GrabPaperNormal = GetActorForwardVector();
	GrabLocalHitZ = LocalHitZ;
	PeelDistanceCm = 0.0f;

	// 拖动期间别让锚点组件把 Actor 拽回原位；建新锚点时再交给 PICO
	if (IsValid(AnchorComponent))
	{
		AnchorComponent->SetComponentTickEnabled(false);
	}
}

void ACalliMountActor::TickWallGrab(float DeltaSeconds)
{
	FVector PinchPoint;
	if (!bHandPinch[ActiveHandIndex]
		|| !GetHandPinchPoint(ActiveHandIndex, PinchPoint))
	{
		FinishWallGrab(false);
		return;
	}

	const FVector Delta = PinchPoint - GrabStartPinch;
	const float RightOffset = FVector::DotProduct(Delta, GrabPaperRight);
	const float UpOffset = FVector::DotProduct(Delta, GrabPaperUp);
	const float OutwardCm = FMath::Max(0.0f, FVector::DotProduct(Delta, GrabPaperNormal));

	SetActorLocation(
		GrabStartLocation + GrabPaperRight * RightOffset + GrabPaperUp * UpOffset,
		false, nullptr, ETeleportType::TeleportPhysics);

	PeelDistanceCm = OutwardCm;
	ApplyPeelPreview(OutwardCm, GrabLocalHitZ);

	if (OutwardCm >= PeelDetachDistanceCm)
	{
		FinishWallGrab(true);
	}
}

void ACalliMountActor::FinishWallGrab(bool bDetach)
{
	const int32 HandIndex = ActiveHandIndex;

	WallGrabPhase = EWallGrabPhase::None;
	ActiveHandIndex = INDEX_NONE;
	WallGrabElapsed = 0.0f;
	PeelDistanceCm = 0.0f;
	ResetPeelPreview();

	UCalliMountSubsystem* MountSubsystem = GetWorld()
		? GetWorld()->GetSubsystem<UCalliMountSubsystem>()
		: nullptr;

	if (bDetach)
	{
		SetHighlighted(false);
		SetState(ECalliMountState::Held);

		// 手还捏着就继续拿在手里；松手后由 Held 逻辑送回眼前
		FVector PinchPoint;
		bCarryingInHand = (HandIndex >= 0 && bHandPinch[HandIndex])
			&& GetHandPinchPoint(HandIndex, PinchPoint);
		CarryingHandIndex = bCarryingInHand ? HandIndex : INDEX_NONE;
		if (bCarryingInHand)
		{
			CarryOffset = GetActorLocation() - PinchPoint;
		}

		// 墙上的锚点要移除，否则下次启动还会回墙上
		if (MountSubsystem)
		{
			MountSubsystem->DetachPaperFromWall(this);
		}
		return;
	}

	// 没揭下：位置动了就重建锚点，没动就恢复锚点驱动
	const bool bMoved = FVector::Dist(GetActorLocation(), GrabStartLocation) >= 0.2f;
	if (bMoved && MountSubsystem)
	{
		MountSubsystem->MovePaperOnWall(this, GetActorTransform());
	}
	else if (IsValid(AnchorComponent))
	{
		AnchorComponent->SetComponentTickEnabled(true);
	}
}

void ACalliMountActor::ApplyPeelPreview(float OutwardCm, float LocalHitZ)
{
	if (!IsValid(ContentRoot))
	{
		return;
	}

	const float Range = FMath::Max(0.01f, PeelDetachDistanceCm - PeelPreviewDistanceCm);
	const float Alpha = FMath::Clamp(
		(OutwardCm - PeelPreviewDistanceCm) / Range, 0.0f, 1.0f);
	if (Alpha <= KINDA_SMALL_NUMBER)
	{
		ResetPeelPreview();
		return;
	}

	const float HalfH = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;
	const bool bGrabUpperHalf = LocalHitZ >= 0.0f;

	// 抓上半部分就以下边为铰链，反过来以上边为铰链
	const float HingeZ = bGrabUpperHalf ? -HalfH : HalfH;
	const float Sign = bGrabUpperHalf ? 1.0f : -1.0f;
	const float AngleRad = FMath::DegreesToRadians(Sign * PeelPreviewMaxAngleDeg * Alpha);

	const FQuat Rotation(FVector::RightVector, AngleRad);
	const FVector HingeLocation(0.0f, 0.0f, HingeZ);
	const FVector RelativeLocation = HingeLocation - Rotation.RotateVector(HingeLocation);

	ContentRoot->SetRelativeRotation(Rotation);
	ContentRoot->SetRelativeLocation(RelativeLocation);
}

void ACalliMountActor::ResetPeelPreview()
{
	if (IsValid(ContentRoot))
	{
		ContentRoot->SetRelativeRotation(FQuat::Identity);
		ContentRoot->SetRelativeLocation(FVector::ZeroVector);
	}
}

void ACalliMountActor::UpdateHeldInteraction(float DeltaSeconds)
{
	UpdateHandPinchStates();

	if (!bCarryingInHand)
	{
		UpdateHeldFloating(DeltaSeconds);

		// 视线正落在某个字迹上时，右手捏合用于「确认生成 3D」，不再当成抓整张纸
		bool bGazeOnGlyph = false;
		if (bEditingEnabled)
		{
			FVector GazeOrigin;
			FVector GazeDirection;
			bGazeOnGlyph = GetCurrentGazeRay(GazeOrigin, GazeDirection)
				&& FindGlyphByWorldRay(GazeOrigin, GazeDirection) != INDEX_NONE;
		}

		// 捏住眼前的纸 -> 拿在手里，可以走去墙边
		for (int32 HandIndex = 0; HandIndex < 2; ++HandIndex)
		{
			if (!bHandPinchStarted[HandIndex])
			{
				continue;
			}

			// 只有点过「锁定」之后才能拿起纸张挂回墙上
			if (!bPaperLocked)
			{
				continue;
			}

			if (HandIndex == 1 && bGazeOnGlyph)
			{
				continue;
			}

			FVector PinchPoint;
			if (!GetHandPinchPoint(HandIndex, PinchPoint))
			{
				continue;
			}

			if (FVector::Dist(PinchPoint, GetActorLocation()) > GrabMaxHandDistanceCm)
			{
				continue;
			}

			StartCarryingInHand(HandIndex, PinchPoint);
			break;
		}
		return;
	}

	UpdateHeldCarrying(DeltaSeconds);
}

void ACalliMountActor::UpdateHeldFloating(float DeltaSeconds)
{
	FVector ViewLocation;
	FVector ViewDirection;
	FVector ViewUp;

	if (!GetHeadView(this, ViewLocation, ViewDirection, ViewUp))
	{
		if (GetCurrentGazeRay(ViewLocation, ViewDirection))
		{
			ViewUp = FVector::UpVector;
		}
		else
		{
			return;
		}
	}

	const FVector Forward = ViewDirection.GetSafeNormal();
	const FVector TargetLocation = ViewLocation + Forward * FMath::Max(20.0f, HeldDistanceCm);
	// 纸面法线朝观者：+X = -视线方向
	const FTransform TargetTransform = MakeSurfaceTransform(TargetLocation, -Forward, ViewUp);

	const float Alpha = 1.0f - FMath::Exp(-FMath::Max(0.1f, HeldFollowSpeed) * DeltaSeconds);
	SetActorLocation(FMath::Lerp(GetActorLocation(), TargetTransform.GetLocation(), Alpha),
		false, nullptr, ETeleportType::TeleportPhysics);
	SetActorRotation(FQuat::Slerp(GetActorQuat(), TargetTransform.GetRotation(), Alpha));
}

void ACalliMountActor::StartCarryingInHand(int32 HandIndex, const FVector& PinchPoint)
{
	bCarryingInHand = true;
	CarryingHandIndex = HandIndex;
	CarryOffset = GetActorLocation() - PinchPoint;
}

void ACalliMountActor::UpdateHeldCarrying(float DeltaSeconds)
{
	FVector PinchPoint;
	if (CarryingHandIndex < 0 || !bHandPinch[CarryingHandIndex]
		|| !GetHandPinchPoint(CarryingHandIndex, PinchPoint))
	{
		// 松手：看着墙就挂上去，否则回到眼前悬浮
		FinishCarryingInHand(bGhostActive);
		return;
	}

	SetActorLocation(PinchPoint + CarryOffset, false, nullptr, ETeleportType::TeleportPhysics);

	// 边走边看墙：显示半透明纸影 + 中心停留环
	UpdateAttachGhost(DeltaSeconds);
}

void ACalliMountActor::FinishCarryingInHand(bool bAttach)
{
	bCarryingInHand = false;
	CarryingHandIndex = INDEX_NONE;

	if (bAttach && bGhostActive)
	{
		AttachPaperToGhost();
		return;
	}

	HideAttachGhost();
}

void ACalliMountActor::EnsureGhostVisuals()
{
	if (!IsValid(GhostPaperMesh))
	{
		GhostPaperMesh = NewObject<UProceduralMeshComponent>(this, TEXT("GhostPaperMesh"));
		GhostPaperMesh->SetupAttachment(SceneRoot);
		GhostPaperMesh->SetCastShadow(false);
		GhostPaperMesh->bUseAsyncCooking = false;
		GhostPaperMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		AddInstanceComponent(GhostPaperMesh);
		GhostPaperMesh->RegisterComponent();
		GhostPaperMesh->SetVisibility(false);
	}

	if (!IsValid(GhostRingMesh))
	{
		GhostRingMesh = NewObject<UProceduralMeshComponent>(this, TEXT("GhostRingMesh"));
		GhostRingMesh->SetupAttachment(SceneRoot);
		GhostRingMesh->SetCastShadow(false);
		GhostRingMesh->bUseAsyncCooking = false;
		GhostRingMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		AddInstanceComponent(GhostRingMesh);
		GhostRingMesh->RegisterComponent();
		GhostRingMesh->SetVisibility(false);
	}

	if (!IsValid(GhostMID))
	{
		UMaterialInterface* Parent = LoadObject<UMaterialInterface>(nullptr, GhostMaterialPath);
		if (!IsValid(Parent))
		{
			Parent = UMaterial::GetDefaultMaterial(MD_Surface);
		}

		GhostMID = UMaterialInstanceDynamic::Create(Parent, this);
		if (IsValid(GhostMID))
		{
			GhostMID->SetVectorParameterValue(TEXT("Color"),
				FLinearColor(Record.PaperColor.R, Record.PaperColor.G, Record.PaperColor.B, 1.0f));
			GhostMID->SetScalarParameterValue(TEXT("Opacity"), 0.32f);
		}
	}

	if (!IsValid(GhostRingMID))
	{
		UMaterialInterface* Parent = LoadObject<UMaterialInterface>(nullptr, GhostMaterialPath);
		if (!IsValid(Parent))
		{
			Parent = UMaterial::GetDefaultMaterial(MD_Surface);
		}

		GhostRingMID = UMaterialInstanceDynamic::Create(Parent, this);
		if (IsValid(GhostRingMID))
		{
			GhostRingMID->SetVectorParameterValue(TEXT("Color"),
				FLinearColor(1.0f, 0.78f, 0.15f, 1.0f));
			GhostRingMID->SetScalarParameterValue(TEXT("Opacity"), 0.9f);
		}
	}

	// 纸影：一张双面薄片
	if (IsValid(GhostPaperMesh) && GhostPaperMesh->GetNumSections() == 0)
	{
		const float HalfW = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.X)) * 0.5f;
		const float HalfH = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;

		TArray<FVector> Vertices;
		TArray<int32> Triangles;
		TArray<FVector> Normals;
		TArray<FVector2D> UVs;

		// 正面（+X 朝观者）
		Vertices.Add(FVector(0.0f, -HalfW, HalfH));
		Vertices.Add(FVector(0.0f, HalfW, HalfH));
		Vertices.Add(FVector(0.0f, HalfW, -HalfH));
		Vertices.Add(FVector(0.0f, -HalfW, -HalfH));
		Triangles.Append({ 0, 2, 1, 0, 3, 2 });

		// 背面（法线 -X），轻微后退避免重叠
		const int32 BackBase = Vertices.Num();
		Vertices.Add(FVector(-0.05f, -HalfW, HalfH));
		Vertices.Add(FVector(-0.05f, HalfW, HalfH));
		Vertices.Add(FVector(-0.05f, HalfW, -HalfH));
		Vertices.Add(FVector(-0.05f, -HalfW, -HalfH));
		Triangles.Append({ BackBase + 0, BackBase + 1, BackBase + 2,
			BackBase + 0, BackBase + 2, BackBase + 3 });

		Normals.Init(FVector::ForwardVector, Vertices.Num());
		UVs.Add(FVector2D(0.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 1.0f));
		UVs.Add(FVector2D(0.0f, 1.0f));
		UVs.Add(FVector2D(0.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 0.0f));
		UVs.Add(FVector2D(1.0f, 1.0f));
		UVs.Add(FVector2D(0.0f, 1.0f));

		GhostPaperMesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
			TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);
		if (IsValid(GhostMID))
		{
			GhostPaperMesh->SetMaterial(0, GhostMID);
		}
	}
}

void ACalliMountActor::UpdateAttachGhost(float DeltaSeconds)
{
	FVector ViewLocation;
	FVector ViewDirection;
	FVector ViewUp;

	bool bHasView = GetHeadView(this, ViewLocation, ViewDirection, ViewUp);
	if (!bHasView && GetCurrentGazeRay(ViewLocation, ViewDirection))
	{
		ViewUp = FVector::UpVector;
		bHasView = true;
	}

	FVector WallHit;
	FVector WallNormal;
	if (!bHasView || !RaycastWall(ViewLocation, ViewDirection, WallHit, WallNormal))
	{
		HideAttachGhost();
		return;
	}

	EnsureGhostVisuals();

	GhostTransform = MakeSurfaceTransform(WallHit, WallNormal, ViewUp);
	GhostDwellSeconds = FMath::Min(GhostDwellSeconds + DeltaSeconds,
		FMath::Max(0.01f, AttachDwellSeconds));

	if (IsValid(GhostPaperMesh))
	{
		GhostPaperMesh->SetWorldTransform(GhostTransform);
		GhostPaperMesh->SetVisibility(true);
	}
	if (IsValid(GhostRingMesh))
	{
		GhostRingMesh->SetWorldTransform(GhostTransform);
		GhostRingMesh->SetVisibility(true);
	}

	bGhostActive = true;

	const float TargetProgress = FMath::Clamp(GhostDwellSeconds / FMath::Max(0.01f, AttachDwellSeconds),
		0.0f, 1.0f);
	if (FMath::Abs(TargetProgress - GhostRingBuiltProgress) > 0.01f)
	{
		BuildGhostRingMesh(TargetProgress);
	}
}

void ACalliMountActor::HideAttachGhost()
{
	bGhostActive = false;
	GhostDwellSeconds = 0.0f;
	GhostRingBuiltProgress = -1.0f;

	if (IsValid(GhostPaperMesh))
	{
		GhostPaperMesh->SetVisibility(false);
	}
	if (IsValid(GhostRingMesh))
	{
		GhostRingMesh->SetVisibility(false);
	}
}

void ACalliMountActor::BuildGhostRingMesh(float Progress)
{
	if (!IsValid(GhostRingMesh))
	{
		return;
	}

	GhostRingBuiltProgress = Progress;

	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;

	const float RingRadiusCm = 4.0f;
	const float RingThicknessCm = 0.35f;
	const int32 RingSegments = 96;
	const float PlaneX = 0.15f;
	const float ClampedProgress = FMath::Clamp(Progress, 0.0f, 1.0f);
	const int32 ArcSegments = FMath::Max(0, FMath::RoundToInt(RingSegments * ClampedProgress));

	// 停留环：从正上方（-90°）开始顺时针画
	for (int32 i = 0; i <= ArcSegments; ++i)
	{
		const float Alpha = (ArcSegments > 0) ? (static_cast<float>(i) / ArcSegments) : 0.0f;
		const float Angle = -HALF_PI + 2.0f * PI * ClampedProgress * Alpha;
		const float Cos = FMath::Cos(Angle);
		const float Sin = FMath::Sin(Angle);

		Vertices.Add(FVector(PlaneX, (RingRadiusCm - RingThicknessCm) * Cos,
			(RingRadiusCm - RingThicknessCm) * Sin));
		Vertices.Add(FVector(PlaneX, RingRadiusCm * Cos, RingRadiusCm * Sin));
	}

	for (int32 i = 0; i < ArcSegments; ++i)
	{
		const int32 Inner = i * 2;
		const int32 Outer = Inner + 1;
		const int32 InnerNext = Inner + 2;
		const int32 OuterNext = Inner + 3;

		Triangles.Append({ Inner, Outer, OuterNext });
		Triangles.Append({ Inner, OuterNext, InnerNext });
	}

	// 中心锚点图标：一个小圆点
	const int32 DotCenterIndex = Vertices.Num();
	const int32 DotSegments = 24;
	const float DotRadiusCm = 0.6f;
	Vertices.Add(FVector(PlaneX, 0.0f, 0.0f));
	for (int32 i = 0; i < DotSegments; ++i)
	{
		const float Angle = 2.0f * PI * static_cast<float>(i) / DotSegments;
		Vertices.Add(FVector(PlaneX, DotRadiusCm * FMath::Cos(Angle), DotRadiusCm * FMath::Sin(Angle)));
	}
	for (int32 i = 0; i < DotSegments; ++i)
	{
		const int32 Current = DotCenterIndex + 1 + i;
		const int32 Next = DotCenterIndex + 1 + ((i + 1) % DotSegments);
		Triangles.Append({ DotCenterIndex, Current, Next });
	}

	Normals.Init(FVector::ForwardVector, Vertices.Num());
	UVs.Init(FVector2D::ZeroVector, Vertices.Num());

	GhostRingMesh->ClearAllMeshSections();
	GhostRingMesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);
	if (IsValid(GhostRingMID))
	{
		GhostRingMesh->SetMaterial(0, GhostRingMID);
	}
}

void ACalliMountActor::AttachPaperToGhost()
{
	const FTransform TargetTransform = GhostTransform;
	HideAttachGhost();

	SetActorTransform(TargetTransform);
	SetState(ECalliMountState::Mounted);
	SetHighlighted(false);
	PlayStampAnim();

	if (UCalliMountSubsystem* MountSubsystem = GetWorld()
		? GetWorld()->GetSubsystem<UCalliMountSubsystem>()
		: nullptr)
	{
		MountSubsystem->MountPaperToWall(this, TargetTransform);
	}
}

// ======================================================================
// 摘下后：纸下方三个悬浮按钮（编辑/锁定、整体销毁、放回作品库）
// ======================================================================

void ACalliMountActor::EnsureHeldButtonVisuals()
{
	if (bHeldButtonsBuilt || !IsValid(SceneRoot))
	{
		return;
	}
	bHeldButtonsBuilt = true;

	auto CreateMeshComponent = [this](const TCHAR* ComponentName) -> UProceduralMeshComponent*
	{
		UProceduralMeshComponent* Mesh = NewObject<UProceduralMeshComponent>(this, ComponentName);
		Mesh->SetupAttachment(SceneRoot);
		Mesh->SetCastShadow(false);
		Mesh->bUseAsyncCooking = false;
		Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		AddInstanceComponent(Mesh);
		Mesh->RegisterComponent();
		Mesh->SetVisibility(false);
		return Mesh;
	};

	DestroyButtonDisc = CreateMeshComponent(TEXT("DestroyButtonDisc"));
	DestroyButtonIcon = CreateMeshComponent(TEXT("DestroyButtonIcon"));
	DestroyButtonRing = CreateMeshComponent(TEXT("DestroyButtonRing"));
	LibraryButtonDisc = CreateMeshComponent(TEXT("LibraryButtonDisc"));
	LibraryButtonIcon = CreateMeshComponent(TEXT("LibraryButtonIcon"));
	EditButtonDisc = CreateMeshComponent(TEXT("EditButtonDisc"));
	EditButtonPencilIcon = CreateMeshComponent(TEXT("EditButtonPencilIcon"));
	EditButtonLockIcon = CreateMeshComponent(TEXT("EditButtonLockIcon"));

	// ---- 材质：沿用纸影的无光照半透明材质，参数 Color / Opacity ----
	UMaterialInterface* ParentMaterial = LoadObject<UMaterialInterface>(nullptr, GhostMaterialPath);
	if (!IsValid(ParentMaterial))
	{
		ParentMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
	}

	auto MakeButtonMID = [this, ParentMaterial](const FLinearColor& Color, float Opacity)
	{
		UMaterialInstanceDynamic* MID = UMaterialInstanceDynamic::Create(ParentMaterial, this);
		if (IsValid(MID))
		{
			MID->SetVectorParameterValue(TEXT("Color"), Color);
			MID->SetScalarParameterValue(TEXT("Opacity"), Opacity);
		}
		return MID;
	};

	DestroyButtonMID = MakeButtonMID(DestroyButtonColor, 0.92f);
	LibraryButtonMID = MakeButtonMID(LibraryButtonColor, 0.92f);
	EditButtonMID = MakeButtonMID(EditButtonIdleColor, 0.92f);
	ButtonIconMID = MakeButtonMID(ButtonIconColor, 1.0f);
	DestroyRingMID = MakeButtonMID(DestroyRingColor, 0.95f);

	auto CommitMesh = [](UProceduralMeshComponent* Mesh, const TArray<FVector>& Vertices,
		const TArray<int32>& Triangles, UMaterialInterface* Material)
	{
		TArray<FVector> Normals;
		Normals.Init(FVector::ForwardVector, Vertices.Num());
		TArray<FVector2D> UVs;
		UVs.Init(FVector2D::ZeroVector, Vertices.Num());
		Mesh->ClearAllMeshSections();
		Mesh->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
			TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);
		Mesh->SetMaterial(0, Material);
	};

	const float Radius = FMath::Max(0.4f, HeldButtonRadiusCm);

	// 圆盘
	TArray<FVector> DiscVertices;
	TArray<int32> DiscTriangles;
	AppendButtonDisc(DiscVertices, DiscTriangles, Radius, 40, 0.0f);
	CommitMesh(DestroyButtonDisc, DiscVertices, DiscTriangles, DestroyButtonMID);
	CommitMesh(LibraryButtonDisc, DiscVertices, DiscTriangles, LibraryButtonMID);
	CommitMesh(EditButtonDisc, DiscVertices, DiscTriangles, EditButtonMID);

	// 销毁图标：白色 X
	{
		TArray<FVector> Vertices;
		TArray<int32> Triangles;
		const float HalfLength = Radius * 0.50f;
		const float HalfWidth = Radius * 0.10f;
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, 0.0f), HalfLength, HalfWidth,
			PI * 0.25f, 0.03f);
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, 0.0f), HalfLength, HalfWidth,
			-PI * 0.25f, 0.03f);
		CommitMesh(DestroyButtonIcon, Vertices, Triangles, ButtonIconMID);
	}

	// 作品库图标：托盘 + 向下箭头
	{
		TArray<FVector> Vertices;
		TArray<int32> Triangles;
		const float BarHalfWidth = Radius * 0.08f;

		// 托盘底
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, -Radius * 0.45f),
			Radius * 0.55f, BarHalfWidth, 0.0f, 0.03f);
		// 托盘左右壁
		AppendButtonBar(Vertices, Triangles, FVector2D(-Radius * 0.55f, -Radius * 0.22f),
			Radius * 0.23f, BarHalfWidth, HALF_PI, 0.03f);
		AppendButtonBar(Vertices, Triangles, FVector2D(Radius * 0.55f, -Radius * 0.22f),
			Radius * 0.23f, BarHalfWidth, HALF_PI, 0.03f);

		// 箭头杆
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, Radius * 0.12f),
			Radius * 0.42f, Radius * 0.09f, HALF_PI, 0.03f);

		// 箭头头部（两条 45° 短斜线）
		const FVector2D ArrowTip(0.0f, -Radius * 0.30f);
		const float HeadHalfLength = Radius * 0.22f;
		const FVector2D HeadDirLeft(-0.7071f, 0.7071f);
		const FVector2D HeadDirRight(0.7071f, 0.7071f);
		AppendButtonBar(Vertices, Triangles, ArrowTip + HeadDirLeft * HeadHalfLength,
			HeadHalfLength, BarHalfWidth, PI * 0.75f, 0.03f);
		AppendButtonBar(Vertices, Triangles, ArrowTip + HeadDirRight * HeadHalfLength,
			HeadHalfLength, BarHalfWidth, PI * 0.25f, 0.03f);

		CommitMesh(LibraryButtonIcon, Vertices, Triangles, ButtonIconMID);
	}

	// 编辑图标：一支斜放的铅笔（笔杆 + 笔尖）
	{
		TArray<FVector> Vertices;
		TArray<int32> Triangles;
		const float BarHalfWidth = Radius * 0.10f;
		// 笔杆：从右上往左下斜放
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, Radius * 0.06f),
			Radius * 0.46f, BarHalfWidth, PI * 0.25f, 0.03f);
		// 笔尖：左下端一个小短条
		AppendButtonBar(Vertices, Triangles, FVector2D(-Radius * 0.34f, -Radius * 0.34f),
			Radius * 0.14f, BarHalfWidth * 0.85f, PI * 0.25f, 0.03f);
		CommitMesh(EditButtonPencilIcon, Vertices, Triangles, ButtonIconMID);
	}

	// 锁定图标：锁体 + 上方弧形锁梁（用三根短条拼）
	{
		TArray<FVector> Vertices;
		TArray<int32> Triangles;
		const float BarHalfWidth = Radius * 0.07f;
		// 锁体
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, -Radius * 0.10f),
			Radius * 0.24f, Radius * 0.19f, 0.0f, 0.03f);
		// 锁梁左右两根立柱
		AppendButtonBar(Vertices, Triangles, FVector2D(-Radius * 0.16f, Radius * 0.22f),
			Radius * 0.12f, BarHalfWidth, HALF_PI, 0.03f);
		AppendButtonBar(Vertices, Triangles, FVector2D(Radius * 0.16f, Radius * 0.22f),
			Radius * 0.12f, BarHalfWidth, HALF_PI, 0.03f);
		// 锁梁顶部
		AppendButtonBar(Vertices, Triangles, FVector2D(0.0f, Radius * 0.34f),
			Radius * 0.16f, BarHalfWidth, 0.0f, 0.03f);
		CommitMesh(EditButtonLockIcon, Vertices, Triangles, ButtonIconMID);
	}

	// ---- 摆位：纸下边缘正下方，编辑居中，销毁在观者右手边（局部 -Y），作品库在左手边（局部 +Y） ----
	const float HalfHeight = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;
	const float OffsetY = 2.0f * Radius + HeldButtonSpacingCm;
	const float CenterZ = -(HalfHeight + HeldButtonDropCm);
	const FVector EditCenter(HeldButtonSurfaceOffsetCm, 0.0f, CenterZ);
	const FVector DestroyCenter(HeldButtonSurfaceOffsetCm, -OffsetY, CenterZ);
	const FVector LibraryCenter(HeldButtonSurfaceOffsetCm, OffsetY, CenterZ);

	DestroyButtonDisc->SetRelativeLocation(DestroyCenter);
	DestroyButtonIcon->SetRelativeLocation(DestroyCenter);
	DestroyButtonRing->SetRelativeLocation(DestroyCenter);
	LibraryButtonDisc->SetRelativeLocation(LibraryCenter);
	LibraryButtonIcon->SetRelativeLocation(LibraryCenter);
	EditButtonDisc->SetRelativeLocation(EditCenter);
	EditButtonPencilIcon->SetRelativeLocation(EditCenter);
	EditButtonLockIcon->SetRelativeLocation(EditCenter);

	RefreshEditButtonVisual();
}

FVector ACalliMountActor::GetHeldButtonCenter(int32 ButtonIndex) const
{
	const float HalfHeight = FMath::Max(0.5f, static_cast<float>(Record.PaperSizeCm.Y)) * 0.5f;
	const float OffsetY = 2.0f * HeldButtonRadiusCm + HeldButtonSpacingCm;
	const float Sign = (ButtonIndex == 0) ? -1.0f : ((ButtonIndex == 1) ? 1.0f : 0.0f);
	const FVector LocalCenter(HeldButtonSurfaceOffsetCm, Sign * OffsetY,
		-(HalfHeight + HeldButtonDropCm));
	return GetActorTransform().TransformPosition(LocalCenter);
}

bool ACalliMountActor::GetRightIndexPoke(FVector& OutTip, FVector& OutJoint8) const
{
	TArray<FVector> JointPositions;
	TArray<FQuat> JointRotations;
	TArray<float> JointRadii;
	TArray<FVector> LinearVelocities;
	TArray<FVector> AngularVelocities;
	float TrackingScale = 1.0f;

	if (!UHandTrackingFunctionLibraryPICO::GetHandTrackingDataPICO(EControllerHand::Right,
		JointPositions, JointRotations, JointRadii, LinearVelocities, AngularVelocities, TrackingScale))
	{
		return false;
	}

	if (JointPositions.Num() <= 10)
	{
		return false;
	}

	OutTip = JointPositions[10];
	OutJoint8 = JointPositions[8];
	return true;
}

bool ACalliMountActor::HitTestHeldButton(int32 ButtonIndex, const FVector& FingerTip,
	float& OutDepthCm) const
{
	const FVector Center = GetHeldButtonCenter(ButtonIndex);
	const FVector Normal = GetActorForwardVector();
	const FVector Delta = FingerTip - Center;
	OutDepthCm = FVector::DotProduct(Delta, Normal);

	const float RadialSquared = FMath::Max(0.0f, Delta.SizeSquared() - OutDepthCm * OutDepthCm);
	const float MaxRadius = HeldButtonRadiusCm + ButtonHitMarginCm;
	return RadialSquared <= MaxRadius * MaxRadius;
}

void ACalliMountActor::SetHeldButtonsVisible(bool bVisible)
{
	if (bVisible != bHeldButtonsVisible)
	{
		bHeldButtonsVisible = bVisible;
		if (IsValid(DestroyButtonDisc)) { DestroyButtonDisc->SetVisibility(bVisible); }
		if (IsValid(DestroyButtonIcon)) { DestroyButtonIcon->SetVisibility(bVisible); }
		if (IsValid(LibraryButtonDisc)) { LibraryButtonDisc->SetVisibility(bVisible); }
		if (IsValid(LibraryButtonIcon)) { LibraryButtonIcon->SetVisibility(bVisible); }
		if (IsValid(EditButtonDisc)) { EditButtonDisc->SetVisibility(bVisible); }
		if (!bVisible)
		{
			if (IsValid(EditButtonPencilIcon)) { EditButtonPencilIcon->SetVisibility(false); }
			if (IsValid(EditButtonLockIcon)) { EditButtonLockIcon->SetVisibility(false); }
		}
	}

	if (!bVisible)
	{
		if (IsValid(DestroyButtonRing))
		{
			DestroyButtonRing->SetVisibility(false);
		}
		bButtonPressed[0] = false;
		bButtonPressed[1] = false;
		bButtonPressed[2] = false;

		if (DestroyConfirmRemaining > 0.0f)
		{
			DestroyConfirmRemaining = 0.0f;
			DestroyRingBuiltProgress = -1.0f;
			if (IsValid(DestroyButtonMID))
			{
				DestroyButtonMID->SetVectorParameterValue(TEXT("Color"), DestroyButtonColor);
			}
		}
	}
}

void ACalliMountActor::RefreshEditButtonVisual()
{
	if (!IsValid(EditButtonDisc))
	{
		return;
	}

	const bool bLocked = bPaperLocked && !bEditingEnabled;
	const FLinearColor DiscColor = bEditingEnabled
		? EditButtonActiveColor
		: (bLocked ? EditButtonLockedColor : EditButtonIdleColor);
	if (IsValid(EditButtonMID))
	{
		EditButtonMID->SetVectorParameterValue(TEXT("Color"), DiscColor);
	}

	// 未编辑且未锁定 -> 铅笔（点一下进入编辑）；编辑中 / 已锁定 -> 挂锁
	const bool bShowPencil = bHeldButtonsVisible && !bEditingEnabled && !bLocked;
	const bool bShowLock = bHeldButtonsVisible && (bEditingEnabled || bLocked);
	if (IsValid(EditButtonPencilIcon))
	{
		EditButtonPencilIcon->SetVisibility(bShowPencil);
	}
	if (IsValid(EditButtonLockIcon))
	{
		EditButtonLockIcon->SetVisibility(bShowLock);
	}
}

void ACalliMountActor::UpdateHeldButtons(float DeltaSeconds)
{
	if (bPendingRemoval)
	{
		SetHeldButtonsVisible(false);
		return;
	}

	if (State != ECalliMountState::Held || bCarryingInHand)
	{
		SetHeldButtonsVisible(false);
		return;
	}

	EnsureHeldButtonVisuals();
	SetHeldButtonsVisible(true);
	RefreshEditButtonVisual();

	// ---- 右手指尖戳按钮 ----
	FVector Tip;
	FVector Joint8;
	const bool bHasPoke = GetRightIndexPoke(Tip, Joint8);
	const FVector Normal = GetActorForwardVector();
	const bool bFingerTowardPaper = bHasPoke
		&& FVector::DotProduct((Tip - Joint8).GetSafeNormal(), -Normal) > 0.15f;

	for (int32 ButtonIndex = 0; ButtonIndex < 3; ++ButtonIndex)
	{
		float DepthCm = 0.0f;
		const bool bInDisc = bHasPoke && HitTestHeldButton(ButtonIndex, Tip, DepthCm);

		if (bButtonPressed[ButtonIndex])
		{
			// 退离 2cm 或移出圆盘 → 松开
			if (!bInDisc || FMath::Abs(DepthCm) >= ButtonReleaseDepthCm)
			{
				bButtonPressed[ButtonIndex] = false;
			}
		}
		else if (bInDisc && bFingerTowardPaper && FMath::Abs(DepthCm) <= ButtonPressDepthCm)
		{
			bButtonPressed[ButtonIndex] = true;
			HandleHeldButtonPressed(ButtonIndex);
		}
	}

	// ---- 整体销毁：二次确认倒计时 + 进度环 ----
	if (DestroyConfirmRemaining > 0.0f)
	{
		DestroyConfirmRemaining = FMath::Max(0.0f, DestroyConfirmRemaining - DeltaSeconds);
		const float Progress = 1.0f - DestroyConfirmRemaining / FMath::Max(0.1f, DestroyConfirmSeconds);
		BuildDestroyConfirmRing(Progress);

		if (IsValid(DestroyButtonMID) && IsValid(GetWorld()))
		{
			const float Blink = 0.5f + 0.5f * FMath::Sin(GetWorld()->GetTimeSeconds() * 12.0f);
			DestroyButtonMID->SetVectorParameterValue(TEXT("Color"),
				FMath::Lerp(DestroyButtonColor, DestroyRingColor, Blink));
		}

		if (DestroyConfirmRemaining <= 0.0f)
		{
			// 超时：取消二次确认，恢复原色
			DestroyRingBuiltProgress = -1.0f;
			if (IsValid(DestroyButtonRing))
			{
				DestroyButtonRing->SetVisibility(false);
			}
			if (IsValid(DestroyButtonMID))
			{
				DestroyButtonMID->SetVectorParameterValue(TEXT("Color"), DestroyButtonColor);
			}
		}
	}
}

void ACalliMountActor::BuildDestroyConfirmRing(float Progress)
{
	if (!IsValid(DestroyButtonRing))
	{
		return;
	}

	const float Clamped = FMath::Clamp(Progress, 0.0f, 1.0f);
	if (FMath::Abs(Clamped - DestroyRingBuiltProgress) < 0.01f && DestroyButtonRing->IsVisible())
	{
		return;
	}
	DestroyRingBuiltProgress = Clamped;

	const float RingRadiusCm = HeldButtonRadiusCm + 0.3f;
	const float RingThicknessCm = 0.16f;
	const int32 Segments = 64;
	const int32 ArcSegments = FMath::Max(1, FMath::RoundToInt(Segments * Clamped));
	constexpr float PlaneX = 0.02f;

	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	Vertices.Reserve((ArcSegments + 1) * 2);
	for (int32 i = 0; i <= ArcSegments; ++i)
	{
		const float Alpha = static_cast<float>(i) / ArcSegments;
		// 从正上方（12 点）顺时针扫过 Clamped 比例
		const float Angle = HALF_PI - 2.0f * PI * Clamped * Alpha;
		const float CosA = FMath::Cos(Angle);
		const float SinA = FMath::Sin(Angle);
		Vertices.Add(FVector(PlaneX, (RingRadiusCm - RingThicknessCm) * CosA, (RingRadiusCm - RingThicknessCm) * SinA));
		Vertices.Add(FVector(PlaneX, RingRadiusCm * CosA, RingRadiusCm * SinA));
	}

	for (int32 i = 0; i < ArcSegments; ++i)
	{
		const int32 Inner = i * 2;
		const int32 Outer = Inner + 1;
		const int32 InnerNext = Inner + 2;
		const int32 OuterNext = Inner + 3;
		Triangles.Append({ Inner, Outer, OuterNext });
		Triangles.Append({ Inner, OuterNext, InnerNext });
		Triangles.Append({ Inner, OuterNext, Outer });
		Triangles.Append({ Inner, InnerNext, OuterNext });
	}

	TArray<FVector> Normals;
	Normals.Init(FVector::ForwardVector, Vertices.Num());
	TArray<FVector2D> UVs;
	UVs.Init(FVector2D::ZeroVector, Vertices.Num());

	DestroyButtonRing->ClearAllMeshSections();
	DestroyButtonRing->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);
	if (IsValid(DestroyRingMID))
	{
		DestroyButtonRing->SetMaterial(0, DestroyRingMID);
	}
	DestroyButtonRing->SetVisibility(true);
}

void ACalliMountActor::HandleHeldButtonPressed(int32 ButtonIndex)
{
	// ---- 编辑 / 锁定：一个按钮两阶段 ----
	if (ButtonIndex == 2)
	{
		if (bEditingEnabled)
		{
			// 结束编辑 -> 锁定整张纸，之后才能拿起挂墙
			SetEditingEnabled(false);
			bPaperLocked = true;
		}
		else
		{
			// 进入编辑；如果之前已锁定，点一下会解锁并回到编辑
			bPaperLocked = false;
			SetEditingEnabled(true);
		}
		RefreshEditButtonVisual();
		return;
	}

	UCalliMountSubsystem* MountSubsystem = GetWorld()
		? GetWorld()->GetSubsystem<UCalliMountSubsystem>()
		: nullptr;

	// ---- 整体销毁：第一次按下进入二次确认，确认窗口内再按一次才真正销毁 ----
	if (ButtonIndex == 0)
	{
		if (DestroyConfirmRemaining <= 0.0f)
		{
			DestroyConfirmRemaining = FMath::Max(0.5f, DestroyConfirmSeconds);
			DestroyRingBuiltProgress = -1.0f;
			BuildDestroyConfirmRing(0.001f);
			return;
		}

		DestroyConfirmRemaining = 0.0f;
		bPendingRemoval = true;
		SetHeldButtonsVisible(false);

		if (IsValid(MountSubsystem))
		{
			MountSubsystem->RemovePaper(this);
		}
		else
		{
			Destroy();
		}
		return;
	}

	// ---- 放回作品库：归档记录后从场景移除 ----
	bPendingRemoval = true;
	SetHeldButtonsVisible(false);

	if (IsValid(MountSubsystem) && MountSubsystem->ArchivePaperToLibrary(this))
	{
		return;
	}

	// 归档失败（或没有子系统）：保留纸张，避免丢数据
	bPendingRemoval = false;
	UE_LOG(LogCalliMountActor, Warning, TEXT("[CalliMount] 放回作品库失败，纸张已保留"));
}

