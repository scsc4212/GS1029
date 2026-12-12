// 书法 3D 化插件：纸面空间锚点 Actor
//
// 职责很窄：一张识别过的纸对应一个锚点 Actor。
//   - 摆在纸面解算位姿上，向 PICO 请求一个会话内空间锚点（不持久化）；
//   - 锚点生效后 UAnchorComponentPICO 每个 Tick 把本 Actor 对齐到锚点修正位姿；
//   - 生成的 3D 字块挂在它下面（保持世界位姿），跟着真实纸张走，不再随逐帧解算抖动；
//   - 挂载的字迹全部销毁且超过空闲时长后自毁（UAnchorComponentPICO::EndPlay 会顺手
//     销毁运行时锚点实体，见 PICO_AnchorComponent.cpp，本类不需要额外调 Destroy API）。
//
// 降级约定：锚点服务启动失败 / 单次创建失败时，本 Actor 照常存在并正常挂字，
// 只是没有位姿修正（等同把字钉在普通空 Actor 上，功能不变）。

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Engine/TimerHandle.h"
#include "PICO_MRTypes.h"
#include "CalliPaperAnchorActor.generated.h"

class UAnchorComponentPICO;
class UCalliGlyphComponent;
class UCreateSpatialAnchorPICO_AsyncAction;
class ULaunchSpatialAnchorServicePICO_AsyncAction;

UCLASS()
class CALLI3D_API ACalliPaperAnchorActor : public AActor
{
	GENERATED_BODY()

public:
	ACalliPaperAnchorActor();

	/** 复用判定：锚点位姿与最新纸面解算相距小于该值（厘米）视为同一张纸 */
	static constexpr float PaperReuseDistanceCm = 5.0f;

	/** 启动 PICO 空间锚点服务（进程内只请求一次；失败会复位标志，下一张纸重试） */
	void LaunchAnchorServiceOnce();

	/**
	 * 摆到纸面位姿后异步创建空间锚点（Actor 的位姿由生成时的 SpawnTransform 决定）。
	 * @param InIdleDestroyDelaySeconds 空闲自毁时长（秒）：挂载字迹全部销毁且超过该时长后销毁本 Actor
	 */
	void InitializeAt(float InIdleDestroyDelaySeconds);

	/** 锚点是否已生效（创建成功且句柄有效；生效后位姿由 PICO 组件每 Tick 接管，不要再手动改位姿） */
	bool IsAnchorValid() const;

	/** 是否还在等创建回调 */
	bool IsCreatePending() const { return bCreatePending; }

	/** 何时创建（世界秒）：超限淘汰按它取最旧 */
	float GetCreationTimeSeconds() const { return CreationTimeSeconds; }

	/** 把字块挂到本 Actor 下（保持世界位姿）；返回 false 表示字块非法 */
	bool AttachGlyph(UCalliGlyphComponent* Glyph);

	/** 当前挂载的字迹数（先清掉已销毁字块的弱引用） */
	int32 GetAttachedGlyphCount();

	/** 挂载字迹的只读列表（先清掉已销毁字块的弱引用），供上层查找「这个字挂在哪个锚点」 */
	const TArray<TWeakObjectPtr<UCalliGlyphComponent>>& GetAttachedGlyphs();

	/** 销毁本 Actor 前把字块摘回世界（保持各自位姿），避免连字块一起销毁 */
	void ReleaseGlyphsToWorld();

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
	// PICO 异步动作的委托是动态委托，接收方必须是 UFUNCTION
	UFUNCTION()
	void HandleLaunchResult(EResultPICO Result);

	UFUNCTION()
	void HandleCreateSuccess(EResultPICO Result, const UAnchorComponentPICO* InAnchorComponent);

	UFUNCTION()
	void HandleCreateFailure(EResultPICO Result);

	/** 请求创建真实锚点（服务可用才有意义；失败时本 Actor 降级为普通空 Actor） */
	void CreateAnchor();

	/** 空闲自毁定时器：字迹全没了且超过 IdleDestroyDelaySeconds 就销毁自己 */
	void CheckIdleDestroy();

	/** 进程级标志：锚点服务已请求过（失败时复位以允许下一张纸重试） */
	static bool bServiceLaunchAttempted;

	/** 生效的锚点组件（创建成功后由 PICO 异步动作自动挂到本 Actor 上，这里只做缓存引用） */
	UPROPERTY(Transient)
	TObjectPtr<UAnchorComponentPICO> AnchorComponent;

	UPROPERTY(Transient)
	TObjectPtr<ULaunchSpatialAnchorServicePICO_AsyncAction> LaunchAction;

	UPROPERTY(Transient)
	TObjectPtr<UCreateSpatialAnchorPICO_AsyncAction> CreateAction;

	/** 挂载的字迹（弱引用；字块销毁后自然失效，下次统计时清掉） */
	TArray<TWeakObjectPtr<UCalliGlyphComponent>> AttachedGlyphs;

	/** 空闲自毁时长（秒），InitializeAt 时由上层传入 */
	float IdleDestroyDelaySeconds = 60.0f;

	/** 创建时间（世界秒） */
	float CreationTimeSeconds = 0.0f;

	/** 最近一次「还有字迹挂着」的时间（世界秒）；创建时初始化为创建时间 */
	float LastGlyphActivitySeconds = 0.0f;

	bool bCreatePending = false;

	FTimerHandle IdleCheckTimerHandle;
};
