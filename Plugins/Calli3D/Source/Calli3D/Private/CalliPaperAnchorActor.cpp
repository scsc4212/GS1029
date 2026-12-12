// 书法 3D 化插件：纸面空间锚点 Actor 实现

#include "CalliPaperAnchorActor.h"

#include "Components/SceneComponent.h"
#include "Engine/EngineTypes.h"
#include "Engine/World.h"
#include "TimerManager.h"
#include "PICO_AnchorComponent.h"
#include "PICO_MRAsyncActions.h"
#include "CalliGlyphComponent.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliPaperAnchor, Log, All);

bool ACalliPaperAnchorActor::bServiceLaunchAttempted = false;

ACalliPaperAnchorActor::ACalliPaperAnchorActor()
{
	// 本 Actor 自己不需要 Tick：位姿修正由 UAnchorComponentPICO 的 Tick 完成
	PrimaryActorTick.bCanEverTick = false;

	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("PaperAnchorRoot"));
	SetRootComponent(Root);
}

void ACalliPaperAnchorActor::BeginPlay()
{
	Super::BeginPlay();

	// 每秒查一次空闲：字迹挂载数是弱引用统计，天然覆盖所有销毁路径
	//（候选销毁 / 跨轮清理 / 手动移除 / 字块随扫描 Actor 销毁）
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().SetTimer(
			IdleCheckTimerHandle, this, &ACalliPaperAnchorActor::CheckIdleDestroy, 1.0f, true);
	}
}

void ACalliPaperAnchorActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(IdleCheckTimerHandle);
	}

	if (AnchorComponent && AnchorComponent->IsAnchorValid())
	{
		// UAnchorComponentPICO::EndPlay 会调 DestroyAnchorByHandle 清理运行时锚点实体，
		// 这里销毁 Actor 即完成全部清理，只留一条日志
		UE_LOG(LogCalliPaperAnchor, Log,
			TEXT("[CalliPaperAnchor] 锚点 Actor 销毁，运行时锚点实体随之清理：%s"), *GetName());
	}

	Super::EndPlay(EndPlayReason);
}

void ACalliPaperAnchorActor::LaunchAnchorServiceOnce()
{
	if (bServiceLaunchAttempted)
	{
		return;
	}
	bServiceLaunchAttempted = true;

	LaunchAction = ULaunchSpatialAnchorServicePICO_AsyncAction::LaunchSpatialAnchorServicePICO_Async();
	if (!LaunchAction)
	{
		bServiceLaunchAttempted = false;
		UE_LOG(LogCalliPaperAnchor, Warning,
			TEXT("[CalliPaperAnchor] 启动空间锚点服务失败：异步动作创建失败"));
		return;
	}

	LaunchAction->OnSuccess.AddDynamic(this, &ACalliPaperAnchorActor::HandleLaunchResult);
	LaunchAction->OnFailure.AddDynamic(this, &ACalliPaperAnchorActor::HandleLaunchResult);
	LaunchAction->Activate();
}

void ACalliPaperAnchorActor::HandleLaunchResult(EResultPICO Result)
{
	if (Result == EResultPICO::XR_Success)
	{
		UE_LOG(LogCalliPaperAnchor, Log, TEXT("[CalliPaperAnchor] 空间锚点服务已启动"));
	}
	else
	{
		// 复位标志：下一张纸再试一次（服务不可用时所有锚点都会退化为无修正的普通 Actor）
		bServiceLaunchAttempted = false;
		UE_LOG(LogCalliPaperAnchor, Warning,
			TEXT("[CalliPaperAnchor] 空间锚点服务启动失败（Result=%d），后续纸面锚点将退化为无修正的普通 Actor"),
			int32(Result));
	}
	LaunchAction = nullptr;
}

void ACalliPaperAnchorActor::InitializeAt(float InIdleDestroyDelaySeconds)
{
	IdleDestroyDelaySeconds = FMath::Max(5.0f, InIdleDestroyDelaySeconds);
	if (UWorld* World = GetWorld())
	{
		CreationTimeSeconds = World->GetTimeSeconds();
		LastGlyphActivitySeconds = CreationTimeSeconds;
	}

	LaunchAnchorServiceOnce();
	CreateAnchor();
}

void ACalliPaperAnchorActor::CreateAnchor()
{
	if (bCreatePending || (AnchorComponent && AnchorComponent->IsAnchorValid()))
	{
		return;
	}

	bCreatePending = true;
	CreateAction = UCreateSpatialAnchorPICO_AsyncAction::CreateSpatialAnchorPICO_Async(this, GetActorTransform());
	if (!CreateAction)
	{
		bCreatePending = false;
		UE_LOG(LogCalliPaperAnchor, Warning,
			TEXT("[CalliPaperAnchor] 创建锚点的异步动作创建失败，降级为无修正的普通锚点 Actor：%s"), *GetName());
		return;
	}

	CreateAction->OnSuccess.AddDynamic(this, &ACalliPaperAnchorActor::HandleCreateSuccess);
	CreateAction->OnFailure.AddDynamic(this, &ACalliPaperAnchorActor::HandleCreateFailure);
	CreateAction->Activate();
}

void ACalliPaperAnchorActor::HandleCreateSuccess(EResultPICO Result, const UAnchorComponentPICO* InAnchorComponent)
{
	bCreatePending = false;
	CreateAction = nullptr;

	// PICO 创建动作成功时已自动在本 Actor 上挂了 UAnchorComponentPICO 并写入锚点句柄
	//（见 PICO_MRAsyncActions.cpp 的 HandleCreateSpatialAnchorComplete），这里缓存引用即可；
	// 之后它每个 Tick 把本 Actor 对齐到锚点修正位姿
	AnchorComponent = FindComponentByClass<UAnchorComponentPICO>();
	UE_LOG(LogCalliPaperAnchor, Log,
		TEXT("[CalliPaperAnchor] 纸面锚点已生效：%s（有效=%s）"), *GetName(),
		(AnchorComponent && AnchorComponent->IsAnchorValid()) ? TEXT("是") : TEXT("否"));
}

void ACalliPaperAnchorActor::HandleCreateFailure(EResultPICO Result)
{
	bCreatePending = false;
	CreateAction = nullptr;
	UE_LOG(LogCalliPaperAnchor, Warning,
		TEXT("[CalliPaperAnchor] 纸面锚点创建失败（Result=%d），降级为无修正的普通锚点 Actor：%s"),
		int32(Result), *GetName());
}

bool ACalliPaperAnchorActor::IsAnchorValid() const
{
	return AnchorComponent && AnchorComponent->IsAnchorValid();
}

bool ACalliPaperAnchorActor::AttachGlyph(UCalliGlyphComponent* Glyph)
{
	if (!Glyph)
	{
		return false;
	}

	// 保持世界位姿重挂：字块此刻摆在「当帧解算纸面」的正确位置上，挂进锚点后随锚点稳定
	Glyph->AttachToComponent(GetRootComponent(), FAttachmentTransformRules::KeepWorldTransform);
	AttachedGlyphs.AddUnique(Glyph);
	if (UWorld* World = GetWorld())
	{
		LastGlyphActivitySeconds = World->GetTimeSeconds();
	}
	return true;
}

int32 ACalliPaperAnchorActor::GetAttachedGlyphCount()
{
	return GetAttachedGlyphs().Num();
}

const TArray<TWeakObjectPtr<UCalliGlyphComponent>>& ACalliPaperAnchorActor::GetAttachedGlyphs()
{
	AttachedGlyphs.RemoveAll([](const TWeakObjectPtr<UCalliGlyphComponent>& Entry)
	{
		return !Entry.IsValid();
	});
	return AttachedGlyphs;
}

void ACalliPaperAnchorActor::ReleaseGlyphsToWorld()
{
	AttachedGlyphs.RemoveAll([](const TWeakObjectPtr<UCalliGlyphComponent>& Entry)
	{
		return !Entry.IsValid();
	});

	for (const TWeakObjectPtr<UCalliGlyphComponent>& Entry : AttachedGlyphs)
	{
		if (UCalliGlyphComponent* Glyph = Entry.Get())
		{
			Glyph->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
		}
	}
	AttachedGlyphs.Reset();
}

void ACalliPaperAnchorActor::CheckIdleDestroy()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	if (GetAttachedGlyphCount() > 0)
	{
		LastGlyphActivitySeconds = World->GetTimeSeconds();
		return;
	}

	const float Now = World->GetTimeSeconds();
	if (Now - LastGlyphActivitySeconds < IdleDestroyDelaySeconds)
	{
		return;
	}

	UE_LOG(LogCalliPaperAnchor, Log,
		TEXT("[CalliPaperAnchor] 纸面锚点空闲 %.1f 秒且没有挂载字迹，自毁：%s"),
		Now - LastGlyphActivitySeconds, *GetName());
	Destroy();
}
