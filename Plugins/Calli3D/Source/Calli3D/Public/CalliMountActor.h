// 书法 3D 化插件：纸张作品 Actor
//
// 一张纸 = 一个空间锚点 + 一张有厚度的纸 + 纸面上的 N 条平面墨迹 +（按需）弹起的 3D 字。
//
// 关键设计：
//   - 墙上/手里显示的「平面墨迹」和「弹起的 3D 字」来自**同一份** FCalliStickerRecord；
//     虚拟纸完全不走相机采集 / 纸面求解 / 墨迹分割，只做注视命中 + 网格重建。
//   - 姿态约定与 ACalliStickerActor 一致：局部 +X = 纸面外法线（朝观者），Y = 右，Z = 上。
//   - 虚拟纸不需要相机识别：摘下后默认不可编辑，点纸上的「编辑」后，
//     注视某个还没弹起的字迹才会高亮；
//     高亮期间右手捏合并保持 GlyphPinchHoldSeconds 秒，进度环填满后直接把该字弹成 3D。
//     松手或视线移开立即取消；一次生成后必须先松开右手，才能开始下一笔。

#pragma once

#include "CoreMinimal.h"
#include "CalliMountTypes.h"
#include "GameFramework/Actor.h"
#include "PICO_AnchorComponent.h"
#include "CalliMountActor.generated.h"

class UCalliGlyphComponent;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UProceduralMeshComponent;
class USceneComponent;
class UTexture2D;

/** 纸面上一个字的运行时视觉：平面墨迹 quad +（按需创建的）3D 字块 */
USTRUCT()
struct FCalliPaperGlyphVisual
{
	GENERATED_BODY()

	/** 纸面上的平面墨迹 quad */
	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> InkQuad;

	/** 墨迹贴图（RGB=墨色，A=密度） */
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> InkTexture;

	/** 墨迹材质实例（带 ImageTex） */
	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> InkMaterial;

	/** 弹起后的 3D 字块（第一次 RevealGlyph3D 时创建） */
	UPROPERTY(Transient)
	TObjectPtr<UCalliGlyphComponent> Glyph3D;

	/** 是否已经弹成 3D（true 时平面墨迹隐藏） */
	bool bRevealed = false;

	/** 弹出后无操作计时（秒）：达到 AutoRestickSeconds 后自动压回平面 */
	float RevealIdleSeconds = 0.0f;

	/** 弹起动画：<0 = 没在播 */
	float PopElapsed = -1.0f;
	float PopDuration = 1.0f;
	FVector PopStartLocation = FVector::ZeroVector;
	FVector PopTargetLocation = FVector::ZeroVector;
	FQuat PopStartRotation = FQuat::Identity;
	FQuat PopTargetRotation = FQuat::Identity;
	FVector PopBaseScale = FVector::OneVector;
	float PopStartThicknessFactor = 0.45f;
};

UCLASS(BlueprintType, Blueprintable)
class CALLI3D_API ACalliMountActor : public AActor
{
	GENERATED_BODY()

	/** 墙面整张纸抓取的内部阶段 */
	enum class EWallGrabPhase : uint8
	{
		/** 没在抓 */
		None,
		/** 已捏合，等待 GrabLockSeconds 后锁定 */
		Locking,
		/** 已锁定：可沿墙微调 / 外拉预览 / 外拉揭下 */
		Dragging
	};

public:
	ACalliMountActor();

	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

	// ==================================================================
	// 初始化 / 存档
	// ==================================================================

	/**
	 * 用一条纸张记录初始化视觉。
	 * @param InPaperMaterial 纸张材质（贴图参数 ImageTex）；nullptr = 用记录里的路径 / 默认材质
	 * @param InInkMaterial   墨迹材质（贴图参数 ImageTex）；nullptr = 默认材质
	 */
	void InitFromRecord(const FCalliPaperRecord& InRecord, UMaterialInterface* InPaperMaterial,
		UMaterialInterface* InInkMaterial);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	FCalliPaperRecord GetRecordCopy() const { return Record; }

	const FCalliPaperRecord& GetRecord() const { return Record; }

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	FGuid GetLocalId() const { return Record.LocalId; }

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	int32 GetGlyphCount() const { return Record.Glyphs.Num(); }

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	FVector2D GetPaperSizeCm() const { return Record.PaperSizeCm; }

	// ---- 空间锚点 ----

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	UAnchorComponentPICO* GetAnchorComponent() const { return AnchorComponent; }

	void SetAnchorComponent(UAnchorComponentPICO* InAnchorComponent);

	/** 锚点创建成功后回写 UUID（同时更新记录，存档即可带走） */
	void SetAnchorUuid(const FString& InAnchorUuid);

	/** 回写最近一次落位的世界变换（锚点加载失败时的视觉兜底） */
	void SetLastWorldTransform(const FTransform& InTransform);

	// ==================================================================
	// 状态 / 表现
	// ==================================================================

	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void SetState(ECalliMountState NewState);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	ECalliMountState GetState() const { return State; }

	/** 注视高亮：整张纸选中（墙上交互用） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void SetHighlighted(bool bNewHighlighted);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	bool IsHighlighted() const { return bHighlighted; }

	// ---- 墙面整张纸交互 ----

	/** 是否正在捏合抓纸（含 150ms 锁定前的阶段） */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张|墙面")
	bool IsWallGrabActive() const { return WallGrabPhase != EWallGrabPhase::None; }

	/** 是否已经过了 150ms 锁定，进入可拖动/可揭下的阶段 */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张|墙面")
	bool IsWallGrabLocked() const { return WallGrabPhase == EWallGrabPhase::Dragging; }

	/** 当前从墙面外拉的距离（厘米）；达到 PeelDetachDistanceCm 即揭下 */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张|墙面")
	float GetPeelDistanceCm() const { return PeelDistanceCm; }

	/** 摘下后是否被手拿着（false = 悬浮在眼前） */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张|墙面")
	bool IsCarryingInHand() const { return bCarryingInHand; }

	/** 盖章压印：整张纸从 StampScale 收到 1.0，带一点回弹 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void PlayStampAnim();

	/** 可编辑开关：只由编辑按钮控制（摘下后默认关闭，点「编辑」打开） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void SetEditingEnabled(bool bEnabled);

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	bool IsEditingEnabled() const { return bEditingEnabled; }

	/** 是否已点过「锁定」：锁定后才能拿起纸张挂回墙上 */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	bool IsPaperLocked() const { return bPaperLocked; }

	/** 纸张 + 纸面所有内容整体销毁（只销毁 Actor，不删存档；存档由子系统管） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void DestroyPaperVisual();

	// ==================================================================
	// 字迹
	// ==================================================================

	/** 往纸面上加一个字（位置用 UvCenter，大小用 Ink.SizeCm）；索引 = 追加后的下标 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	int32 AddGlyph(const FCalliPaperGlyph& Glyph);

	// ---- 手里 3D 字落到纸面（搬移式落纸） ----

	/** 这张纸此刻能否接收「手里拿着的 3D 字」：摘下悬浮、没被手提走、也没锁定 */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张|落纸")
	bool CanReceivePlacedGlyph() const;

	/**
	 * 尝试把手里的 3D 字吸附到纸面上。
	 * 判定：字中心投影落在纸面范围内，且位于纸面前方 MaxDistanceCm 以内。
	 * 吸附结果贴合纸面、保留字在纸面内的旋转，缩放不变。
	 *
	 * @param GlyphWorld     3D 字当前的世界位姿
	 * @param MaxDistanceCm  字中心到纸面的最大距离（厘米）
	 * @param OutSnapped     吸附后的世界位姿
	 * @return 命中这张纸时返回 true
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|落纸")
	bool TrySnapGlyphToPaper(const FTransform& GlyphWorld, float MaxDistanceCm, FTransform& OutSnapped) const;

	/**
	 * 把手里 3D 字落成纸面上的 2D 墨迹（搬移的落点端）。
	 *
	 * @param Ink           单字记录（扫描结果 MakeStickerRecord 的输出）
	 * @param GlyphWorld    3D 字当前的世界位姿（只用位置和纸面内旋转）
	 * @param NaturalScale  3D 字当前的缩放倍率（相对它生成时的原始大小；双手放大后 >1）
	 * @return 新字迹索引；不在这张纸上或记录非法时返回 INDEX_NONE
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|落纸")
	int32 PlaceGlyphFromWorld(const FCalliStickerRecord& Ink, const FTransform& GlyphWorld, float NaturalScale);

	/** 把一个字从纸面弹成 3D（重复调用无副作用） */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	bool RevealGlyph3D(int32 GlyphIndex);

	/** 收起一个字的 3D 字块，恢复平面墨迹 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void RestoreGlyph3D(int32 GlyphIndex);

	/** 收起全部 3D 字块 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	void RestoreAllGlyphs();

	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	bool IsGlyphRevealed(int32 GlyphIndex) const;

	/** 取某个字在纸面上的圆环（世界空间）；找不到返回 false */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	bool GetGlyphRing(int32 GlyphIndex, FVector& OutCenter, FVector& OutNormal,
		FVector& OutRight, FVector& OutUp, float& OutRadiusCm) const;

	/**
	 * 世界射线命中的字迹索引（只看还没弹成 3D 的平面墨迹）。
	 * @return INDEX_NONE = 没命中
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张")
	int32 FindGlyphByWorldRay(const FVector& Origin, const FVector& Direction) const;

	// ==================================================================
	// 注视输入
	// ==================================================================

	/**
	 * 外部喂注视射线（眼动/头部射线）。
	 * 默认 bUsePlayerCameraGaze = true 时用玩家相机；接 PICO 眼动后把它关掉，
	 * 每帧调用本函数即可。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|纸张|注视")
	void UpdateGazeRay(const FVector& Origin, const FVector& Direction);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|注视")
	bool bUsePlayerCameraGaze = true;

	// ==================================================================
	// 墙面交互参数（真实纸手的节奏：注视选中 -> 捏合锁定 -> 沿墙微调 / 外拉揭下）
	// ==================================================================

	/** 注视整张纸多久后高亮选中（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PaperSelectDwellSeconds = 0.3f;

	/** 选中后视线离开多久才取消高亮（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PaperSelectLoseGraceSeconds = 0.15f;

	/** 捏合后多久锁定拖动（秒）；锁定前松手视为取消 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float GrabLockSeconds = 0.15f;

	/** 捏合点离纸面注视点最远多少厘米仍算抓住这张纸 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float GrabMaxHandDistanceCm = 30.0f;

	/** 拇指-食指距离小于该值（厘米）判定为捏合 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PinchStartDistanceCm = 2.5f;

	/** 捏合后距离大于该值（厘米）判定为松开（滞回） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PinchReleaseDistanceCm = 3.5f;

	/** 外拉多少厘米开始出现纸角翘起预览 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PeelPreviewDistanceCm = 3.0f;

	/** 外拉多少厘米整张揭下 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PeelDetachDistanceCm = 8.0f;

	/** 纸角翘起预览的最大角度（度） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float PeelPreviewMaxAngleDeg = 14.0f;

	/** 摘下后悬浮在眼前多远（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float HeldDistanceCm = 55.0f;

	/** 悬浮纸跟随头部的平滑速度（越大越紧跟） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float HeldFollowSpeed = 10.0f;

	/** 手持纸注视墙面时，停留环填满所需时间（秒，仅作视觉提示） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float AttachDwellSeconds = 0.4f;

	/** 挂墙预览的墙面射线最远距离（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|墙面")
	float GhostTraceDistanceCm = 600.0f;

	// ---- 摘下后：纸下方三个悬浮按钮（编辑/锁定、整体销毁、放回作品库） ----

	/** 按钮圆盘半径（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float HeldButtonRadiusCm = 1.6f;

	/** 相邻按钮之间的间隙（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float HeldButtonSpacingCm = 1.0f;

	/** 按钮圆心到纸下边缘的距离（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float HeldButtonDropCm = 2.6f;

	/** 按钮悬浮在纸面前方的距离（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float HeldButtonSurfaceOffsetCm = 0.4f;

	/** 指尖离按钮平面多近算按下（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float ButtonPressDepthCm = 1.0f;

	/** 指尖退离按钮平面多远算松开（厘米，滞回） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float ButtonReleaseDepthCm = 2.0f;

	/** 按钮命中半径额外容差（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float ButtonHitMarginCm = 0.4f;

	/** 整体销毁的二次确认窗口（秒）；超时自动取消 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|悬浮按钮")
	float DestroyConfirmSeconds = 3.0f;

	// ==================================================================
	// 可调参数
	// ==================================================================

	/** 弹起时随机抬升的最小/最大高度（厘米）；与真实纸保持一致 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float GlyphLiftMinCm = 5.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float GlyphLiftMaxCm = 10.0f;

	/** 弹起动画时长（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float GlyphPopSeconds = 1.0f;

	/** 弹起起始厚度系数（0.45 = 先压成薄片再立起来） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float GlyphPopStartThickness = 0.45f;

	/** 弹起起始倾斜角度（度） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float GlyphPopTiltDeg = 6.0f;

	/** 注视高亮后，右手捏合需要保持多少秒才把字迹生成 3D */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起",
		meta = (ClampMin = "0.1"))
	float GlyphPinchHoldSeconds = 2.0f;

	/** 弹出后多久无操作自动压回平面 2D（秒，与贴纸的自动回贴一致；<=0 不自动回贴） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float AutoRestickSeconds = 10.0f;

	/** 注视圆环比字迹外接圆大多少（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|弹起")
	float GlyphEdgeMarginCm = 0.4f;

	/** 平面墨迹离纸面的抬升（厘米），避免 z-fighting */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|表现")
	float InkSurfaceOffsetCm = 0.03f;

	/** 盖章起始缩放 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|表现")
	float StampScale = 1.22f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|表现")
	float StampDuration = 0.30f;

	/** 材质里的贴图参数名 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli|纸张|表现")
	FName InkTextureParam = TEXT("ImageTex");

protected:
	void BuildPaperTexture();
	void BuildPaperMesh();
	void BuildHighlightMesh();
	void BuildGlyphVisuals();
	void BuildGlyphVisual(int32 GlyphIndex);

	/** 取（必要时创建）某个字的 3D 字块组件与网格 */
	bool EnsureGlyph3D(int32 GlyphIndex);
	void UpdateGlyphPop(float DeltaSeconds);
	void UpdatePaperStamp(float DeltaSeconds);

	/** 由「表面位置 + 法线 + 上方向提示」构造纸张姿态（与贴纸完全一致） */
	UFUNCTION(BlueprintPure, Category = "Calli|纸张")
	static FTransform MakeSurfaceTransform(const FVector& SurfaceLocation, const FVector& SurfaceNormal,
		const FVector& UpHint);

	/** 把字迹中心的纸面局部坐标算出来 */
	void GetGlyphLocalPlacement(int32 GlyphIndex, FVector& OutCenter, float& OutHalfW,
		float& OutHalfH, float& OutRollDeg) const;

	UMaterialInstanceDynamic* CreateTextureMaterial(UTexture2D* Texture, UMaterialInterface* Parent,
		const TCHAR* DebugName);

	/** 当前注视射线（本帧） */
	bool GetCurrentGazeRay(FVector& OutOrigin, FVector& OutDirection) const;

	// ---- 单字编辑：注视高亮 + 右手捏合确认生成 3D ----

	/** 摘下后的单字编辑：视线命中即高亮；右手捏合保持 GlyphPinchHoldSeconds 秒后生成 3D */
	void UpdateGlyphEditInteraction(float DeltaSeconds);

	/** 设置当前注视高亮的字迹（INDEX_NONE = 取消高亮，无计时） */
	void SetHighlightedGlyph(int32 GlyphIndex);

	/** 围绕某个字迹重建高亮外框 */
	void BuildGlyphHighlightMesh(int32 GlyphIndex);

	/** 取消进行中的捏合确认并收起进度环 */
	void CancelGlyphPinchConfirm();

	/** 懒创建高亮框 / 进度环组件与材质 */
	void EnsureGlyphOverlayVisuals();

	/** 重建字迹外圈的捏合进度环（Progress 0..1） */
	void BuildGlyphConfirmRingMesh(int32 GlyphIndex, float Progress);

	void SetGlyphConfirmRingVisible(bool bVisible);

	// ---- 墙面整张纸交互 ----

	/** 墙上：注视选中 / 捏合锁定 / 沿墙微调 / 外拉预览与揭下 */
	void UpdateMountedInteraction(float DeltaSeconds);

	/** 摘下后：悬浮眼前或被手拿着；拿纸看墙可挂回 */
	void UpdateHeldInteraction(float DeltaSeconds);

	void UpdateHeldFloating(float DeltaSeconds);
	void UpdateHeldCarrying(float DeltaSeconds);
	void UpdateHandPinchStates();

	/** 射线打到纸面：OutHit 世界坐标，OutLocalHit 纸面局部坐标 */
	bool RaycastPaperPlane(const FVector& Origin, const FVector& Direction,
		FVector& OutHit, FVector& OutLocalHit) const;

	/** 视线找墙面（忽略本 Actor），OutNormal 朝观者 */
	bool RaycastWall(const FVector& Origin, const FVector& Direction,
		FVector& OutHit, FVector& OutNormal) const;

	void StartWallGrab(int32 HandIndex, const FVector& PinchPoint, float LocalHitZ);
	void TickWallGrab(float DeltaSeconds);
	void FinishWallGrab(bool bDetach);

	/** 纸角翘起预览：按抓取点在上半/下半选择铰链边 */
	void ApplyPeelPreview(float OutwardCm, float LocalHitZ);
	void ResetPeelPreview();

	void StartCarryingInHand(int32 HandIndex, const FVector& PinchPoint);
	void FinishCarryingInHand(bool bAttach);

	/** 挂墙半透明预览 + 中心停留环 */
	void EnsureGhostVisuals();
	void UpdateAttachGhost(float DeltaSeconds);
	void HideAttachGhost();
	void AttachPaperToGhost();
	void BuildGhostRingMesh(float Progress);

	/** 手部捏合点（两手拇指/食指中点）；没有追踪数据时返回 false */
	bool GetHandPinchPoint(int32 HandIndex, FVector& OutPoint) const;

	// ---- 摘下后：纸下方三个悬浮按钮（编辑/锁定、整体销毁、放回作品库） ----

	/** 纸悬浮时显示三个按钮；被手拿着 / 挂回墙上 / 待销毁时隐藏 */
	void UpdateHeldButtons(float DeltaSeconds);

	/** 懒创建按钮网格与材质 */
	void EnsureHeldButtonVisuals();

	/** 销毁按钮的二次确认进度环 */
	void BuildDestroyConfirmRing(float Progress);

	/** 指尖是否落在某个按钮的圆盘范围内；OutDepthCm = 到按钮平面的有符号深度 */
	bool HitTestHeldButton(int32 ButtonIndex, const FVector& FingerTip, float& OutDepthCm) const;

	/** 右手食指指尖（关节 10）与关节 8 的世界位置 */
	bool GetRightIndexPoke(FVector& OutTip, FVector& OutJoint8) const;

	/** 按钮圆心在世界空间的位置 */
	FVector GetHeldButtonCenter(int32 ButtonIndex) const;

	void SetHeldButtonsVisible(bool bVisible);
	void HandleHeldButtonPressed(int32 ButtonIndex);

	/** 刷新「编辑/锁定」按钮的底色与图标（铅笔 = 可进入编辑，挂锁 = 编辑中/已锁定） */
	void RefreshEditButtonVisual();

	// ---- 组件 ----
	UPROPERTY(VisibleAnywhere, Category = "Calli|纸张")
	TObjectPtr<USceneComponent> SceneRoot;

	/** 盖章动画缩放的根（纸 + 所有字迹一起缩） */
	UPROPERTY(VisibleAnywhere, Category = "Calli|纸张")
	TObjectPtr<USceneComponent> ContentRoot;

	UPROPERTY(VisibleAnywhere, Category = "Calli|纸张")
	TObjectPtr<UProceduralMeshComponent> PaperMesh;

	UPROPERTY(VisibleAnywhere, Category = "Calli|纸张")
	TObjectPtr<UProceduralMeshComponent> HighlightMesh;

	/** 平面墨迹的父节点 */
	UPROPERTY(VisibleAnywhere, Category = "Calli|纸张")
	TObjectPtr<USceneComponent> GlyphRoot;

	// ---- 材质 / 贴图 ----
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> PaperTexture;

	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> HighlightTexture;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> PaperMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> HighlightMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> PaperMaterialParent;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> InkMaterialParent;

	// ---- 数据 ----
	UPROPERTY(Transient)
	FCalliPaperRecord Record;

	UPROPERTY(Transient)
	TArray<FCalliPaperGlyphVisual> GlyphVisuals;

	UPROPERTY(Transient)
	TObjectPtr<UAnchorComponentPICO> AnchorComponent;

	// ---- 运行时状态 ----
	ECalliMountState State = ECalliMountState::Mounted;
	bool bHighlighted = false;
	bool bEditingEnabled = false;
	/** 已锁定：不能再编辑，可以拿起纸张挂回墙上 */
	bool bPaperLocked = false;
	bool bInitialized = false;

	float StampElapsed = -1.0f;

	// ---- 外部喂入的注视 ----
	FVector LastGazeOrigin = FVector::ZeroVector;
	FVector LastGazeDirection = FVector::ForwardVector;
	bool bHasGazeOverride = false;

	// ---- 墙面整张纸交互 ----
	EWallGrabPhase WallGrabPhase = EWallGrabPhase::None;
	int32 ActiveHandIndex = INDEX_NONE;
	int32 CarryingHandIndex = INDEX_NONE;
	float WallGrabElapsed = 0.0f;
	FVector GrabStartPinch = FVector::ZeroVector;
	FVector GrabStartLocation = FVector::ZeroVector;
	FVector GrabPaperRight = FVector::ZeroVector;
	FVector GrabPaperUp = FVector::ZeroVector;
	FVector GrabPaperNormal = FVector::ForwardVector;
	float GrabLocalHitZ = 0.0f;
	float PaperSelectDwell = 0.0f;
	float PaperSelectLost = 0.0f;
	float PeelDistanceCm = 0.0f;
	FVector LastPaperGazeHit = FVector::ZeroVector;
	bool bHasLastPaperGazeHit = false;

	/** 手部捏合状态（0 = 左，1 = 右） */
	bool bHandPinch[2] = { false, false };
	bool bHandPinchKnown[2] = { false, false };
	bool bHandPinchStarted[2] = { false, false };
	FVector HandPinchPointCache[2] = { FVector::ZeroVector, FVector::ZeroVector };

	/** 摘下后是否被手拿着 */
	bool bCarryingInHand = false;
	FVector CarryOffset = FVector::ZeroVector;

	// ---- 挂墙预览 ----
	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> GhostPaperMesh;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> GhostRingMesh;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> GhostMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> GhostRingMID;

	bool bGhostActive = false;
	float GhostDwellSeconds = 0.0f;
	FTransform GhostTransform = FTransform::Identity;
	float GhostRingBuiltProgress = -1.0f;

	// ---- 纸下方悬浮按钮 ----
	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> DestroyButtonDisc;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> DestroyButtonIcon;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> DestroyButtonRing;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> LibraryButtonDisc;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> LibraryButtonIcon;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> EditButtonDisc;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> EditButtonPencilIcon;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> EditButtonLockIcon;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> EditButtonMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> DestroyButtonMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> LibraryButtonMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> ButtonIconMID;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> DestroyRingMID;

	bool bHeldButtonsBuilt = false;
	bool bHeldButtonsVisible = false;

	/** 每个按钮的按压状态（0 = 销毁，1 = 作品库，2 = 编辑/锁定），用于按下/退离滞回 */
	bool bButtonPressed[3] = { false, false, false };

	float DestroyConfirmRemaining = 0.0f;
	float DestroyRingBuiltProgress = -1.0f;

	/** 已经请求销毁/归档，等待异步移除完成 */
	bool bPendingRemoval = false;

	// ---- 单字编辑：注视高亮 + 右手捏合确认 ----

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> GlyphHighlightMesh;

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> GlyphConfirmRingMesh;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> GlyphConfirmRingMID;

	/** 当前注视高亮的字迹（INDEX_NONE = 没有） */
	int32 HighlightedGlyphIndex = INDEX_NONE;

	/** 正在捏合确认的字迹（INDEX_NONE = 没在确认） */
	int32 PinchConfirmGlyphIndex = INDEX_NONE;

	/** 本次捏合确认已保持的秒数 */
	float PinchConfirmElapsed = 0.0f;

	/** 刚生成过一个字，必须先松开右手才能开始下一笔 */
	bool bWaitPinchRelease = false;
};
