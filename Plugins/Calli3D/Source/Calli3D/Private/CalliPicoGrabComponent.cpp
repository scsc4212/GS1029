// 书法 3D 化插件：基于 PICO 手部追踪的捏合抓取

#include "CalliPicoGrabComponent.h"

#include "CalliGlyphComponent.h"
#include "Components/BoxComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "PICO_HandTrackingFunctionLibrary.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliPicoGrab, Log, All);

UCalliPicoGrabComponent::UCalliPicoGrabComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
}

void UCalliPicoGrabComponent::BeginPlay()
{
	Super::BeginPlay();
	EnsurePicoHandTracking();
}

void UCalliPicoGrabComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	ForceReleaseAll();
	States.Reset();
	Super::EndPlay(EndPlayReason);
}

// ======================================================================
// 登记 / 查询
// ======================================================================

void UCalliPicoGrabComponent::RegisterGlyph(UCalliGlyphComponent* Glyph, UBoxComponent* Collider)
{
	if (!IsValid(Glyph))
	{
		return;
	}

	// 已存在则更新代理盒
	if (FGrabState* Existing = FindState(Glyph))
	{
		Existing->Collider = Collider;
		return;
	}

	FGrabState State;
	State.Glyph = Glyph;
	State.Collider = Collider;
	// 记住登记瞬间的原始缩放：双手缩放限幅以它为基准（原始 1 → 允许 1.0~1.5）
	State.BaseScale = Glyph->GetComponentScale();
	State.bGrabbed = false;
	States.Add(State);
}

void UCalliPicoGrabComponent::UnregisterGlyph(UCalliGlyphComponent* Glyph)
{
	if (!Glyph)
	{
		return;
	}
	ForceRelease(Glyph);
	States.RemoveAll([Glyph](const FGrabState& State)
	{
		return State.Glyph.Get() == Glyph;
	});
}

bool UCalliPicoGrabComponent::IsGrabbed(const UCalliGlyphComponent* Glyph) const
{
	const FGrabState* State = FindState(Glyph);
	return State && State->bGrabbed;
}

bool UCalliPicoGrabComponent::GetGrabbingHand(const UCalliGlyphComponent* Glyph, EControllerHand& OutHand) const
{
	const FGrabState* State = FindState(Glyph);
	if (!State || !State->bGrabbed)
	{
		return false;
	}
	OutHand = State->Hand;
	return true;
}

UBoxComponent* UCalliPicoGrabComponent::GetCollider(const UCalliGlyphComponent* Glyph) const
{
	const FGrabState* State = FindState(Glyph);
	return State ? State->Collider.Get() : nullptr;
}

void UCalliPicoGrabComponent::ForceRelease(UCalliGlyphComponent* Glyph)
{
	FGrabState* State = FindState(Glyph);
	if (!State)
	{
		return;
	}
	DetachFromHandAnchor(*State);
	State->bGrabbed = false;
	State->bTwoHanded = false;
}

void UCalliPicoGrabComponent::ForceReleaseAll()
{
	for (FGrabState& State : States)
	{
		DetachFromHandAnchor(State);
		State.bGrabbed = false;
		State.bTwoHanded = false;
	}
	LeftHand.bPinching = false;
	RightHand.bPinching = false;
}

void UCalliPicoGrabComponent::SetRotationLock(const UCalliGlyphComponent* Glyph, bool bLocked)
{
	FGrabState* State = FindState(Glyph);
	if (!State)
	{
		return;
	}
	State->bRotationLocked = bLocked;
	if (bLocked && IsValid(Glyph))
	{
		State->LockedRotation = Glyph->GetComponentRotation();
	}
}

bool UCalliPicoGrabComponent::IsRotationLocked(const UCalliGlyphComponent* Glyph) const
{
	const FGrabState* State = FindState(Glyph);
	return State && State->bRotationLocked;
}

UCalliPicoGrabComponent::FGrabState* UCalliPicoGrabComponent::FindState(const UCalliGlyphComponent* Glyph)
{
	return const_cast<FGrabState*>(
		static_cast<const UCalliPicoGrabComponent*>(this)->FindState(Glyph));
}

const UCalliPicoGrabComponent::FGrabState* UCalliPicoGrabComponent::FindState(const UCalliGlyphComponent* Glyph) const
{
	if (!Glyph)
	{
		return nullptr;
	}
	for (const FGrabState& State : States)
	{
		if (State.Glyph.Get() == Glyph)
		{
			return &State;
		}
	}
	return nullptr;
}

UCalliPicoGrabComponent::FHandRuntime& UCalliPicoGrabComponent::GetHandRuntime(EControllerHand Hand)
{
	return (Hand == EControllerHand::Left) ? LeftHand : RightHand;
}

const UCalliPicoGrabComponent::FHandRuntime& UCalliPicoGrabComponent::GetHandRuntime(EControllerHand Hand) const
{
	return (Hand == EControllerHand::Left) ? LeftHand : RightHand;
}

FVector UCalliPicoGrabComponent::GetPinchPoint(const FHandRuntime& Runtime)
{
	return (Runtime.ThumbTip + Runtime.IndexTip) * 0.5f;
}

USceneComponent* UCalliPicoGrabComponent::GetOrCreateHandAnchor(EControllerHand Hand)
{
	AActor* Owner = GetOwner();
	USceneComponent* Root = Owner ? Owner->GetRootComponent() : nullptr;
	if (!IsValid(Root))
	{
		// Owner 没有根组件就没地方挂锚点：调用方会退回「直接写字块」的旧行为
		return nullptr;
	}

	TObjectPtr<USceneComponent>& Slot =
		(Hand == EControllerHand::Left) ? HandAnchorLeft : HandAnchorRight;
	if (!IsValid(Slot))
	{
		Slot = NewObject<USceneComponent>(Owner,
			*FString::Printf(TEXT("CalliHandAnchor_%s"),
				Hand == EControllerHand::Left ? TEXT("Left") : TEXT("Right")));
		Slot->SetupAttachment(Root);
		Slot->SetMobility(EComponentMobility::Movable);
		Slot->RegisterComponent();
		// 立即脱离 Owner 层级、游离到世界空间（KeepWorld）：
		// Owner 是 ACalliScanActor，其位姿每帧跟随纸面解算结果移动；锚点若挂在它下面，
		// 抓着字块时纸面一跳、字块就被连带拽跳。游离后锚点位置完全由手部关节数据决定，
		// Owner 销毁时组件仍随 Outer 一起回收，不会泄漏。
		Slot->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
	}
	return Slot;
}

void UCalliPicoGrabComponent::ApplyGrabbedTransform(FGrabState& State, const FTransform& DesiredWorld)
{
	// 优先写手部锚点：字块作为锚点的子组件由 Attach 语义同步更新，每帧只写锚点一次。
	// 平移直接用当帧捏合点（不平滑），旋转是否平滑由调用方决定；
	// 拿不到锚点时退回旧行为：直接把世界位姿写给字块。
	if (USceneComponent* Anchor = State.HandAnchor.Get())
	{
		Anchor->SetWorldLocationAndRotation(DesiredWorld.GetLocation(), DesiredWorld.Rotator());
		// 缩放只写到字块自己，不写锚点：锚点是同一只手抓着的所有字块共用的，
		// 写锚点 scale 会把这只手上的其它字块一起缩放（双手缩放的连带误伤来源）。
		if (UCalliGlyphComponent* Glyph = State.Glyph.Get())
		{
			const FVector DesiredScale = DesiredWorld.GetScale3D();
			if (!Glyph->GetComponentScale().Equals(DesiredScale, 0.001f))
			{
				Glyph->SetWorldScale3D(DesiredScale);
			}
		}
	}
	else if (UCalliGlyphComponent* Glyph = State.Glyph.Get())
	{
		Glyph->SetWorldLocationAndRotation(DesiredWorld.GetLocation(), DesiredWorld.Rotator());
		Glyph->SetWorldScale3D(DesiredWorld.GetScale3D());
	}
}

void UCalliPicoGrabComponent::DetachFromHandAnchor(FGrabState& State)
{
	UCalliGlyphComponent* Glyph = State.Glyph.Get();
	USceneComponent* Anchor = State.HandAnchor.Get();
	if (IsValid(Glyph) && IsValid(Anchor) && Glyph->GetAttachParent() == Anchor)
	{
		// KeepWorld 挂回抓取前的父组件（一般是纸面锚点）；拿不到就退成普通世界组件
		if (USceneComponent* Original = State.OriginalAttachParent.Get())
		{
			Glyph->AttachToComponent(Original, FAttachmentTransformRules::KeepWorldTransform);
		}
		else
		{
			Glyph->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
		}
	}
	State.HandAnchor = nullptr;
	State.OriginalAttachParent = nullptr;
}

// ======================================================================
// PICO 手部追踪
// ======================================================================

void UCalliPicoGrabComponent::EnsurePicoHandTracking()
{
	if (UHandTrackingFunctionLibraryPICO::IsHandTrackingRunningPICO())
	{
		return;
	}
	UHandTrackingFunctionLibraryPICO::StartHandTrackingPICO();
}

bool UCalliPicoGrabComponent::UpdatePicoHandTracking()
{
	return UHandTrackingFunctionLibraryPICO::UpdateHandTrackingDataPICO();
}

bool UCalliPicoGrabComponent::GetHandData(EControllerHand Hand, TArray<FVector>& OutPositions,
	TArray<FQuat>& OutRotations)
{
	TArray<float> Radii;
	TArray<FVector> LinearVelocity;
	TArray<FVector> AngularVelocity;
	float Scale = 1.0f;
	if (!UHandTrackingFunctionLibraryPICO::GetHandTrackingDataPICO(
		Hand, OutPositions, OutRotations, Radii, LinearVelocity, AngularVelocity, Scale))
	{
		return false;
	}
	return OutPositions.Num() > IndexTipJoint;
}

bool UCalliPicoGrabComponent::GetHandPositions(EControllerHand Hand, TArray<FVector>& OutPositions)
{
	TArray<FQuat> Rotations;
	return GetHandData(Hand, OutPositions, Rotations);
}

bool UCalliPicoGrabComponent::GetHandTips(EControllerHand Hand, FVector& OutThumbTip, FVector& OutIndexTip)
{
	TArray<FVector> Positions;
	if (!GetHandPositions(Hand, Positions))
	{
		return false;
	}
	OutThumbTip = Positions[ThumbTipJoint];
	OutIndexTip = Positions[IndexTipJoint];
	return true;
}

bool UCalliPicoGrabComponent::GetHandPalm(EControllerHand Hand, FVector& OutPalm)
{
	TArray<FVector> Positions;
	if (!GetHandPositions(Hand, Positions))
	{
		return false;
	}
	OutPalm = Positions[PalmJoint];
	return true;
}

void UCalliPicoGrabComponent::StartTrackingIfNeeded(float DeltaSeconds)
{
	if (bHandTrackingStarted)
	{
		return;
	}

	RetryTrackingSeconds -= DeltaSeconds;
	if (RetryTrackingSeconds > 0.0f)
	{
		return;
	}
	RetryTrackingSeconds = 1.0f;

	if (UHandTrackingFunctionLibraryPICO::IsHandTrackingRunningPICO())
	{
		bHandTrackingStarted = true;
		return;
	}
	if (UHandTrackingFunctionLibraryPICO::StartHandTrackingPICO())
	{
		bHandTrackingStarted = true;
		UE_LOG(LogCalliPicoGrab, Log, TEXT("[CalliPicoGrab] 手部追踪已启动"));
	}
	else if (!bWarnedTracking)
	{
		bWarnedTracking = true;
		UE_LOG(LogCalliPicoGrab, Warning,
			TEXT("[CalliPicoGrab] 手部追踪启动失败：检查 PICO 设备手部追踪开关 / OpenXR Hand Tracking 插件"));
	}
}

// ======================================================================
// 每帧：捏合 → 抓取 → 跟手 → 释放
// ======================================================================

void UCalliPicoGrabComponent::TickComponent(float DeltaTime, ELevelTick TickType,
	FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	StartTrackingIfNeeded(DeltaTime);

	bool bUpdated = false;
	if (bHandTrackingStarted)
	{
		bUpdated = UpdatePicoHandTracking();
	}
	if (!bUpdated)
	{
		// 没有数据：两只手都松开
		ReleaseHand(EControllerHand::Left);
		ReleaseHand(EControllerHand::Right);
		LeftHand.bHasData = false;
		RightHand.bHasData = false;
		return;
	}

	TArray<FVector> LeftPositions;
	TArray<FVector> RightPositions;
	TArray<FQuat> LeftRotations;
	TArray<FQuat> RightRotations;
	const bool bLeftValid = GetHandData(EControllerHand::Left, LeftPositions, LeftRotations);
	const bool bRightValid = GetHandData(EControllerHand::Right, RightPositions, RightRotations);

	UpdateHandState(EControllerHand::Left, bLeftValid, LeftPositions, LeftRotations);
	UpdateHandState(EControllerHand::Right, bRightValid, RightPositions, RightRotations);

	// 手部数据更新给两只手之后，再统一推进抓取状态：
	// 这样「第二只手加入/离开」能在同一帧里处理，双手缩放不会慢一帧。
	for (FGrabState& State : States)
	{
		TickGrabState(State, DeltaTime);
	}
}

void UCalliPicoGrabComponent::UpdateHandState(EControllerHand Hand, bool bDataValid,
	const TArray<FVector>& Positions, const TArray<FQuat>& Rotations)
{
	FHandRuntime& Runtime = GetHandRuntime(Hand);

	if (!bDataValid || Positions.Num() <= IndexTipJoint)
	{
		Runtime.bHasData = false;
		Runtime.bPinching = false;
		Runtime.bHasRotation = false;

		// 数据丢失等同于松手：主手丢失就释放；副手丢失就退出双手模式（字块仍由主手握持）
		for (FGrabState& State : States)
		{
			if (!State.bGrabbed)
			{
				continue;
			}
			if (State.Hand == Hand)
			{
				// 主手数据丢失：从手部锚点挂回原父组件再清状态
				DetachFromHandAnchor(State);
				State.bGrabbed = false;
				State.bTwoHanded = false;
			}
			else if (State.bTwoHanded && State.SecondHand == Hand)
			{
				State.bTwoHanded = false;
			}
		}
		return;
	}

	Runtime.bHasData = true;
	Runtime.ThumbTip = Positions[ThumbTipJoint];
	Runtime.IndexTip = Positions[IndexTipJoint];

	// 掌心旋转：PICO 插件返回的已经是 UE 世界空间旋转（含 tracking→world），可直接用。
	// 拿不到旋转时退化成「只跟平移」，不能让字块停在上一帧的旋转上乱转。
	if (Rotations.IsValidIndex(PalmJoint))
	{
		Runtime.PalmRotation = Rotations[PalmJoint].GetNormalized();
		Runtime.bHasRotation = true;
	}
	else
	{
		Runtime.bHasRotation = false;
		if (!bWarnedNoRotation)
		{
			bWarnedNoRotation = true;
			UE_LOG(LogCalliPicoGrab, Warning,
				TEXT("[CalliPicoGrab] 手部关节旋转缺失（Rotations.Num=%d），旋转跟随降级为只跟平移"),
				Rotations.Num());
		}
	}

	const float TipDistance = FVector::Dist(Runtime.ThumbTip, Runtime.IndexTip);

	// 捏合滞回：按下用 PinchStartDistanceCm，松开用 PinchReleaseDistanceCm
	if (Runtime.bPinching)
	{
		if (TipDistance > PinchReleaseDistanceCm)
		{
			Runtime.bPinching = false;
		}
	}
	else if (TipDistance < PinchStartDistanceCm)
	{
		Runtime.bPinching = true;
	}
}

void UCalliPicoGrabComponent::AnchorToHand(FGrabState& State, EControllerHand Hand)
{
	UCalliGlyphComponent* Glyph = State.Glyph.Get();
	if (!IsValid(Glyph))
	{
		return;
	}

	const FHandRuntime& Runtime = GetHandRuntime(Hand);
	// 跟随点 = 食指尖：字块保持「抓取瞬间相对食指尖的偏移」1:1 跟随。
	// 旧版用拇+食中点当跟随点，偏移大、掌心旋转增量会把字块甩来甩去（真机反馈不跟手）
	const FVector FollowPoint = Runtime.IndexTip;

	State.Hand = Hand;
	State.GrabOffset = Glyph->GetComponentLocation() - FollowPoint;

	// 旋转基准取「抓取瞬间」：之后只应用手部旋转的增量，和 PICO 关节坐标系的基准朝向无关
	State.GrabStartGlyphRotation = Glyph->GetComponentQuat();
	State.GrabStartHandRotation = Runtime.bHasRotation ? Runtime.PalmRotation : FQuat::Identity;
	State.SmoothedHandRotation = State.GrabStartHandRotation;
	State.DebugLogAccumSeconds = 0.0f;

	// 真正的 Attach：字块挂到这只手的手部锚点上，锚点每帧写最新关节数据，字块随之更新。
	// （拿不到锚点就保持现状，由 ApplyGrabbedTransform 退回直接写字块。）
	if (USceneComponent* Anchor = GetOrCreateHandAnchor(Hand))
	{
		if (Glyph->GetAttachParent() != Anchor)
		{
			// 首次抓取/换手接棒时字块可能还挂在纸面锚点或另一只手的锚点上：
			// 先 KeepWorld 摘下，锚点摆到字块当前世界位姿后再挂接，
			// 挂接后相对变换为恒等，之后每帧只写锚点，字块 1:1 跟随。
			Glyph->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
			Anchor->SetWorldLocationAndRotation(
				Glyph->GetComponentLocation(), Glyph->GetComponentQuat().Rotator());
			// 锚点缩放始终留 1：字块 KeepWorld 挂上去后自带世界缩放，
			// 锚点再改 scale 会连带这只手上的其它字块（双手缩放只允许改被操作的那个字块）。
			Glyph->AttachToComponent(Anchor, FAttachmentTransformRules::KeepWorldTransform);
		}
		State.HandAnchor = Anchor;
	}

	// 未锁定时也记一份当前朝向（沿用旧行为，供调试/降级路径使用）；
	// 已锁定时 LockedRotation 是「锁定那一刻」的朝向，这里不能覆盖，否则比对朝向会被抓取打断。
	if (!State.bRotationLocked)
	{
		State.LockedRotation = Glyph->GetComponentRotation();
	}
}

void UCalliPicoGrabComponent::TickGrabState(FGrabState& State, float DeltaSeconds)
{
	UCalliGlyphComponent* Glyph = State.Glyph.Get();
	UBoxComponent* Collider = State.Collider.Get();
	if (!IsValid(Glyph) || !IsValid(Collider))
	{
		// 字块/代理盒已失效，没法也没必要再摘挂接；直接清状态
		State.HandAnchor = nullptr;
		State.OriginalAttachParent = nullptr;
		State.bGrabbed = false;
		State.bTwoHanded = false;
		return;
	}

	// 还没抓住：找一只正在捏合、且捏合点落在代理盒里的手，选离盒中心最近的
	if (!State.bGrabbed)
	{
		EControllerHand BestHand = EControllerHand::Left;
		bool bFound = false;
		float BestDistance = TNumericLimits<float>::Max();
		for (EControllerHand Hand : { EControllerHand::Left, EControllerHand::Right })
		{
			const FHandRuntime& Runtime = GetHandRuntime(Hand);
			if (!Runtime.bHasData || !Runtime.bPinching)
			{
				continue;
			}
			const FVector PinchPoint = GetPinchPoint(Runtime);
			if (!IsPointInsideCollider(Collider, PinchPoint, GrabColliderPaddingCm))
			{
				continue;
			}
			const float Distance = FVector::Dist(PinchPoint, Collider->GetComponentLocation());
			if (Distance < BestDistance)
			{
				BestDistance = Distance;
				BestHand = Hand;
				bFound = true;
			}
		}

		if (bFound)
		{
			State.bGrabbed = true;
			State.bTwoHanded = false;
			// 抓取瞬间记住原挂接父组件（纸面锚点/ScanActor 根），松手时 KeepWorld 挂回去；
			// 只在「从未抓住 → 抓住」这一次记录，换手接棒/退出双手的重复锚定不能覆盖它。
			State.OriginalAttachParent = Glyph->GetAttachParent();
			AnchorToHand(State, BestHand);

			if (bLogGrabDebug)
			{
				const FVector PinchPoint = GetPinchPoint(GetHandRuntime(BestHand));
				UE_LOG(LogCalliPicoGrab, Log,
					TEXT("[CalliPicoGrab] 抓起字块：手=%s 捏合点=(%.1f, %.1f, %.1f) 手部旋转=%s"),
					BestHand == EControllerHand::Left ? TEXT("左") : TEXT("右"),
					PinchPoint.X, PinchPoint.Y, PinchPoint.Z,
					GetHandRuntime(BestHand).bHasRotation ? TEXT("可用") : TEXT("缺失（只跟平移）"));
			}
		}
		return;
	}

	const FHandRuntime& Primary = GetHandRuntime(State.Hand);
	const bool bPrimaryPinch = Primary.bHasData && Primary.bPinching;
	const EControllerHand OtherHand = (State.Hand == EControllerHand::Left)
		? EControllerHand::Right : EControllerHand::Left;
	const FHandRuntime& Other = GetHandRuntime(OtherHand);
	const bool bOtherPinch = Other.bHasData && Other.bPinching;

	// 主手松开：若副手还在捏合，交棒给副手继续单手握持（缩放保持）
	if (!bPrimaryPinch)
	{
		if (State.bTwoHanded && bOtherPinch)
		{
			State.bTwoHanded = false;
			AnchorToHand(State, OtherHand);
			return;
		}
		if (bLogGrabDebug)
		{
			UE_LOG(LogCalliPicoGrab, Log, TEXT("[CalliPicoGrab] 松手：手=%s（字块保持当前世界位姿）"),
				State.Hand == EControllerHand::Left ? TEXT("左") : TEXT("右"));
		}
		// 松手 = 从手部锚点 KeepWorld 挂回原父组件（纸面锚点），再清抓取状态
		DetachFromHandAnchor(State);
		State.bGrabbed = false;
		State.bTwoHanded = false;
		return;
	}

	// 第二只手也捏在字块上 → 进入双手缩放。
	// 三个条件缺一不可：
	//  1) 副手不能已经在抓别的字块：两手各抓一个字再靠近时，副手捏合点天然会落进
	//     对方字块的代理盒（字块就是贴着食指尖跟手的），只按几何判定会被误判成双手缩放；
	//  2) 捏合点落在代理盒内（拾取灵敏度，含外扩）；
	//  3) 还要真的贴着这个字块本体（1.2 倍字块包围盒），代理盒被放大后的盒角不算。
	if (!State.bTwoHanded)
	{
		if (bOtherPinch
			&& !IsHandHoldingOtherGlyph(OtherHand, Glyph)
			&& IsPointInsideCollider(Collider, GetPinchPoint(Other), GrabColliderPaddingCm)
			&& IsPointNearGlyphBody(Glyph, GetPinchPoint(Other)))
		{
			State.bTwoHanded = true;
			State.SecondHand = OtherHand;
			State.TwoHandStartDistanceCm = FMath::Max(1.0f,
				FVector::Dist(GetPinchPoint(Primary), GetPinchPoint(Other)));
			State.TwoHandStartScale = Glyph->GetComponentScale();
			State.TwoHandMidOffset = Glyph->GetComponentLocation()
				- (GetPinchPoint(Primary) + GetPinchPoint(Other)) * 0.5f;
			if (bLogGrabDebug)
			{
				UE_LOG(LogCalliPicoGrab, Log, TEXT("[CalliPicoGrab] 进入双手缩放：初始间距 %.1fcm"),
					State.TwoHandStartDistanceCm);
			}
		}
	}
	else if (!bOtherPinch)
	{
		// 副手松开：退回单手握持，缩放保持；旋转基准重新锚定，避免位姿跳变
		State.bTwoHanded = false;
		AnchorToHand(State, State.Hand);
	}

	if (State.bTwoHanded)
	{
		const FVector PinchA = GetPinchPoint(Primary);
		const FVector PinchB = GetPinchPoint(Other);
		const float DistanceCm = FVector::Dist(PinchA, PinchB);

		// 缩放做「绝对限幅」：以登记时的原始尺寸（BaseScale，通常为 1）为基准，
		// 限制在 [原始 × MinScaleRatio, 原始 × MaxScaleRatio]（当前 1.0~1.5，只放大不缩小）。
		// 不能只 clamp 比例：上一轮缩到 1.4 后松手，下次抓取的「初始比例 1.0」=1.4 原始尺寸，
		// 若只限比例会一路放大到 2.1，突破 1.5 上限。
		FVector DesiredScale = State.TwoHandStartScale
			* FMath::Clamp(DistanceCm / State.TwoHandStartDistanceCm, 0.0f, 10.0f);
		const FVector ScaleMin = State.BaseScale * MinScaleRatio;
		const FVector ScaleMax = State.BaseScale * MaxScaleRatio;
		DesiredScale = FVector(
			FMath::Clamp(DesiredScale.X, ScaleMin.X, ScaleMax.X),
			FMath::Clamp(DesiredScale.Y, ScaleMin.Y, ScaleMax.Y),
			FMath::Clamp(DesiredScale.Z, ScaleMin.Z, ScaleMax.Z));
		const float Ratio = State.TwoHandStartScale.X > KINDA_SMALL_NUMBER
			? DesiredScale.X / State.TwoHandStartScale.X : 1.0f;
		const FVector Mid = (PinchA + PinchB) * 0.5f;

		// 均匀缩放：以双手中点为锚，字块位置随比例外扩。
		// 双手模式下朝向冻结（两只手的旋转会互相打架），保持进入时的朝向不追加增量。
		// 位姿/缩放统一写到手部锚点（字块 Attach 在锚点上，由 Attach 语义同步）。
		const FQuat KeepRotation = State.bRotationLocked
			? FQuat(State.LockedRotation)
			: Glyph->GetComponentQuat();
		ApplyGrabbedTransform(State, FTransform(KeepRotation,
			Mid + State.TwoHandMidOffset * Ratio, DesiredScale));
		return;
	}

	// ---- 单手握持：Attach 到食指尖（平移 + 旋转都跟手） ----
	const FVector FollowPoint = Primary.IndexTip;
	const bool bCanRotate = bFollowHandRotation && Primary.bHasRotation && !State.bRotationLocked;

	if (!bCanRotate)
	{
		// 只跟平移：关了旋转跟随 / 手部旋转数据缺失 / 朝向被锁定。
		// 平移直接用当帧食指尖（不平滑），朝向保持当前值不追加增量。
		const FQuat KeepRotation = State.bRotationLocked
			? FQuat(State.LockedRotation)
			: Glyph->GetComponentQuat();
		ApplyGrabbedTransform(State, FTransform(KeepRotation,
			FollowPoint + State.GrabOffset, Glyph->GetComponentScale()));
		return;
	}

	// 先把掌心旋转平滑掉抖动，再算「相对抓取瞬间」的增量：
	// 手转多少，字块就绕食指尖转多少，与 PICO 关节坐标系的基准朝向无关。
	const float Smoothing = FMath::Max(0.0f, GrabRotationSmoothingSeconds);
	const float Alpha = Smoothing <= KINDA_SMALL_NUMBER
		? 1.0f
		: 1.0f - FMath::Exp(-DeltaSeconds / Smoothing);
	State.SmoothedHandRotation = FQuat::Slerp(State.SmoothedHandRotation, Primary.PalmRotation,
		FMath::Clamp(Alpha, 0.0f, 1.0f)).GetNormalized();
	const FQuat HandDelta = (State.SmoothedHandRotation * State.GrabStartHandRotation.Inverse())
		.GetNormalized();

	const FVector NewLocation = FollowPoint + HandDelta.RotateVector(State.GrabOffset);
	const FQuat NewRotation = (HandDelta * State.GrabStartGlyphRotation).GetNormalized();
	// 平移直接用当帧食指尖（不平滑）：PICO 关节抖动主要体现在旋转，平滑只留在旋转上；
	// 位姿写到手部锚点，字块 Attach 在锚点上 1:1 跟随（缩放保持抓取/双手缩放后的值）。
	ApplyGrabbedTransform(State, FTransform(NewRotation, NewLocation, Glyph->GetComponentScale()));

	// 调试：每秒打印一次「手部旋转增量」，用来确认旋转确实被读到并作用到字块上
	if (bLogGrabDebug)
	{
		State.DebugLogAccumSeconds += DeltaSeconds;
		if (State.DebugLogAccumSeconds >= 1.0f)
		{
			State.DebugLogAccumSeconds = 0.0f;
			UE_LOG(LogCalliPicoGrab, Log,
				TEXT("[CalliPicoGrab] 抓取跟随：手=%s 手部旋转增量 %.1f° 食指尖=(%.1f, %.1f, %.1f) 字块=(%.1f, %.1f, %.1f)"),
				State.Hand == EControllerHand::Left ? TEXT("左") : TEXT("右"),
				FMath::RadiansToDegrees(HandDelta.GetAngle()),
				FollowPoint.X, FollowPoint.Y, FollowPoint.Z,
				NewLocation.X, NewLocation.Y, NewLocation.Z);
		}
	}
}

void UCalliPicoGrabComponent::ReleaseHand(EControllerHand Hand)
{
	for (FGrabState& State : States)
	{
		if (!State.bGrabbed)
		{
			continue;
		}
		if (State.Hand == Hand)
		{
			DetachFromHandAnchor(State);
			State.bGrabbed = false;
			State.bTwoHanded = false;
		}
		else if (State.bTwoHanded && State.SecondHand == Hand)
		{
			State.bTwoHanded = false;
		}
	}
	GetHandRuntime(Hand).bPinching = false;
}

bool UCalliPicoGrabComponent::IsPointInsideCollider(const UBoxComponent* Collider,
	const FVector& WorldPoint, float PaddingCm)
{
	if (!IsValid(Collider))
	{
		return false;
	}
	const FTransform& BoxTransform = Collider->GetComponentTransform();
	const FVector LocalPoint = BoxTransform.InverseTransformPosition(WorldPoint);
	// PaddingCm：判定盒外扩（拾取灵敏度），只影响「点是否算在盒内」的判断
	const FVector Extent = Collider->GetUnscaledBoxExtent()
		+ FVector(FMath::Max(0.0f, PaddingCm));
	return FMath::Abs(LocalPoint.X) <= Extent.X
		&& FMath::Abs(LocalPoint.Y) <= Extent.Y
		&& FMath::Abs(LocalPoint.Z) <= Extent.Z;
}

bool UCalliPicoGrabComponent::IsHandHoldingOtherGlyph(EControllerHand Hand,
	const UCalliGlyphComponent* ExceptGlyph) const
{
	for (const FGrabState& State : States)
	{
		if (!State.bGrabbed || State.Hand != Hand)
		{
			continue;
		}
		const UCalliGlyphComponent* HeldGlyph = State.Glyph.Get();
		if (HeldGlyph && HeldGlyph != ExceptGlyph)
		{
			return true;
		}
	}
	return false;
}

bool UCalliPicoGrabComponent::IsPointNearGlyphBody(const UCalliGlyphComponent* Glyph,
	const FVector& WorldPoint)
{
	if (!IsValid(Glyph))
	{
		return false;
	}

	// 字块本体 = 组件世界包围盒（含当前缩放与朝向），各轴放宽到 1.2 倍；
	// 最薄方向（笔画厚度通常不足 1cm）另外留 1.2cm 余量，否则捏合点稍微离开表面就会被判成「不在字块上」。
	const FBoxSphereBounds Body = Glyph->Bounds;
	const FVector Limit(
		FMath::Max(Body.BoxExtent.X * 1.2f, 1.2f),
		FMath::Max(Body.BoxExtent.Y * 1.2f, 1.2f),
		FMath::Max(Body.BoxExtent.Z * 1.2f, 1.2f));
	const FVector Delta = (WorldPoint - Body.Origin).GetAbs();
	return Delta.X <= Limit.X && Delta.Y <= Limit.Y && Delta.Z <= Limit.Z;
}
