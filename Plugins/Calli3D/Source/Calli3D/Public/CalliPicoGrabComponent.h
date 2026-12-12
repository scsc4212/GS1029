// 书法 3D 化插件：基于 PICO 手部追踪的捏合抓取

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "InputCoreTypes.h"
#include "CalliPicoGrabComponent.generated.h"

class UBoxComponent;
class UCalliGlyphComponent;
class USceneComponent;

/**
 * 用 PICO 手部追踪关节实现的「捏合抓取」组件。
 *
 * 不依赖任何抓取插件，直接按手部关节判定：
 *  - 每帧读取左右手 26 个关节（世界坐标，cm）；
 *  - 拇指尖与食指尖距离 < PinchStartDistanceCm 视为捏合，> PinchReleaseDistanceCm 松开（滞回）；
 *  - 捏合点在字块代理盒内 → 抓住；抓住后按「Attach 到食指尖」跟随：字块真正 AttachToComponent
 *    到每帧更新的手部锚点场景组件上，锚点位置 = 食指尖（保持抓取瞬间相对食指尖的偏移，
 *    手平移字块平移，手旋转字块绕食指尖同角度旋转，bFollowHandRotation 可关，
 *    可用 SetRotationLock 冻结朝向），松手 KeepWorld 挂回原父组件；
 *  - 单手抓着时第二只手也捏合 → 进入双手模式：按两指间距比例做均匀缩放，字块跟随双手中点
 *    （副手已经在抓别的字块时不进入：两手各拿一个字靠近不能算双手缩放）；
 *  - 缩放只改被操作字块自身，不改共用的手部锚点，避免同手的其它字块被连带缩放；
 *  - 松开一只手退回单手握持，缩放保持；两端都松开才真正释放；
 *  - 支持锁定旋转（字迹比对时学生字块保持与模板一致的朝向）。
 */
UCLASS(ClassGroup = (Calli), meta = (BlueprintSpawnableComponent))
class CALLI3D_API UCalliPicoGrabComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UCalliPicoGrabComponent();

	virtual void BeginPlay() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType,
		FActorComponentTickFunction* ThisTickFunction) override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	/** 登记一个字块及其抓取代理盒（代理盒一般是字块的子组件） */
	void RegisterGlyph(UCalliGlyphComponent* Glyph, UBoxComponent* Collider);
	/** 注销字块；若正被抓着会先强制松开 */
	void UnregisterGlyph(UCalliGlyphComponent* Glyph);

	bool IsGrabbed(const UCalliGlyphComponent* Glyph) const;
	bool GetGrabbingHand(const UCalliGlyphComponent* Glyph, EControllerHand& OutHand) const;
	UBoxComponent* GetCollider(const UCalliGlyphComponent* Glyph) const;

	/** 强制松开某个字块（手仍保持捏合状态） */
	void ForceRelease(UCalliGlyphComponent* Glyph);
	/** 强制松开全部字块 */
	void ForceReleaseAll();

	/** 锁定/解锁字块旋转：锁定时保持调用瞬间的世界朝向 */
	void SetRotationLock(const UCalliGlyphComponent* Glyph, bool bLocked);
	bool IsRotationLocked(const UCalliGlyphComponent* Glyph) const;

	// ---- 静态手部查询（供其它 Actor 复用，不依赖本组件实例） ----

	/** 确保 PICO 手部追踪已启动（幂等） */
	static void EnsurePicoHandTracking();
	/** 刷新一帧手部关节数据，返回是否成功 */
	static bool UpdatePicoHandTracking();
	/** 取某只手的拇指尖/食指尖世界坐标（cm）；失败返回 false */
	static bool GetHandTips(EControllerHand Hand, FVector& OutThumbTip, FVector& OutIndexTip);

	/** 取某只手的掌心世界坐标（cm），用于「近处贴墙」的手掌射线；失败返回 false */
	static bool GetHandPalm(EControllerHand Hand, FVector& OutPalm);

	/** EHandKeypoint 里的关节下标（与 OpenXR 一致） */
	static constexpr int32 PalmJoint = 0;
	static constexpr int32 ThumbTipJoint = 5;
	static constexpr int32 IndexTipJoint = 10;

	/**
	 * 双手缩放的绝对尺寸下限：相对字块原始尺寸（登记时的 scale，通常为 1）。
	 * 当前需求 = 只允许放大不许缩小，所以下限 1.0。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab",
		meta = (ClampMin = "0.1", ClampMax = "1.0"))
	float MinScaleRatio = 1.0f;

	/** 双手缩放的绝对尺寸上限：相对字块原始尺寸，当前需求 1.5（放大到 1.5 倍封顶） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab",
		meta = (ClampMin = "1.0", ClampMax = "5.0"))
	float MaxScaleRatio = 1.5f;

	/**
	 * 拾取判定时代理盒的外扩距离（厘米）：捏合点略偏出字块盒也能抓到。
	 * 薄字块+捏合点在指尖中间，经常刚好偏出盒沿导致「明明捏住了却抓不起来」，默认外扩 2cm。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab",
		meta = (ClampMin = "0.0", ClampMax = "10.0"))
	float GrabColliderPaddingCm = 2.0f;

	/**
	 * 开始捏合的拇指/食指指尖距离上限（厘米）：小于该值才算「捏住了」。
	 * 真机反馈张开约 4cm 仍判为捏合，阈值各下调 1cm；配合松开阈值 3.8 保持约 1.4cm 滞回。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab",
		meta = (ClampMin = "0.3", ClampMax = "10.0"))
	float PinchStartDistanceCm = 2.4f;

	/** 松开捏合的指尖距离下限（厘米），需大于 PinchStartDistanceCm（滞回） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab",
		meta = (ClampMin = "0.5", ClampMax = "15.0"))
	float PinchReleaseDistanceCm = 3.8f;

	/**
	 * 抓取后字块是否跟随手的旋转（Attach 语义）。
	 * 开启：手在抓取后转动多少，字块就绕捏合点转同样的角度（平移+旋转都跟手）。
	 * 关闭：只跟随平移、保持抓取瞬间的朝向（旧行为）。锁定旋转（SetRotationLock）优先于本开关。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab")
	bool bFollowHandRotation = true;

	/**
	 * 旋转跟随的平滑时间（秒）。0 = 完全实时（手抖会直接传给字块）；
	 * 真机反馈跟随偏钝，0.12 → 0.05：抖动过滤保留，但旋转基本实时跟上。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float GrabRotationSmoothingSeconds = 0.05f;

	/** 打印抓取/松手/旋转跟随的调试日志（Log 级；排查「只跟平移不跟旋转」时打开） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|Grab")
	bool bLogGrabDebug = true;

	/** 某只手当前是否处于捏合状态（带滞回）；点触判定用它区分「指点 vs 捏合意图」 */
	UFUNCTION(BlueprintPure, Category = "Calli|Grab")
	bool IsHandPinching(EControllerHand Hand) const
	{
		const FHandRuntime& Runtime = GetHandRuntime(Hand);
		return Runtime.bHasData && Runtime.bPinching;
	}

private:
	struct FGrabState
	{
		TWeakObjectPtr<UCalliGlyphComponent> Glyph;
		TWeakObjectPtr<UBoxComponent> Collider;
		/** 字块登记时的原始缩放（双手缩放的绝对限幅基准） */
		FVector BaseScale = FVector::OneVector;
		bool bGrabbed = false;
		EControllerHand Hand = EControllerHand::Left;
		bool bRotationLocked = false;
		FRotator LockedRotation = FRotator::ZeroRotator;
		/** 抓取瞬间：字块位置 - 食指尖，跟手时保持这个偏移（跟随点=食指尖，2026-12-11 起） */
		FVector GrabOffset = FVector::ZeroVector;

		// ---- Attach 式旋转跟随 ----
		/** 抓取瞬间的掌心世界旋转（作为「手旋转增量」的零点；与关节坐标系约定无关） */
		FQuat GrabStartHandRotation = FQuat::Identity;
		/** 抓取瞬间字块的世界旋转（增量旋转作用在它上面） */
		FQuat GrabStartGlyphRotation = FQuat::Identity;
		/** 平滑后的掌心世界旋转：先把它 slerp 到当前掌心，再算增量，避免手抖直接传到字块 */
		FQuat SmoothedHandRotation = FQuat::Identity;
		/** 调试日志节流计时（秒） */
		float DebugLogAccumSeconds = 0.0f;

		// ---- 双手缩放 ----
		bool bTwoHanded = false;
		EControllerHand SecondHand = EControllerHand::Right;
		/** 进入双手模式的瞬间：两指间距（cm），作为缩放基准 */
		float TwoHandStartDistanceCm = 1.0f;
		/** 进入双手模式的瞬间：字块缩放，作为缩放基准 */
		FVector TwoHandStartScale = FVector::OneVector;
		/** 进入双手模式瞬间：字块位置 - 双手中点 */
		FVector TwoHandMidOffset = FVector::ZeroVector;

		// ---- Attach 到手部锚点 ----
		/** 抓取瞬间字块的原挂接父组件（一般是纸面锚点 Actor 的根），松手时 KeepWorld 挂回去 */
		TWeakObjectPtr<USceneComponent> OriginalAttachParent;
		/** 本字块抓取期间挂接的手部锚点（每只手一个，见 HandAnchorLeft/HandAnchorRight） */
		TWeakObjectPtr<USceneComponent> HandAnchor;
	};

	struct FHandRuntime
	{
		bool bHasData = false;
		bool bPinching = false;
		FVector ThumbTip = FVector::ZeroVector;
		FVector IndexTip = FVector::ZeroVector;
		/** 掌心关节的世界旋转（PICO 插件已转到 UE 世界空间，可直接当手部姿态用） */
		FQuat PalmRotation = FQuat::Identity;
		/** 本帧是否拿到了关节旋转（拿不到时只做平移跟随，不做旋转跟随） */
		bool bHasRotation = false;
	};

	TArray<FGrabState> States;
	FHandRuntime LeftHand;
	FHandRuntime RightHand;

	/**
	 * 左右手各一个「手部锚点」场景组件（挂在 Owner Actor 根组件下）。
	 * 抓取期间字块真正 AttachToComponent 到对应锚点上：锚点每帧用最新关节数据
	 * SetWorldLocationAndRotation，字块作为子组件随之更新（Attach 语义，松手挂回原父组件）。
	 * 相比旧版每帧直接 SetWorldLocationAndRotation 字块，挂接后纸面锚点等其它系统
	 * 不会再和抓取逻辑抢写同一个字块的变换（跟手性问题的来源之一）。
	 */
	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> HandAnchorLeft = nullptr;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> HandAnchorRight = nullptr;

	bool bHandTrackingStarted = false;
	bool bWarnedTracking = false;
	bool bWarnedNoRotation = false;
	float RetryTrackingSeconds = 0.0f;

	/** 关节位置 + 关节旋转一起取；返回是否可用 */
	static bool GetHandData(EControllerHand Hand, TArray<FVector>& OutPositions, TArray<FQuat>& OutRotations);
	static bool GetHandPositions(EControllerHand Hand, TArray<FVector>& OutPositions);
	static bool IsPointInsideCollider(const UBoxComponent* Collider, const FVector& WorldPoint,
		float PaddingCm = 0.0f);
	/**
	 * 某只手是否正抓着别的字块（ExceptGlyph 之外）。
	 * 双手缩放的互斥条件：两只手各抓一个字块再靠近时，副手的捏合点会落进对方字块的代理盒，
	 * 只按几何判定会误进双手缩放——有这条就不允许。
	 */
	bool IsHandHoldingOtherGlyph(EControllerHand Hand, const UCalliGlyphComponent* ExceptGlyph) const;
	/** 捏合点是否贴着字块本体：各轴 ≤ 1.2 倍字块包围盒半长（最薄方向至少留 1.2cm） */
	static bool IsPointNearGlyphBody(const UCalliGlyphComponent* Glyph, const FVector& WorldPoint);

	FGrabState* FindState(const UCalliGlyphComponent* Glyph);
	const FGrabState* FindState(const UCalliGlyphComponent* Glyph) const;
	FHandRuntime& GetHandRuntime(EControllerHand Hand);
	const FHandRuntime& GetHandRuntime(EControllerHand Hand) const;
	static FVector GetPinchPoint(const FHandRuntime& Runtime);

	void StartTrackingIfNeeded(float DeltaSeconds);
	/** 取/建某只手的手部锚点（挂在 Owner Actor 根组件下）；Owner 没有根组件时返回 nullptr */
	USceneComponent* GetOrCreateHandAnchor(EControllerHand Hand);
	/** 抓取期间把「期望的字块世界位姿」写到手部锚点（字块 Attach 在锚点上跟随）；没有锚点时退回直接写字块 */
	void ApplyGrabbedTransform(FGrabState& State, const FTransform& DesiredWorld);
	/** 松手：把字块从手部锚点 KeepWorld 挂回抓取前的父组件 */
	void DetachFromHandAnchor(FGrabState& State);
	/** 只更新某只手的运行时数据（位置 / 旋转 / 捏合滞回），不做抓取判定 */
	void UpdateHandState(EControllerHand Hand, bool bDataValid,
		const TArray<FVector>& Positions, const TArray<FQuat>& Rotations);
	/** 把字块锚定到某只手上：记录抓取瞬间的偏移与旋转基准（单手跟手用） */
	void AnchorToHand(FGrabState& State, EControllerHand Hand);
	/** 推进一个字块的抓取 / 单手握持 / 双手缩放 */
	void TickGrabState(FGrabState& State, float DeltaSeconds);
	void ReleaseHand(EControllerHand Hand);
};
