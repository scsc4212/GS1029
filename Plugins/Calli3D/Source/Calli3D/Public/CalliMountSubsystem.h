// 书法 3D 化插件：纸张作品世界的注册表 / 独立存档 / 启动恢复
//
// 和 UCalliStickerSubsystem 的关系：
//   - 两者都用 UCalliStickerAnchorService 创建/恢复 PICO 空间锚点；
//   - 但存档完全独立：贴纸用 "CalliStickers"，纸张用 "CalliPapers"，
//     互不影响，删除其中一类不会波及另一类；
//   - 墙面碰撞（空间平面扫描）由贴纸子系统或关卡提供，这里不重复启动扫描。
//
// 玩法层入口：
//   - 把一张纸挂到墙上 → CreatePaper() / CreatePaperFromAsset()
//   - 整张销毁 → RemovePaper()
//   - 启动时自动读取本机存档 + PICO 空间锚点并恢复全部纸张

#pragma once

#include "CoreMinimal.h"
#include "CalliMountTypes.h"
#include "Subsystems/WorldSubsystem.h"
#include "CalliMountSubsystem.generated.h"

class ACalliMountActor;
class ACalliPalmMenuActor;
class UCalliMountPaperAsset;
class UCalliStickerAnchorService;
class UMaterialInterface;
struct FAnchorLoadResultPICO;
enum class EResultPICO : uint8;

UCLASS()
class CALLI3D_API UCalliMountSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;
	virtual void Deinitialize() override;

	/**
	 * 用一条纸张记录在世界里创建一张纸（整张纸 = 一个锚点）。
	 * 会立刻显示纸与纸面墨迹，并异步创建/持久化空间锚点；成功后写回记录并自动存档。
	 * @param bMountOnWall false = 摘下状态悬浮在眼前（不建锚点；默认不可编辑，由纸上的编辑按钮开启）
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	ACalliMountActor* CreatePaper(const FCalliPaperRecord& InRecord, const FTransform& WorldTransform,
		bool bMountOnWall = true);

	/** 新建一张空白纸（A4），悬浮在眼前（掌中菜单用；默认不可编辑，由编辑按钮开启） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	ACalliMountActor* CreateBlankHeldPaper(const FTransform& WorldTransform);

	/** 取回作品库里最近归档的一件作品（从库中移除，悬浮在眼前可编辑） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	ACalliMountActor* SpawnLatestLibraryPaper(const FTransform& WorldTransform);

	/**
	 * 实时识别总开关：只 gate 真实纸的识别链路，相机保持运行。
	 * 默认关闭。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|识别")
	void SetRealTimeRecognitionEnabled(bool bEnabled);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张|识别")
	bool IsRealTimeRecognitionEnabled() const { return bRealTimeRecognitionEnabled; }

	/** 用纸张资产（尺寸/纸色/材质模板）新建一张空白纸 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	ACalliMountActor* CreatePaperFromAsset(UCalliMountPaperAsset* Asset, const FTransform& WorldTransform);

	/** 整张销毁（同时移除锚点与存档记录） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	bool RemovePaper(ACalliMountActor* Paper);

	/**
	 * 把一张纸收进作品库存档（独立存档槽，之后可由作品库 UI 读取），成功后从场景移除。
	 * @return 写入存档失败时返回 false，纸张保留
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	bool ArchivePaperToLibrary(ACalliMountActor* Paper);

	/**
	 * 整张纸从墙上揭下：移除持久化锚点，清空 UUID 并回写当前位姿。
	 * 纸进入 Held 状态后不销毁 Actor（只是不再钉在墙上）。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|墙面")
	void DetachPaperFromWall(ACalliMountActor* Paper);

	/** 墙上的纸挪了位置：解绑旧锚点后在新位置重建（异步） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|墙面")
	void MovePaperOnWall(ACalliMountActor* Paper, const FTransform& WallTransform);

	/** 手提纸贴回墙面：落位 + 重建锚点 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|墙面")
	void MountPaperToWall(ACalliMountActor* Paper, const FTransform& WallTransform);

	/**
	 * 把当前全部纸张写入本机存档（锚点本身在创建时已经持久化）。
	 * 注意：调用前请先用 SetLastWorldTransform / UpdatePaperTransform 把纸的最新位姿写回记录。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void SaveAll();

	/** 清空当前纸张并重新从存档恢复（调试用） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void ReloadFromStorage();

	/**
	 * 世界启动时是否把上次存档里的虚拟纸自动恢复出来。**默认关闭**。
	 * 关着的时候：启动后桌上一张虚拟纸都没有，只有从菜单显式新建才会出现；
	 * 之前测试留下的存档纸不会再「凭空出现」（真机启动就看到一张纸就是这么来的）。
	 */
	UPROPERTY(BlueprintReadWrite, Category = "Calli|纸张")
	bool bAutoRestoreSavedPapers = false;

	/** 更新一张纸的落位（拖拽/挂墙/摘下后调用），只回写记录，不立即存档 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void UpdatePaperTransform(ACalliMountActor* Paper, const FTransform& WorldTransform);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	TArray<ACalliMountActor*> GetPapers() const;

	/**
	 * 外部注视来源（相机会话里的 PICO 眼动）每帧喂一次射线：
	 *   - bValid=true：全部悬浮纸 + 掌中菜单改用这条眼动射线；
	 *   - bValid=false：清掉外部射线，退回头部正前方（眨眼/追踪丢失时不会卡死）。
	 * 纸张创建得比这次调用晚也没关系，下一帧就会收到同样的一条射线。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|注视")
	void SetEyeGazeRay(const FVector& Origin, const FVector& Direction, bool bValid);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	int32 GetPaperCount() const { return Papers.Num(); }

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	ACalliMountActor* FindPaperByLocalId(FGuid LocalId) const;

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	ACalliMountActor* FindPaperByAnchorUuid(const FString& AnchorUuid) const;

	/** 世界上纸张数量上限（超过后拒绝创建） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张")
	int32 MaxPapers = 32;

	/** 纸张 Actor 类；留空时用 ACalliMountActor */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张")
	TSubclassOf<ACalliMountActor> PaperActorClass;

	/** 实时识别总开关（默认开启，进场景即可注视识别；只 gate 真实纸识别，相机始终运行） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|识别")
	bool bRealTimeRecognitionEnabled = true;

	/** 默认纸张材质（贴图参数 ImageTex）；记录里自带材质路径时以记录为准 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张")
	TObjectPtr<UMaterialInterface> PaperMaterial;

	/** 墨迹材质（贴图参数 ImageTex）；空 = 用 Actor 内置默认材质 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张")
	TObjectPtr<UMaterialInterface> InkMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张")
	FString SaveSlotName = TEXT("CalliPapers");

	/** 作品库存档槽：放回作品库的纸张存到这里 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张")
	FString LibrarySlotName = TEXT("CalliPaperLibrary");

protected:
	void BeginAnchorRestore();
	void HandleAnchorsLoaded(bool bSuccess, const TArray<FAnchorLoadResultPICO>& Results);

	void ApplyLoadedAnchor(const FCalliPaperRecord& InRecord, const FAnchorLoadResultPICO& LoadResult);
	void SpawnVisualOnly(const FCalliPaperRecord& InRecord);
	void LoadSavedRecords();
	void DestroyAllPapers();

	/** 统一的 Actor 初始化入口：记录自带材质路径时优先用记录 */
	void InitializePaperActor(ACalliMountActor* Paper, const FCalliPaperRecord& InRecord);

	/** 给纸创建 + 持久化锚点；成功后回写 UUID 并存档 */
	void CreateAnchorForPaper(ACalliMountActor* Paper, const FTransform& WorldTransform);

	UClass* ResolvePaperClass() const;

	UPROPERTY(Transient)
	TArray<TObjectPtr<ACalliMountActor>> Papers;

	UPROPERTY(Transient)
	TObjectPtr<UCalliStickerAnchorService> AnchorService;

	/** 已经读出存档、等待锚点恢复的记录 */
	TArray<FCalliPaperRecord> PendingRecords;

	FTimerHandle RestoreTimerHandle;
	int32 RestoreAttempts = 0;
};
