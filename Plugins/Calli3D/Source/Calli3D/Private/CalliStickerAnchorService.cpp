// 书法 3D 化插件：空间锚点服务实现

#include "CalliStickerAnchorService.h"

#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "PICO_AnchorComponent.h"
#include "PICO_MRAsyncActions.h"
#include "PICO_MRFunctionLibrary.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliStickerAnchor, Log, All);

void UCalliStickerAnchorService::LaunchService()
{
	if (bServiceLaunchRequested)
	{
		return;
	}
	bServiceLaunchRequested = true;

	LaunchAction = ULaunchSpatialAnchorServicePICO_AsyncAction::LaunchSpatialAnchorServicePICO_Async();
	if (!LaunchAction)
	{
		UE_LOG(LogCalliStickerAnchor, Warning,
			TEXT("[CalliSticker] 启动空间锚点服务失败：异步动作创建失败"));
		return;
	}

	LaunchAction->OnSuccess.AddDynamic(this, &ThisClass::HandleLaunchResult);
	LaunchAction->OnFailure.AddDynamic(this, &ThisClass::HandleLaunchResult);
	LaunchAction->Activate();
}

void UCalliStickerAnchorService::HandleLaunchResult(EResultPICO Result)
{
	if (Result == EResultPICO::XR_Success)
	{
		UE_LOG(LogCalliStickerAnchor, Log, TEXT("[CalliSticker] 空间锚点服务已启动"));
	}
	else
	{
		UE_LOG(LogCalliStickerAnchor, Warning,
			TEXT("[CalliSticker] 空间锚点服务启动失败（Result=%d），贴纸仍可显示但无法持久化"),
			int32(Result));
	}
	LaunchAction = nullptr;
}

void UCalliStickerAnchorService::CreateAndPersist(AActor* Actor, const FTransform& WorldTransform,
	FOnAnchorCreated OnDone)
{
	if (!IsValid(Actor))
	{
		OnDone.ExecuteIfBound(false, FString());
		return;
	}

	FPendingCreate Request;
	Request.Actor = Actor;
	Request.WorldTransform = WorldTransform;
	Request.OnDone = MoveTemp(OnDone);
	Queue.Add(MoveTemp(Request));

	StartNextRequest();
}

void UCalliStickerAnchorService::StartNextRequest()
{
	if (bBusy)
	{
		return;
	}

	if (Queue.Num() == 0)
	{
		// 没有创建请求时，接着处理排队中的移除
		StartNextRemove();
		return;
	}

	Current = MoveTemp(Queue[0]);
	Queue.RemoveAt(0);

	AActor* Actor = Current.Actor.Get();
	if (!IsValid(Actor))
	{
		FinishCurrentRequest(false, FString());
		return;
	}

	bBusy = true;
	CreateAction = UCreateSpatialAnchorPICO_AsyncAction::CreateSpatialAnchorPICO_Async(
		Actor, Current.WorldTransform);
	if (!CreateAction)
	{
		FinishCurrentRequest(false, FString());
		return;
	}

	CreateAction->OnSuccess.AddDynamic(this, &ThisClass::HandleCreateSuccess);
	CreateAction->OnFailure.AddDynamic(this, &ThisClass::HandleCreateFailure);
	CreateAction->Activate();
}

void UCalliStickerAnchorService::UnpersistAndDestroy(AActor* Actor, FOnAnchorRemoved OnDone)
{
	if (!IsValid(Actor))
	{
		OnDone.ExecuteIfBound(false);
		return;
	}

	FPendingRemove Request;
	Request.Actor = Actor;
	Request.OnDone = MoveTemp(OnDone);
	RemoveQueue.Add(MoveTemp(Request));

	StartNextRequest();
}

void UCalliStickerAnchorService::StartNextRemove()
{
	if (bBusy || RemoveQueue.Num() == 0)
	{
		return;
	}

	CurrentRemove = MoveTemp(RemoveQueue[0]);
	RemoveQueue.RemoveAt(0);

	AActor* Actor = CurrentRemove.Actor.Get();
	if (!IsValid(Actor))
	{
		FinishCurrentRemove(false);
		return;
	}

	UAnchorComponentPICO* Component = Actor->FindComponentByClass<UAnchorComponentPICO>();
	if (!IsValid(Component) || !Component->IsAnchorValid())
	{
		// 没有可用锚点（创建失败或纯视觉恢复的贴纸），直接放行让上层销毁 Actor
		FinishCurrentRemove(true);
		return;
	}

	bBusy = true;
	UnpersistAction = UUnpersistSpatialAnchorPICO_AsyncAction::UnpersistSpatialAnchorPICO_Async(
		Actor, EPersistLocationPICO::PersistLocation_Local);
	if (!UnpersistAction)
	{
		// 动作都建不起来时仍要销毁运行时实体，否则墙上会残留不可见的锚点
		EResultPICO DestroyResult = EResultPICO::XR_Error_Unknown_PICO;
		UMRFunctionLibraryPICO::DestroyAnchorByComponentPICO(Component, DestroyResult);
		FinishCurrentRemove(false);
		return;
	}

	UnpersistAction->OnSuccess.AddDynamic(this, &ThisClass::HandleUnpersistSuccess);
	UnpersistAction->OnFailure.AddDynamic(this, &ThisClass::HandleUnpersistFailure);
	UnpersistAction->Activate();
}

void UCalliStickerAnchorService::HandleUnpersistSuccess(EResultPICO Result,
	const UAnchorComponentPICO* AnchorComponent)
{
	AActor* Actor = CurrentRemove.Actor.Get();

	UAnchorComponentPICO* Component = const_cast<UAnchorComponentPICO*>(AnchorComponent);
	if (!IsValid(Component) && IsValid(Actor))
	{
		Component = Actor->FindComponentByClass<UAnchorComponentPICO>();
	}

	if (IsValid(Component))
	{
		EResultPICO DestroyResult = EResultPICO::XR_Error_Unknown_PICO;
		if (!UMRFunctionLibraryPICO::DestroyAnchorByComponentPICO(Component, DestroyResult))
		{
			UE_LOG(LogCalliStickerAnchor, Warning,
				TEXT("[CalliSticker] 已从本机删除锚点，但销毁运行时实体失败（Result=%d）"),
				int32(DestroyResult));
		}
	}

	FinishCurrentRemove(true);
}

void UCalliStickerAnchorService::HandleUnpersistFailure(EResultPICO Result)
{
	UE_LOG(LogCalliStickerAnchor, Warning,
		TEXT("[CalliSticker] Unpersist 锚点失败（Result=%d），仍会销毁运行时实体"), int32(Result));

	// 持久化副本删不掉时，至少要保证本次运行里墙上不再留着它
	if (AActor* Actor = CurrentRemove.Actor.Get())
	{
		if (UAnchorComponentPICO* Component = Actor->FindComponentByClass<UAnchorComponentPICO>())
		{
			EResultPICO DestroyResult = EResultPICO::XR_Error_Unknown_PICO;
			UMRFunctionLibraryPICO::DestroyAnchorByComponentPICO(Component, DestroyResult);
		}
	}

	FinishCurrentRemove(false);
}

void UCalliStickerAnchorService::FinishCurrentRemove(bool bSuccess)
{
	bBusy = false;
	UnpersistAction = nullptr;

	const FOnAnchorRemoved Done = CurrentRemove.OnDone;
	CurrentRemove = FPendingRemove();

	Done.ExecuteIfBound(bSuccess);
	StartNextRequest();
}

void UCalliStickerAnchorService::HandleCreateSuccess(EResultPICO Result,
	const UAnchorComponentPICO* AnchorComponent)
{
	AActor* Actor = Current.Actor.Get();
	if (!IsValid(Actor))
	{
		FinishCurrentRequest(false, FString());
		return;
	}

	// 创建成功后立刻持久化到本机；这样进程重启后还能靠 UUID 找回同一个锚点
	PersistAction = UPersistSpatialAnchorPICO_AsyncAction::PersistSpatialAnchorPICO_Async(
		Actor, EPersistLocationPICO::PersistLocation_Local);
	if (!PersistAction)
	{
		UE_LOG(LogCalliStickerAnchor, Warning,
			TEXT("[CalliSticker] 锚点已创建但持久化动作创建失败：%s"), *Actor->GetName());
		FinishCurrentRequest(false, FString());
		return;
	}

	PersistAction->OnSuccess.AddDynamic(this, &ThisClass::HandlePersistSuccess);
	PersistAction->OnFailure.AddDynamic(this, &ThisClass::HandlePersistFailure);
	PersistAction->Activate();
}

void UCalliStickerAnchorService::HandleCreateFailure(EResultPICO Result)
{
	UE_LOG(LogCalliStickerAnchor, Warning,
		TEXT("[CalliSticker] 创建锚点失败（Result=%d）"), int32(Result));
	FinishCurrentRequest(false, FString());
}

void UCalliStickerAnchorService::HandlePersistSuccess(EResultPICO Result,
	const UAnchorComponentPICO* AnchorComponent)
{
	FString UuidHex;

	UAnchorComponentPICO* Component = const_cast<UAnchorComponentPICO*>(AnchorComponent);
	if (!IsValid(Component))
	{
		if (AActor* Actor = Current.Actor.Get())
		{
			Component = Actor->FindComponentByClass<UAnchorComponentPICO>();
		}
	}

	if (IsValid(Component))
	{
		FSpatialUUIDPICO Uuid;
		EResultPICO UuidResult = EResultPICO::XR_Error_Unknown_PICO;
		if (UMRFunctionLibraryPICO::GetAnchorEntityUuidByComponentPICO(Component, Uuid, UuidResult))
		{
			UuidHex = UMRFunctionLibraryPICO::FromUUIDToStringPICO(Uuid);
		}
		else
		{
			UE_LOG(LogCalliStickerAnchor, Warning,
				TEXT("[CalliSticker] 锚点已持久化但读取 UUID 失败（Result=%d）"), int32(UuidResult));
		}
	}

	UE_LOG(LogCalliStickerAnchor, Log, TEXT("[CalliSticker] 锚点已持久化：%s"), *UuidHex);
	FinishCurrentRequest(true, UuidHex);
}

void UCalliStickerAnchorService::HandlePersistFailure(EResultPICO Result)
{
	UE_LOG(LogCalliStickerAnchor, Warning,
		TEXT("[CalliSticker] 持久化锚点失败（Result=%d）"), int32(Result));
	FinishCurrentRequest(false, FString());
}

void UCalliStickerAnchorService::FinishCurrentRequest(bool bSuccess, const FString& UuidHex)
{
	bBusy = false;
	ReleaseFinishedActions();

	const FOnAnchorCreated Done = Current.OnDone;
	Current = FPendingCreate();

	// 先回调（调用方可能会立刻发起下一次创建），再启动排队请求
	Done.ExecuteIfBound(bSuccess, UuidHex);
	StartNextRequest();
}

void UCalliStickerAnchorService::ReleaseFinishedActions()
{
	CreateAction = nullptr;
	PersistAction = nullptr;
}

void UCalliStickerAnchorService::LoadAll(FOnAnchorsLoaded OnDone)
{
	LoadCallback = MoveTemp(OnDone);

	FAnchorLoadInfoPICO LoadInfo;
	LoadInfo.PersistLocation = EPersistLocationPICO::PersistLocation_Local;
	// UUIDFilter 留空 = 读取本机全部锚点

	LoadAction = URequestSpatialAnchorsPICO_AsyncAction::LoadSpatialAnchorPICO_Async(LoadInfo);
	if (!LoadAction)
	{
		UE_LOG(LogCalliStickerAnchor, Warning, TEXT("[CalliSticker] 读取锚点动作创建失败"));
		FOnAnchorsLoaded Callback = LoadCallback;
		LoadCallback.Unbind();
		Callback.ExecuteIfBound(false, TArray<FAnchorLoadResultPICO>());
		return;
	}

	LoadAction->OnSuccess.AddDynamic(this, &ThisClass::HandleLoadSuccess);
	LoadAction->OnFailure.AddDynamic(this, &ThisClass::HandleLoadFailure);
	LoadAction->Activate();
}

void UCalliStickerAnchorService::HandleLoadSuccess(EResultPICO Result,
	const TArray<FAnchorLoadResultPICO>& Results)
{
	LoadAction = nullptr;

	FOnAnchorsLoaded Callback = LoadCallback;
	LoadCallback.Unbind();

	UE_LOG(LogCalliStickerAnchor, Log,
		TEXT("[CalliSticker] 读取到 %d 个已持久化锚点"), Results.Num());
	Callback.ExecuteIfBound(true, Results);
}

void UCalliStickerAnchorService::HandleLoadFailure(EResultPICO Result)
{
	LoadAction = nullptr;

	FOnAnchorsLoaded Callback = LoadCallback;
	LoadCallback.Unbind();

	UE_LOG(LogCalliStickerAnchor, Warning,
		TEXT("[CalliSticker] 读取锚点失败（Result=%d）"), int32(Result));
	Callback.ExecuteIfBound(false, TArray<FAnchorLoadResultPICO>());
}
