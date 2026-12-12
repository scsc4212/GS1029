// 书法 3D 化插件：空间锚点服务
//
// 职责很窄：把 PICO 的「创建 / 持久化 / 读取 / 销毁」异步动作包成一条顺序队列，
// 让上层（UCalliStickerSubsystem）只关心「给我把这片贴纸钉在世界里」。
//
// 为什么单独一个类：
//   - PICO 的异步动作必须由 UObject 持有并调用 Activate()，而且后台回调是 UFUNCTION；
//     把这些平台细节集中在这里，贴纸子系统就不需要 include 任何 PICO 头文件。

#pragma once

#include "CoreMinimal.h"
#include "PICO_MRTypes.h"
#include "UObject/Object.h"
#include "CalliStickerAnchorService.generated.h"

class AActor;
class UAnchorComponentPICO;
class UCreateSpatialAnchorPICO_AsyncAction;
class UPersistSpatialAnchorPICO_AsyncAction;
class UUnpersistSpatialAnchorPICO_AsyncAction;
class URequestSpatialAnchorsPICO_AsyncAction;
class ULaunchSpatialAnchorServicePICO_AsyncAction;

UCLASS()
class CALLI3D_API UCalliStickerAnchorService : public UObject
{
	GENERATED_BODY()

public:
	/** 创建 + 持久化完成（bSuccess=false 时 UuidHex 为空） */
	DECLARE_DELEGATE_TwoParams(FOnAnchorCreated, bool, const FString& /*UuidHex*/);

	/** 读取本地全部锚点完成 */
	DECLARE_DELEGATE_TwoParams(FOnAnchorsLoaded, bool, const TArray<FAnchorLoadResultPICO>&);

	/** 移除锚点完成（bSuccess=false 时持久化副本可能仍然存在） */
	DECLARE_DELEGATE_OneParam(FOnAnchorRemoved, bool);

	/** 启动 PICO 空间锚点服务（幂等；失败只写日志，不阻塞后续调用） */
	void LaunchService();

	/**
	 * 给 Actor 创建一个锚点，成功后立刻持久化到本机，并把 UUID 字符串回传。
	 * 多个请求会排队依次执行（PICO 同时只允许一个创建流程）。
	 */
	void CreateAndPersist(AActor* Actor, const FTransform& WorldTransform, FOnAnchorCreated OnDone);

	/** 读取本机已持久化的全部锚点 */
	void LoadAll(FOnAnchorsLoaded OnDone);

	/**
	 * 删除 Actor 上的锚点：先从本机持久化存储里 Unpersist，再销毁运行时锚点实体。
	 * 必须等回调后才能销毁 Actor（Unpersist 需要靠 Actor 上的锚点组件定位）。
	 * 没排队时创建队列优先，移除请求在此之后执行。
	 */
	void UnpersistAndDestroy(AActor* Actor, FOnAnchorRemoved OnDone);

private:
	UFUNCTION()
	void HandleLaunchResult(EResultPICO Result);

	UFUNCTION()
	void HandleCreateSuccess(EResultPICO Result, const UAnchorComponentPICO* AnchorComponent);

	UFUNCTION()
	void HandleCreateFailure(EResultPICO Result);

	UFUNCTION()
	void HandlePersistSuccess(EResultPICO Result, const UAnchorComponentPICO* AnchorComponent);

	UFUNCTION()
	void HandlePersistFailure(EResultPICO Result);

	UFUNCTION()
	void HandleLoadSuccess(EResultPICO Result, const TArray<FAnchorLoadResultPICO>& Results);

	UFUNCTION()
	void HandleLoadFailure(EResultPICO Result);

	UFUNCTION()
	void HandleUnpersistSuccess(EResultPICO Result, const UAnchorComponentPICO* AnchorComponent);

	UFUNCTION()
	void HandleUnpersistFailure(EResultPICO Result);

	/** 结束当前请求并开始下一个 */
	void FinishCurrentRequest(bool bSuccess, const FString& UuidHex);

	/** 启动队首的移除请求 */
	void StartNextRemove();

	/** 结束当前移除请求并开始下一个 */
	void FinishCurrentRemove(bool bSuccess);

	/** 若空闲且有排队请求，启动队首 */
	void StartNextRequest();

	/** 清掉对已结束异步动作的引用（它们自己会 SetReadyToDestroy） */
	void ReleaseFinishedActions();

	struct FPendingCreate
	{
		TWeakObjectPtr<AActor> Actor;
		FTransform WorldTransform = FTransform::Identity;
		FOnAnchorCreated OnDone;
	};

	/** 等待创建/持久化的请求队列 */
	TArray<FPendingCreate> Queue;

	/** 当前正在处理的请求 */
	FPendingCreate Current;

	struct FPendingRemove
	{
		TWeakObjectPtr<AActor> Actor;
		FOnAnchorRemoved OnDone;
	};

	/** 等待 Unpersist 的请求队列 */
	TArray<FPendingRemove> RemoveQueue;

	FPendingRemove CurrentRemove;

	bool bBusy = false;
	bool bServiceLaunchRequested = false;

	FOnAnchorsLoaded LoadCallback;

	UPROPERTY(Transient)
	TObjectPtr<ULaunchSpatialAnchorServicePICO_AsyncAction> LaunchAction;

	UPROPERTY(Transient)
	TObjectPtr<UCreateSpatialAnchorPICO_AsyncAction> CreateAction;

	UPROPERTY(Transient)
	TObjectPtr<UPersistSpatialAnchorPICO_AsyncAction> PersistAction;

	UPROPERTY(Transient)
	TObjectPtr<UUnpersistSpatialAnchorPICO_AsyncAction> UnpersistAction;

	UPROPERTY(Transient)
	TObjectPtr<URequestSpatialAnchorsPICO_AsyncAction> LoadAction;
};
