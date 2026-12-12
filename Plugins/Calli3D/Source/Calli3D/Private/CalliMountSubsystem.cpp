// 书法 3D 化插件：纸张子系统实现

#include "CalliMountSubsystem.h"

#include "CalliMountActor.h"
#include "CalliMountPaperAsset.h"
#include "CalliStickerAnchorService.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "PICO_AnchorComponent.h"
#include "PICO_MRFunctionLibrary.h"
#include "PICO_MRTypes.h"
#include "TimerManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliMountSub, Log, All);

void UCalliMountSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	AnchorService = NewObject<UCalliStickerAnchorService>(this, TEXT("CalliMountAnchorService"));
	AnchorService->LaunchService();

	// 默认不恢复上次存档里的虚拟纸：启动后桌上应该是空的，纸只从菜单新建。
	// （真机上「我没新建却有一张虚拟仿古纸」就是这里把上次测试的存档恢复出来了。）
	if (bAutoRestoreSavedPapers)
	{
		LoadSavedRecords();

		if (PendingRecords.Num() > 0)
		{
			RestoreAttempts = 0;
			// 给 PICO 锚点服务一点启动时间，再读取本机锚点
			InWorld.GetTimerManager().SetTimer(RestoreTimerHandle, FTimerDelegate::CreateUObject(
				this, &ThisClass::BeginAnchorRestore), 1.0f, false);
		}
	}
	else
	{
		UE_LOG(LogCalliMountSub, Log,
			TEXT("[CalliMount] 已跳过存档恢复（bAutoRestoreSavedPapers=false）：启动后不自动新建/恢复任何虚拟纸"));
	}
}

void UCalliMountSubsystem::Deinitialize()
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RestoreTimerHandle);
	}

	Papers.Empty();
	PendingRecords.Empty();
	AnchorService = nullptr;

	Super::Deinitialize();
}

void UCalliMountSubsystem::LoadSavedRecords()
{
	PendingRecords.Empty();

	if (!UGameplayStatics::DoesSaveGameExist(SaveSlotName, 0))
	{
		return;
	}

	UCalliPaperSaveGame* SaveGame = Cast<UCalliPaperSaveGame>(
		UGameplayStatics::LoadGameFromSlot(SaveSlotName, 0));
	if (!SaveGame)
	{
		UE_LOG(LogCalliMountSub, Warning,
			TEXT("[CalliMount] 存档 %s 无法解析为 UCalliPaperSaveGame"), *SaveSlotName);
		return;
	}

	PendingRecords = SaveGame->Records;
	UE_LOG(LogCalliMountSub, Log,
		TEXT("[CalliMount] 读到 %d 张纸的存档（版本 %d）"),
		PendingRecords.Num(), SaveGame->Version);
}

void UCalliMountSubsystem::BeginAnchorRestore()
{
	if (!AnchorService)
	{
		return;
	}

	AnchorService->LoadAll(UCalliStickerAnchorService::FOnAnchorsLoaded::CreateUObject(
		this, &ThisClass::HandleAnchorsLoaded));
}

void UCalliMountSubsystem::HandleAnchorsLoaded(bool bSuccess,
	const TArray<FAnchorLoadResultPICO>& Results)
{
	if (!bSuccess)
	{
		// 锚点服务刚启动时可能还没准备好，重试几次
		if (++RestoreAttempts < 3)
		{
			if (UWorld* World = GetWorld())
			{
				World->GetTimerManager().SetTimer(RestoreTimerHandle, FTimerDelegate::CreateUObject(
					this, &ThisClass::BeginAnchorRestore), 1.5f, false);
			}
			return;
		}

		UE_LOG(LogCalliMountSub, Warning,
			TEXT("[CalliMount] 读取锚点失败，%d 张纸按上次世界位姿纯视觉恢复"), PendingRecords.Num());

		for (const FCalliPaperRecord& Record : PendingRecords)
		{
			SpawnVisualOnly(Record);
		}
		PendingRecords.Empty();
		return;
	}

	TMap<FString, const FAnchorLoadResultPICO*> AnchorsByUuid;
	for (const FAnchorLoadResultPICO& LoadResult : Results)
	{
		const FString Uuid = UMRFunctionLibraryPICO::FromUUIDToStringPICO(LoadResult.AnchorUUID);
		if (!Uuid.IsEmpty())
		{
			AnchorsByUuid.Add(Uuid, &LoadResult);
		}
	}

	int32 RestoredByAnchor = 0;
	for (const FCalliPaperRecord& Record : PendingRecords)
	{
		const FAnchorLoadResultPICO* const* Found = Record.AnchorUuid.IsEmpty()
			? nullptr
			: AnchorsByUuid.Find(Record.AnchorUuid);

		if (Found)
		{
			ApplyLoadedAnchor(Record, **Found);
			++RestoredByAnchor;
		}
		else
		{
			SpawnVisualOnly(Record);
		}
	}

	UE_LOG(LogCalliMountSub, Log,
		TEXT("[CalliMount] 恢复完成：锚点 %d 张，视觉兜底 %d 张"),
		RestoredByAnchor, PendingRecords.Num() - RestoredByAnchor);

	PendingRecords.Empty();
}

UClass* UCalliMountSubsystem::ResolvePaperClass() const
{
	return PaperActorClass ? PaperActorClass.Get() : ACalliMountActor::StaticClass();
}

void UCalliMountSubsystem::InitializePaperActor(ACalliMountActor* Paper,
	const FCalliPaperRecord& InRecord)
{
	if (!IsValid(Paper))
	{
		return;
	}

	// 记录里自带材质路径时以记录为准；否则用子系统配置的默认纸张材质
	UMaterialInterface* PaperMaterialOverride =
		InRecord.PaperMaterialPath.IsEmpty() ? PaperMaterial.Get() : nullptr;

	Paper->InitFromRecord(InRecord, PaperMaterialOverride, InkMaterial);
}

void UCalliMountSubsystem::ApplyLoadedAnchor(const FCalliPaperRecord& InRecord,
	const FAnchorLoadResultPICO& LoadResult)
{
	AActor* Spawned = UMRFunctionLibraryPICO::SpawnActorFromLoadResultPICO(
		this, LoadResult, ResolvePaperClass());
	ACalliMountActor* Paper = Cast<ACalliMountActor>(Spawned);
	if (!Paper)
	{
		if (IsValid(Spawned))
		{
			Spawned->Destroy();
		}
		UE_LOG(LogCalliMountSub, Warning, TEXT("[CalliMount] 锚点加载结果不是纸张 Actor，已忽略"));
		return;
	}

	// 锚点组件要等下一帧才把 Actor 搬到锚点位姿；先放上次的位置避免闪一下原点
	Paper->SetActorTransform(InRecord.LastWorldTransform);
	InitializePaperActor(Paper, InRecord);
	Paper->SetAnchorComponent(Paper->FindComponentByClass<UAnchorComponentPICO>());
	Paper->SetState(ECalliMountState::Mounted);

	Papers.Add(Paper);
}

void UCalliMountSubsystem::SpawnVisualOnly(const FCalliPaperRecord& InRecord)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	ACalliMountActor* Paper = World->SpawnActor<ACalliMountActor>(
		ResolvePaperClass(), InRecord.LastWorldTransform, Params);
	if (!Paper)
	{
		return;
	}

	InitializePaperActor(Paper, InRecord);
	Paper->SetState(ECalliMountState::Mounted);
	Papers.Add(Paper);
}

ACalliMountActor* UCalliMountSubsystem::CreatePaper(const FCalliPaperRecord& InRecord,
	const FTransform& WorldTransform, bool bMountOnWall)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return nullptr;
	}

	if (Papers.Num() >= MaxPapers)
	{
		UE_LOG(LogCalliMountSub, Warning,
			TEXT("[CalliMount] 纸张数量已达上限 %d，拒绝创建"), MaxPapers);
		return nullptr;
	}

	FCalliPaperRecord Record = InRecord;
	Record.Sanitize();
	if (!Record.LocalId.IsValid())
	{
		Record.LocalId = FGuid::NewGuid();
	}
	if (Record.CreatedUtc.GetTicks() == 0)
	{
		Record.CreatedUtc = FDateTime::UtcNow();
	}
	Record.LastWorldTransform = WorldTransform;
	Record.RelativeToAnchor = FTransform::Identity;

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	ACalliMountActor* Paper = World->SpawnActor<ACalliMountActor>(
		ResolvePaperClass(), WorldTransform, Params);
	if (!Paper)
	{
		return nullptr;
	}

	InitializePaperActor(Paper, Record);
	Papers.Add(Paper);

	if (!bMountOnWall)
	{
		// 悬浮在眼前的新纸：不建锚点，进入 Held 状态（默认不可编辑，由纸上的编辑按钮开启）
		Paper->SetLastWorldTransform(WorldTransform);
		Paper->SetState(ECalliMountState::Held);
		SaveAll();
		return Paper;
	}

	Paper->SetState(ECalliMountState::Mounted);
	CreateAnchorForPaper(Paper, WorldTransform);

	return Paper;
}

void UCalliMountSubsystem::CreateAnchorForPaper(ACalliMountActor* Paper,
	const FTransform& WorldTransform)
{
	if (!IsValid(Paper))
	{
		return;
	}

	if (!AnchorService)
	{
		Paper->SetLastWorldTransform(WorldTransform);
		return;
	}

	TWeakObjectPtr<ACalliMountActor> WeakPaper(Paper);
	AnchorService->CreateAndPersist(Paper, WorldTransform,
		UCalliStickerAnchorService::FOnAnchorCreated::CreateWeakLambda(this,
			[this, WeakPaper](bool bSuccess, const FString& UuidHex)
			{
				ACalliMountActor* Created = WeakPaper.Get();
				if (!Created)
				{
					return;
				}

				if (UAnchorComponentPICO* NewAnchor =
					Created->FindComponentByClass<UAnchorComponentPICO>())
				{
					Created->SetAnchorComponent(NewAnchor);
					// 拖动阶段曾停掉锚点 Tick，重建后恢复跟随
					NewAnchor->SetComponentTickEnabled(true);
				}

				if (bSuccess)
				{
					Created->SetAnchorUuid(UuidHex);
					Created->SetLastWorldTransform(Created->GetActorTransform());
				}
				else
				{
					UE_LOG(LogCalliMountSub, Warning,
						TEXT("[CalliMount] 纸张锚点创建失败，将只能按世界位姿恢复"));
					Created->SetAnchorUuid(FString());
				}

				SaveAll();
			}));
}

ACalliMountActor* UCalliMountSubsystem::CreatePaperFromAsset(UCalliMountPaperAsset* Asset,
	const FTransform& WorldTransform)
{
	FCalliPaperRecord Record;
	if (IsValid(Asset))
	{
		Asset->ApplyToRecord(Record);
	}

	return CreatePaper(Record, WorldTransform);
}

ACalliMountActor* UCalliMountSubsystem::CreateBlankHeldPaper(const FTransform& WorldTransform)
{
	FCalliPaperRecord Record;
	// 默认 A4 尺寸；记录里的 LocalId / 创建时间由 CreatePaper 补齐
	return CreatePaper(Record, WorldTransform, false);
}

ACalliMountActor* UCalliMountSubsystem::SpawnLatestLibraryPaper(const FTransform& WorldTransform)
{
	UCalliPaperSaveGame* Library = Cast<UCalliPaperSaveGame>(
		UGameplayStatics::LoadGameFromSlot(LibrarySlotName, 0));
	if (!Library || Library->Records.Num() == 0)
	{
		return nullptr;
	}

	// 最近归档的一件（CreatedUtc 最大；时间相同取后放进去的）
	int32 LatestIndex = 0;
	for (int32 i = 1; i < Library->Records.Num(); ++i)
	{
		if (Library->Records[i].CreatedUtc >= Library->Records[LatestIndex].CreatedUtc)
		{
			LatestIndex = i;
		}
	}

	FCalliPaperRecord Record = Library->Records[LatestIndex];
	Library->Records.RemoveAt(LatestIndex);

	if (!UGameplayStatics::SaveGameToSlot(Library, LibrarySlotName, 0))
	{
		UE_LOG(LogCalliMountSub, Warning,
			TEXT("[CalliMount] 取回作品后回写作品库存档失败：%s"), *LibrarySlotName);
	}

	Record.AnchorUuid = FString();
	return CreatePaper(Record, WorldTransform, false);
}

void UCalliMountSubsystem::SetRealTimeRecognitionEnabled(bool bEnabled)
{
	if (bRealTimeRecognitionEnabled == bEnabled)
	{
		return;
	}
	bRealTimeRecognitionEnabled = bEnabled;
	UE_LOG(LogCalliMountSub, Log, TEXT("[CalliMount] 实时识别总开关：%s"),
		bEnabled ? TEXT("开") : TEXT("关"));
}

bool UCalliMountSubsystem::RemovePaper(ACalliMountActor* Paper)
{
	if (!IsValid(Paper))
	{
		return false;
	}

	int32 Removed = Papers.Remove(Paper);
	if (Removed == 0)
	{
		return false;
	}

	// 先从本机删掉持久化副本，完成后再销毁 Actor（Unpersist 依赖 Actor 上的锚点组件）
	if (AnchorService)
	{
		TWeakObjectPtr<ACalliMountActor> WeakPaper(Paper);
		AnchorService->UnpersistAndDestroy(Paper,
			UCalliStickerAnchorService::FOnAnchorRemoved::CreateWeakLambda(this,
				[this, WeakPaper](bool bSuccess)
				{
					if (ACalliMountActor* RemovedPaper = WeakPaper.Get())
					{
						RemovedPaper->Destroy();
					}
					SaveAll();
				}));
		return true;
	}

	Paper->Destroy();
	SaveAll();
	return true;
}

bool UCalliMountSubsystem::ArchivePaperToLibrary(ACalliMountActor* Paper)
{
	if (!IsValid(Paper))
	{
		return false;
	}

	UCalliPaperSaveGame* Library = Cast<UCalliPaperSaveGame>(
		UGameplayStatics::LoadGameFromSlot(LibrarySlotName, 0));
	if (!Library)
	{
		Library = Cast<UCalliPaperSaveGame>(
			UGameplayStatics::CreateSaveGameObject(UCalliPaperSaveGame::StaticClass()));
	}
	if (!Library)
	{
		return false;
	}

	Library->Version = 1;

	FCalliPaperRecord Record = Paper->GetRecordCopy();
	Record.AnchorUuid = FString();
	Record.LastWorldTransform = Paper->GetActorTransform();

	// 同一张纸重复放入时覆盖旧记录
	Library->Records.RemoveAll([&Record](const FCalliPaperRecord& Existing)
	{
		return Existing.LocalId == Record.LocalId;
	});
	Library->Records.Add(Record);

	if (!UGameplayStatics::SaveGameToSlot(Library, LibrarySlotName, 0))
	{
		UE_LOG(LogCalliMountSub, Warning,
			TEXT("[CalliMount] 写入作品库存档失败：%s"), *LibrarySlotName);
		return false;
	}

	RemovePaper(Paper);
	return true;
}

void UCalliMountSubsystem::DetachPaperFromWall(ACalliMountActor* Paper){
	if (!IsValid(Paper))
	{
		return;
	}

	Paper->SetAnchorUuid(FString());

	if (!AnchorService)
	{
		Paper->SetAnchorComponent(nullptr);
		Paper->SetLastWorldTransform(Paper->GetActorTransform());
		SaveAll();
		return;
	}

	TWeakObjectPtr<ACalliMountActor> WeakPaper(Paper);
	AnchorService->UnpersistAndDestroy(Paper,
		UCalliStickerAnchorService::FOnAnchorRemoved::CreateWeakLambda(this,
			[this, WeakPaper](bool bSuccess)
			{
				ACalliMountActor* Detached = WeakPaper.Get();
				if (!Detached)
				{
					return;
				}

				if (!bSuccess)
				{
					UE_LOG(LogCalliMountSub, Warning,
						TEXT("[CalliMount] 揭下时移除锚点失败，重定位可能仍留在本机"));
				}

				// 锚点实体已销毁（或句柄已失效），后续要靠挂回墙面重新创建
				Detached->SetAnchorComponent(nullptr);
				Detached->SetAnchorUuid(FString());
				Detached->SetLastWorldTransform(Detached->GetActorTransform());
				SaveAll();
			}));
}

void UCalliMountSubsystem::MovePaperOnWall(ACalliMountActor* Paper,
	const FTransform& WallTransform)
{
	if (!IsValid(Paper))
	{
		return;
	}

	Paper->SetActorTransform(WallTransform);
	Paper->SetLastWorldTransform(WallTransform);
	Paper->SetAnchorUuid(FString());

	if (!AnchorService)
	{
		return;
	}

	UAnchorComponentPICO* OldAnchor = Paper->GetAnchorComponent();
	if (!IsValid(OldAnchor))
	{
		// 没有可用锚点（纯视觉恢复/刚揭下）：直接在新位置创建
		CreateAnchorForPaper(Paper, WallTransform);
		return;
	}

	// 旧锚点钉在旧位置，必须先解绑，回调里再在新位置重建
	TWeakObjectPtr<ACalliMountActor> WeakPaper(Paper);
	AnchorService->UnpersistAndDestroy(Paper,
		UCalliStickerAnchorService::FOnAnchorRemoved::CreateWeakLambda(this,
			[this, WeakPaper, WallTransform](bool bSuccess)
			{
				ACalliMountActor* Moved = WeakPaper.Get();
				if (!Moved)
				{
					return;
				}

				if (!bSuccess)
				{
					UE_LOG(LogCalliMountSub, Warning,
						TEXT("[CalliMount] 旧锚点移除失败，仍尝试在新位置重建"));
				}

				CreateAnchorForPaper(Moved, WallTransform);
			}));
}

void UCalliMountSubsystem::MountPaperToWall(ACalliMountActor* Paper,
	const FTransform& WallTransform)
{
	// 挂回墙面和「墙上微调」是同一条路径：落位 + 重建锚点
	MovePaperOnWall(Paper, WallTransform);
}

void UCalliMountSubsystem::DestroyAllPapers()
{
	for (TObjectPtr<ACalliMountActor>& Paper : Papers)
	{
		if (IsValid(Paper))
		{
			Paper->Destroy();
		}
	}
	Papers.Empty();
}

void UCalliMountSubsystem::UpdatePaperTransform(ACalliMountActor* Paper,
	const FTransform& WorldTransform)
{
	if (IsValid(Paper))
	{
		Paper->SetActorTransform(WorldTransform);
		Paper->SetLastWorldTransform(WorldTransform);
	}
}

void UCalliMountSubsystem::SaveAll()
{
	UCalliPaperSaveGame* SaveGame = Cast<UCalliPaperSaveGame>(
		UGameplayStatics::CreateSaveGameObject(UCalliPaperSaveGame::StaticClass()));
	if (!SaveGame)
	{
		return;
	}

	SaveGame->Version = 1;
	SaveGame->Records.Reserve(Papers.Num());
	for (const TObjectPtr<ACalliMountActor>& Paper : Papers)
	{
		if (IsValid(Paper))
		{
			SaveGame->Records.Add(Paper->GetRecordCopy());
		}
	}

	if (!UGameplayStatics::SaveGameToSlot(SaveGame, SaveSlotName, 0))
	{
		UE_LOG(LogCalliMountSub, Warning, TEXT("[CalliMount] 保存纸张存档失败：%s"), *SaveSlotName);
	}
}

void UCalliMountSubsystem::ReloadFromStorage()
{
	DestroyAllPapers();
	LoadSavedRecords();

	RestoreAttempts = 0;
	BeginAnchorRestore();
}

TArray<ACalliMountActor*> UCalliMountSubsystem::GetPapers() const
{
	TArray<ACalliMountActor*> Result;
	Result.Reserve(Papers.Num());
	for (const TObjectPtr<ACalliMountActor>& Paper : Papers)
	{
		if (IsValid(Paper))
		{
			Result.Add(Paper);
		}
	}
	return Result;
}

void UCalliMountSubsystem::SetEyeGazeRay(const FVector& Origin, const FVector& Direction, bool bValid)
{
	const FVector SafeDirection = Direction.GetSafeNormal();
	const bool bUsable = bValid && !SafeDirection.IsNearlyZero()
		&& !Origin.ContainsNaN() && !SafeDirection.ContainsNaN();
	const FVector RayOrigin = bUsable ? Origin : FVector::ZeroVector;
	const FVector RayDirection = bUsable ? SafeDirection : FVector::ZeroVector;

	for (const TObjectPtr<ACalliMountActor>& Paper : Papers)
	{
		if (!IsValid(Paper))
		{
			continue;
		}
		// 眼动可用时改用外部射线；不可用时交回相机，避免眨眼期间把纸的交互冻住
		Paper->bUsePlayerCameraGaze = !bUsable;
		Paper->UpdateGazeRay(RayOrigin, RayDirection);
	}
}

ACalliMountActor* UCalliMountSubsystem::FindPaperByLocalId(FGuid LocalId) const
{
	for (const TObjectPtr<ACalliMountActor>& Paper : Papers)
	{
		if (IsValid(Paper) && Paper->GetLocalId() == LocalId)
		{
			return Paper;
		}
	}
	return nullptr;
}

ACalliMountActor* UCalliMountSubsystem::FindPaperByAnchorUuid(const FString& AnchorUuid) const
{
	if (AnchorUuid.IsEmpty())
	{
		return nullptr;
	}

	for (const TObjectPtr<ACalliMountActor>& Paper : Papers)
	{
		if (IsValid(Paper) && Paper->GetRecord().AnchorUuid == AnchorUuid)
		{
			return Paper;
		}
	}
	return nullptr;
}
