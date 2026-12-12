// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Engine/HitResult.h"
#include "Engine/TimerHandle.h"
#include "InputCoreTypes.h"
#include "PICO_CameraFunctionLibrary.h"
#include "PICO_HandTrackingFunctionLibrary.h"
#include "Calli3DTypes.h"
#include "CalliStereoPaperSolver.h"
#include "CalliCameraTestActor.generated.h"

class ACalliScanActor;
class APawn;
class AText3DActor;
class UBoxComponent;
class UCalliGlyphComponent;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UNiagaraComponent;
class UNiagaraSystem;
class UPrimitiveComponent;
class UProceduralMeshComponent;
class USoundBase;
struct FHitResult;

/** 提交读回瞬间抓到的单目快照（位姿 + 内参 + 时间戳），等 GPU 数据回来时用来还原几何 */
struct FCalliEyeCapture
{
	bool bValid = false;
	FVector Position = FVector::ZeroVector;
	FQuat Rotation = FQuat::Identity;
	FVector2D FocalLength = FVector2D(1.0f, 1.0f);
	FVector2D PrincipalPoint = FVector2D(0.0f, 0.0f);
	FVector2D CameraFOV = FVector2D::ZeroVector;
	double TimestampSeconds = 0.0;

	// 诊断用：相机相对头部的偏移拆解（头部本地系，cm）
	FVector HeadPosition = FVector::ZeroVector;
	FQuat HeadRotation = FQuat::Identity;
	FVector RawLocalPos = FVector::ZeroVector;
	FVector FixedLocalPos = FVector::ZeroVector;
	FQuat RawLocalRot = FQuat::Identity;
};

/** 逐字扫描会话的推进阶段（M5/M6 状态机，只在本 Actor 内部用） */
enum class ECalliScanPhase : uint8
{
	/** 空闲：等下一次抓帧的间隔（玩家换角度看纸的时间就靠这一段） */
	Idle,
	/** 已提交读回 / 正在求解纸面（由 PollReadback 推进） */
	Capturing,
	/** 识别在后台跑，等 ScanActor->IsScanReady() 后做逐字达标判定 */
	Analyzing,
	/** 逐帧生成已经达标的字块（M6：分摊到多帧，不卡主线程） */
	Generating
};

/**
 * 注视来源。
 * EyeTracking 是默认：直接使用 PICO 眼动追踪给出的注视射线。
 * 眼动数据不可用（眨眼/遮挡/低置信度）时会暂停「注视停留触发」并隐藏准星；
 * 纸面标定等内部计算则会短暂退回头部正前方，避免整条链路停摆。
 */
UENUM(BlueprintType)
enum class ECalliGazeSource : uint8
{
	/** 头部正前方（相机朝向） */
	HeadCenter UMETA(DisplayName = "头部正前方"),
	/** 眼动追踪（OpenXR eye gaze），默认 */
	EyeTracking UMETA(DisplayName = "眼动追踪（默认）")
};

/** 一个刚生成的 3D 字块「从纸面弹到目标高度」的动画状态 */
struct FCalliRisingGlyph
{
	TWeakObjectPtr<UCalliGlyphComponent> Glyph;
	/** 起点：贴纸面 */
	FVector StartWorld = FVector::ZeroVector;
	/** 终点：目标浮起高度 */
	FVector TargetWorld = FVector::ZeroVector;
	/** 弹出方向（-纸面法线，朝观者） */
	FVector LiftDirection = FVector::UpVector;
	/** 本次浮起距离（厘米） */
	float LiftCm = 0.0f;
	/** 生成时的姿态与缩放（动效结束后必须精确还原，抓取盒按它建） */
	FQuat BaseRotation = FQuat::Identity;
	FVector BaseScale = FVector::OneVector;
	/** 本次动效时长（秒） */
	float Duration = 1.5f;
	float Elapsed = 0.0f;
};

/** 一个已经落定的 3D 字块的失重漂浮状态（生成 / 浮起结束后登记，组件销毁后自动失效） */
struct FCalliFloatingGlyph
{
	TWeakObjectPtr<UCalliGlyphComponent> Glyph;
	/** 漂浮基准点：落定点 / 松手点；漂浮位移都相对它算 */
	FVector AnchorWorld = FVector::ZeroVector;
	/** 不摆动时的姿态基准 */
	FQuat BaseRotation = FQuat::Identity;
	/** 字块局部三轴，漂浮沿这三根轴做（纸贴墙时也不会往墙里漂） */
	FVector AxisX = FVector::ForwardVector;
	FVector AxisY = FVector::RightVector;
	FVector AxisZ = FVector::UpVector;
	/** 漂浮相位偏移（秒）：每个字错开一点，整页像同一阵风依次吹过 */
	float PhaseOffsetSeconds = 0.0f;
	/** 个人时间倍率（0.9~1.1）：让整页的字慢慢错拍，不会永远同步 */
	float TimeScale = 1.0f;
	/** 个人幅度倍率（0.88~1.12） */
	float AmplitudeScale = 1.0f;
	/** 漂浮是否已由指尖 hit 开启；默认关闭 = 完全静止 */
	bool bFloatEnabled = false;
	/** 平滑后的当前漂浮偏移（弹簧跟随，避免机械正弦感） */
	FVector SmoothedOffset = FVector::ZeroVector;
	/** 登记后累计秒数，用来把漂浮幅度从 0 渐入，避免一开启就跳一下 */
	float Elapsed = 0.0f;
	/** 上一帧是否被抓：用来识别「刚松手」并回到静止 */
	bool bWasGrabbed = false;
};

/** 一个 3D 字块的指尖触摸状态（命中判定用；每个字块一份） */
struct FCalliGlyphTouchState
{
	TWeakObjectPtr<UCalliGlyphComponent> Glyph;
	/** 命中体积：字块的抓取代理盒（QueryOnly + OverlapAll） */
	TWeakObjectPtr<UBoxComponent> HitBox;
	/** 本次接触是否已经触发过 hit（一次接触只触发一次） */
	bool bHitFiredThisContact = false;
	/** 指尖离开命中盒后的累积秒数，用来重新武装下一次 hit */
	float NoTouchSeconds = 0.0f;
};

/**
 * 指尖点触到 3D 字迹时触发（伸食指，不是捏合抓取）。
 * HitWorldLocation = 指尖碰撞球的世界位置；GlyphMaxSideCm = 字迹最长边（厘米）。
 */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FCalliGlyphFingertipHitSignature,
	FVector, HitWorldLocation,
	UCalliGlyphComponent*, Glyph,
	float, GlyphMaxSideCm);

/**
 * 字迹被一只手抓着、又被另一只手点触到时触发，代表即将销毁该字迹。
 * 蓝图里通常在这里播特效并调用 DestroyGlyph。
 */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FCalliGlyphAboutToDestroySignature,
	UCalliGlyphComponent*, Glyph);

/**
 * 指点式逐字 3D 化驱动 Actor（PICO OpenXR）。
 *
 * 一次完整流程：
 *   BP 调 StartCamera（相机唯一入口，C++ 不会自动开相机）→ 请求相机权限 → Play 左目/右目（常驻出图）
 *   → 注视停留：眼动追踪（默认）给出的视线落在纸面上并停留够久，就发起一次扫描
 *       → 抓一帧双目 → 求解真实纸面位姿 → 重采样成米制纸面图
 *       → ACalliScanActor 异步识别出这一页的字块
 *       → 只取「注视点所在、竖向没跑偏」的那一个字
 *       → 判这个字的视角质量（正对 / 距离 / mm 每像素 / 反差不达标就提示怎么调）
 *       → 达标就只 3D 化这一个字，然后本次识别自动结束
 *   → 想再识别就重新注视停留；视线不动也会重新识别同一个字
 *     （之前生成的字迹保持不动，不做去重）
 *
 * 3D 字迹交互：食指尖伸进字块触发 hit、捏合拾取拖动、双手拉近/推远做均匀缩放；
 * 字迹被一只手抓着、又被另一只手指尖点触时触发销毁事件。
 * 眼动数据不可用（眨眼/遮挡/低置信度）时暂停注视触发并隐藏准星。
 *
 * 使用方式：把本 Actor 拖进关卡（位置无关，扫描时自动把面板贴到真实纸面上），
 * 打包 Android + Vulkan 在 PICO 头显上运行；日志前缀 [CalliCam]。
 */

UCLASS(Blueprintable)
class ACalliCameraTestActor : public AActor
{
	GENERATED_BODY()

public:
	ACalliCameraTestActor();

	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Tick(float DeltaSeconds) override;

	/** 手动开始：相机唯一入口，只有 BP 调这里才会开相机/开实时识别（相机权限由蓝图先申请） */
	UFUNCTION(BlueprintCallable, Category = "CalliMR|A 启动")
	void StartCamera();

	/** 手动停止：停相机、清计时器（读回还没回来时也会安全放弃） */
	UFUNCTION(BlueprintCallable, Category = "CalliMR|A 启动")
	void StopCamera();

	// 应用生命周期完全由蓝图接管：蓝图在切后台/回前台事件里自行调用 StopCamera / StartCamera，
	// C++ 不再监听 FCoreDelegates，也不再自动停机或重建相机。

	// ==================================================================
	// 1 启动与流程
	// ==================================================================

	// ==================================================================
	// 2 相机参数
	// ==================================================================

	/**
	 * 请求的相机分辨率宽度（像素）。这里只是偏好值，实际会从设备支持列表里挑最接近的档位。
	 * 若识别太慢，可先降到 1024×576（同比例档位），不要为了提速去改识别阈值。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|2 相机参数", meta = (ClampMin = "1"))
	int32 RequestWidth = 1280;

	/** 请求的相机分辨率高度（像素）。与 RequestWidth 一起决定画面比例。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|2 相机参数", meta = (ClampMin = "1"))
	int32 RequestHeight = 960;

	/** 请求的最高帧率（帧/秒）。相机实际帧率可能更低，这里只限制上限。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|2 相机参数", meta = (ClampMin = "1", UIMax = "120"))
	int32 RequestMaxFramerate = 60;

	/**
	 * 相机刚 Play 之后等多少秒再取帧（单位秒）。
	 * 相机要流几帧纹理里才有真实画面；读得太早会拿到空帧/黑帧。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|2 相机参数",
		meta = (ClampMin = "0.0", UIMin = "0.0", UIMax = "5.0"))
	float CaptureWarmupSeconds = 0.6f;

	// ==================================================================
	// 3 触发与输入阻断
	//
	// 触发方式只有一种：注视停留（见 12 节）。不读任何手柄输入，也不需要指点头瞄准。
	// ==================================================================

	/**
	 * 是否阻断角色自身的移动输入（默认开）。
	 *
	 * 为什么必须阻断：XRPawn 把左摇杆 X 绑到了 IA_Move（蓝图里直接 TeleportTo）。Enhanced Input
	 * 的传送不走传统输入栈，PC->SetIgnoreMoveInput 拦不住；而传送会把整个虚拟追踪空间相对真实
	 * 房间平移，于是「贴在真纸上的面板」看起来就跟着摇杆漂走了（真机视频 1:16~1:20 的现象）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|3 触发")
	bool bBlockPawnLocomotionInput = true;

	// ==================================================================
	// 4 扫描与生成
	// ==================================================================

	/**
	 * 扫描结果面板（冻结画面 + 候选线框 + 3D 字块）离你眼睛的距离（厘米）。
	 * 默认 60cm：太近会进近裁剪面、太远看不清线框。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "10.0", UIMax = "300.0"))
	float PlaneDistanceCm = 60.0f;

	/**
	 * 面板的宽度（厘米），也就是「整张相机画面」映射到多大的物理宽度。
	 * 默认 30cm，接近一张竖放 A4 的宽度；只影响显示大小和框的世界尺寸，不影响识别。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "5.0", UIMax = "200.0"))
	float ScanPaperWidthCm = 30.0f;

	/**
	 * 是否把冻结的相机画面铺在纸面上（默认关）。
	 * 打开会整块盖住真纸、只剩相机截图，只适合调试「贴得准不准」。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bShowScanImage = false;

	/**
	 * 墨色先验：只保留黑 / 深灰墨迹，彩色分隔线、彩色标记按纸色屏蔽。默认开启。
	 * 判定只用同一幅图内部的相对色度（亮像素的彩度中位数作为纸色），
	 * 不依赖纸张颜色、字号或绝对像素尺寸；换纸/换字号不需要改参数。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bUseInkColorPrior = true;

	/**
	 * 彩色分隔线（朱丝栏红线/格线）的彩度容差，默认 0.035。
	 * 调小 → 抹得更狠（红线/木桌消失，但可能伤到暖墨边缘）；调大 → 更保守（线可能残留）。
	 * 只会作用于「比墨明显亮」的像素，暗墨本身不受影响。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.015", ClampMax = "0.15", EditCondition = "bUseInkColorPrior"))
	float MrInkChromaTolerance = 0.035f;

	/** 是否用双目同帧求解真实纸面位姿（关掉就退回「相机前方 PlaneDistanceCm 的虚拟面板」老路径） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bUseStereoCapture = true;

	/** 纸面求解是否使用重力先验：平放在桌面（法线竖直）和贴在墙上/画板上（法线水平）都支持；
	 *  只有斜靠、举在手里这类既不平也不竖的摆放需要关掉 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bUseGravityPrior = true;

	/**
	 * A1 纸掩膜硬裁剪：识别只采样「纸掩膜腐蚀后的凸包」内部，纸外像素填纸面平均色。
	 * 关掉 = A1 之前的行为（矩形四角伸到纸外的区域也会被识别），出问题时可以现场对比。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bUsePaperMaskClip = true;

	/**
	 * A1 纸候选打分：贴画面边/长宽比离谱/没有墨/面积占比不合理的候选降权。
	 * 关掉 = A1 之前的行为（直接取最大连通域），出问题时可以现场对比。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bPreferInnerPaper = true;

	/**
	 * 以墨为锚（默认开）：识别区域 = 墨点凸包，纸边不参与。
	 * 墨比周围暗是同一幅图内的相对关系，不受曝光/环境光/纸色影响。
	 * 关掉 = 退回「亮 + 低饱和」找纸的旧路径（真机上纸常比地板暗，光照一变就选错）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bUseInkAnchoredPaper = true;

	/**
	 * 识别区域 = 视野内**全部**墨迹（A 方案，默认开）。
	 *
	 * 关掉就退回「挑一块最像字的墨簇 + 合并相邻簇」：挑选本身每帧都在变，
	 * 实测纸面在 5.5~70.3cm 之间跳、字高中位数跟着跳 3 倍，尺寸判据时松时紧。
	 * 开了之后区域只由「玩家当前看到什么」决定 —— 大纸只看到一角也成立。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bUseAllInkRegion = true;

	/**
	 * A2 字迹性评分（默认开）：挑出最密的墨块之后再问一句「它像不像字」
	 * （填充率 / 长宽比 / 物理尺寸 / 连通块数）。关掉 = 只挑最密的墨块，用来做 A/B 对比。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bEnableGlyphnessFilter = true;

	// ========================================================================
	// 纸面求解的物理合理性范围（全部可在细节面板调，代码里不再写死）
	// 换纸张尺寸、换场景（桌面 ↔ 墙面）、换拍摄距离时只改这里，不用重编。
	// ========================================================================

	/**
	 * 重力先验是否「真的把法线扳正」（默认开）。
	 * 开：纸平放桌面时法线扳成世界下方、贴墙时抹掉世界 Up 分量，准星/字块才贴得住纸面。
	 * 关：只校验「倾角是否落在平放/贴墙区间」，法线保持双目自由解（排查「扳正反而贴不上」时用）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bSnapPaperNormalToGravity = true;

	/** 平放判据上限（度）：法线与世界下方夹角 ≤ 它 → 当作桌面平放。桌面场景常用 25~35 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "1.0", ClampMax = "60.0"))
	float PaperFlatMaxTiltDeg = 30.0f;

	/** 贴墙判据下限（度）：法线与世界下方夹角 ≥ 它 → 可能贴墙。建议与平放上限留 10~20° 间隔 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "10.0", ClampMax = "140.0"))
	float PaperVerticalMinTiltDeg = 60.0f;

	/** 贴墙判据上限（度）：超过它说明纸面已经朝上翻，既不在桌面也不在墙面 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "60.0", ClampMax = "179.0"))
	float PaperVerticalMaxTiltDeg = 120.0f;

	/**
	 * 平面到相机的允许距离（厘米）。太小是贴脸噪点，太大说明错配。
	 * 桌面场景 20~80 足够；墙面场景人可站到 1.1m，上限保留 120。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "5.0", ClampMax = "300.0"))
	float PaperMinPlaneDistanceCm = 15.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "10.0", ClampMax = "500.0"))
	float PaperMaxPlaneDistanceCm = 120.0f;

	/**
	 * 稠密视差搜索对应的最近/最远深度（厘米）。
	 * 视差窗口按这个范围换算：最近距离调小 → 搜索范围变大、变慢；远墙场景把最远距离调大。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "3.0", ClampMax = "100.0"))
	float PaperDisparityMinDepthCm = 12.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "10.0", ClampMax = "500.0"))
	float PaperDisparityMaxDepthCm = 110.0f;

	/** 进入 RANSAC 之前的原始深度粗筛（厘米）。应比上面的平面距离范围略宽，否则好点会被提前丢掉 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "3.0", ClampMax = "200.0"))
	float PaperMinRawDepthCm = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "10.0", ClampMax = "800.0"))
	float PaperMaxRawDepthCm = 130.0f;

	/**
	 * 解出的「纸/识别区域」边长允许范围（厘米）。
	 * 默认 8~75 覆盖 A4（21×29.7）到 A3；改成小本子场景时把下限降到 4~5。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "1.0", ClampMax = "200.0"))
	float PaperMinSizeCm = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "5.0", ClampMax = "500.0"))
	float PaperMaxSizeCm = 75.0f;

	/**
	 * 识别区域长宽比允许范围（短边/长边）。
	 * 墨锚模式（bUseInkAnchoredPaper=true，默认）用的是下面 PaperInkRegion* 那组；
	 * 只有关掉墨锚、按「整张纸轮廓」识别时才用这组。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.01", ClampMax = "1.0"))
	float PaperMinAspect = 0.3f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.1", ClampMax = "1.0"))
	float PaperMaxAspect = 3.0f;

	/** 墨锚模式下识别区域（= 写字块，不是整张纸）的边长下限（厘米）：一块字最小 2~3cm */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.5", ClampMax = "50.0"))
	float PaperInkRegionMinSizeCm = 2.0f;

	/** 墨锚模式下识别区域的长宽比允许范围（短边/长边）：一行字可能 1:6 以上，下限才会这么小 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.01", ClampMax = "1.0"))
	float PaperInkRegionMinAspect = 0.15f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.1", ClampMax = "1.0"))
	float PaperInkRegionMaxAspect = 6.0f;

	/**
	 * 重采样后落在画面内的像素比例下限。
	 * 低于它说明解出的平面把纸放到了视野外（角点/视差解错），这一帧应丢弃重扫。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.1", ClampMax = "1.0"))
	float PaperMinRectValidRatio = 0.55f;

	/**
	 * 识别区域视场上限的硬下限（厘米）。双目竖直视场窄，低头看 A4/A3 时纸的上下沿天然在画面外，
	 * 这条兜底保证「纸比视场大」不会被误判成假成功。假成功（框进地板解出 73×51cm）由 PaperMaxSizeCm 挡。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "5.0", ClampMax = "200.0"))
	float PaperMinViewportRegionCm = 40.0f;

	/** 视场上限的放大余量（0.10 = 放宽 10%），给斜视估计和相机模型误差留余量 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PaperViewportMarginRatio = 0.10f;

	/** 视线与纸面法线夹角的余弦下限（0.45 ≈ 63°）；斜得太狠时视场换算会放大到失真 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.05", ClampMax = "1.0"))
	float PaperMinViewCos = 0.45f;

	/** 双目/角点匹配的最低对齐分数；低于它认为这一帧没有可信平面 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.05", ClampMax = "0.95"))
	float PaperMinMatchScore = 0.35f;

	/** 粗掩膜（320 长边）里墨迹像素的最少数量；低于它认为画面里没拍到字 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "10", ClampMax = "5000"))
	int32 PaperMinInkSamples = 150;

	/**
	 * 稠密视差主路径也要求两目都有墨迹（默认开）。
	 * 关掉就退回旧行为：对准空白桌面也能靠几何量发布纸面（真机「没字的地方也识别成功」）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bRequireInkForPaperSolve = true;

	/** 两目墨迹互相关下限：≈0 说明两目没看到同一块纸，或掩膜全空 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "0.9"))
	float PaperMinMatchNCC = 0.15f;

	/** 两目墨迹覆盖率下限：左目墨点能投到右目画面内的比例 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PaperMinMatchCoverage = 0.20f;

	/**
	 * 平面内点中落在墨迹上的最低比例：手/桌沿/键盘也能拟合出低残差平面，
	 * 但它们不在墨迹掩膜上。纸面纹理的内点本来就比笔画多（PICO 实测只有 1%~7%），
	 * 所以默认只挡「完全没有墨」的平面；真机纸面跳到手腕/桌沿时可调到 0.15~0.3。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "0.9"))
	float PaperMinInkInlierRatio = 0.005f;

	/**
	 * 相机位置人工修正（cm，头部本地系：X 前 / Y 右 / Z 上），叠加在 PICO 外参算出的相机位置上。
	 * 用途：实机校准。戴着头显对准纸面，逐个轴向调节，直到准星贴住真实纸面；此时的读数就是
	 * 外参换算残余的真实偏差。只影响相机原点（即解算出的纸面位置），不影响基线和双目深度。
	 * 调整方式：先只调 X（前后），再调 Z（上下），最后调 Y（左右）；每次 1cm 左右。
	 * 影响效果：X 每增加 1，纸面沿视线方向远离玩家 1cm；反之靠近。
	 * 注意：关卡实例序列化过的值会覆盖这里的 C++ 默认值，改默认值前先确认细节面板里的实际值。
	 * 校准记录（PICO Space Pro）：基变换换算值 ≈(5.03,-3.25,-0.02) 时准星沉到纸面下方约 2cm；
	 * 2026-12-09 试验把前移基准硬编码退 2cm（等效 (3.03,-3.25,-0.02)），本参数默认归零。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	FVector PicoCameraPosOffsetLocal = FVector::ZeroVector;

	/**
	 * 深度自检：稠密视差深度与墨迹三角化深度的最大相对偏差（0.05 = 5%）。
	 * 超过就认为这一帧的平面尺度不可信，宁可不发布（否则准星/字迹整体浮空）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.01", ClampMax = "0.5"))
	float PaperMaxDepthDisagreementRatio = 0.05f;

	/**
	 * 是否把左右目原图 + 求解参数落盘到 Saved/CalliStereo/（默认开）。
	 *
	 * 三张 1280×960 的 PNG 编码 + 写盘约 400~500ms，但全部跑在后台线程，
	 * 不占游戏线程，所以开着也不会卡。调精度阶段建议保持开启：
	 * 每次抓帧都会留一组 <时间戳>_L.png / _R.png / _rect.png / _meta.txt。
	 *
	 * 注意磁盘占用：每帧约 3~5MB，扫描 10 分钟可能上 GB，测完记得清 Saved/CalliStereo。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bDumpStereoFrame = true;

	/**
	 * 自动白平衡：对「进入识别的矫正图」做灰世界白平衡（Gray-World），默认开。
	 *
	 * 作用：PICO Space Pro 透视相机白平衡严重偏色 —— 用户的手和桌子在相机图里被
	 * 渲染成青蓝色（实际接近肤色）。白平衡分别统计矫正图 R/G/B 三通道均值，把每个
	 * 通道按 overall_mean / channel_mean 等比缩放（clamp 0~255），把整体色偏拉回中性。
	 *
	 * 影响范围（同时起效，都发生在识别之前）：
	 * * 墨色提取：CalliScanActor 的「稳健墨色提取」（字框内最暗 5% 像素的中位 RGB）
	 *   发生在白平衡之后，拿到的是去色偏后的墨色 —— 3D 字块渲染颜色更接近真实墨色，
	 *   这是期望行为；
	 * * 掩膜与彩色屏蔽：IsColoredPixel（彩色笔迹/格线屏蔽）、纸色分割、Sauvola 掩膜
	 *   都吃去偏后的颜色。色偏不修正时黑墨会被认成"青蓝=彩色"而被屏蔽/漏判，
	 *   表现为一次识别生成好几个 3D 字迹；
	 * * 不影响纸面求解的几何部分（双目视差/NCC/平面拟合都在灰度域、白平衡之前完成）；
	 * * 不影响落盘 PNG：Saved/CalliStereo 的 _L/_R/_rect.png 是白平衡前的原始帧拷贝，
	 *   保持原始色偏方便对比。
	 *
	 * 何时关闭：Quest3 等相机白平衡正常的设备可以关掉（省掉两次全图像素遍历的开销，
	 * 对本来就没有色偏的图是近似恒等变换）。默认 true 面向 PICO。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bAutoWhiteBalance = true;

	/**
	 * 纸面校准：把解出来的纸面沿「指向观者」的法线整体抬起多少厘米。
	 *
	 * 2026-12-09 实机校准（PICO Space Pro）：解出的纸面恒定沉到真纸下方约 2cm（相机外参
	 * 换算残余），故默认 2.0——在 HandleStereoSolution 出口沿「指向观者」的法线统一抬起
	 * 求解结果，纸面缓存（准星）、扫描 Actor、识别圈、字块共用同一个抬升后的位姿。
	 * 残余偏差时在此微调：准星浮空 → 调小；沉进纸里 → 调大。上机无效先检查关卡是否
	 * 序列化了旧值（运行时会把 0 纠正回 2.0，详见 CalliCameraTestActor.cpp 初始化垫片）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "-5.0", ClampMax = "10.0", UIMin = "-2.0", UIMax = "6.0"))
	float PaperPlaneLiftCm = 2.0f;

	/**
	 * 字块最终浮在纸面上方的高度范围（厘米），每个字在 [Min, Max] 里随机取一个。
	 *
	 * 之所以要范围而不是固定值：同一个字被重复识别时，如果每次都停在同一高度，
	 * 两个一模一样的 3D 字会完全重叠、看起来像没反应；随机高度能让它们错开。
	 * 字块生成时先贴在纸面原位置，再用弹出动效升到这个高度。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "30.0", UIMax = "20.0"))
	float GlyphLiftMinCm = 5.0f;

	/** 字块浮起高度的上限（厘米），必须 ≥ GlyphLiftMinCm；两者相等 = 每次都停在同一高度 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "30.0", UIMax = "20.0"))
	float GlyphLiftMaxCm = 10.0f;

	/**
	 * 单个字块从纸面升到目标高度所需秒数（0 = 不做动画，直接出现在目标高度）。
	 * 只有关掉 bEnableGlyphPop 时才用这个时长；默认走 GlyphPopSeconds 的弹出动效。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", UIMax = "3.0"))
	float GlyphRiseSeconds = 1.5f;

	/** 生成时是否用「从纸面弹出来」的动效（关掉退回旧的匀速缓出上升） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bEnableGlyphPop = true;

	/** 弹出动效时长（秒）：位移 + 厚度生长 + 姿态回正共用这个时长 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.1", ClampMax = "4.0", UIMin = "0.5", UIMax = "2.5"))
	float GlyphPopSeconds = 1.0f;

	/** 弹出时的初始厚度比例（1 = 原厚度）：从小往大长，看起来像从纸面「挤」出来 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.05", ClampMax = "1.0"))
	float GlyphPopStartThickness = 0.45f;

	/** 弹出时的起始倾斜角（度），随动效回正 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.0", ClampMax = "30.0"))
	float GlyphPopTiltDeg = 6.0f;

	/**
	 * 是否把读回的图像上下翻转。
	 * 相机纹理的行序在不同平台可能相反：如果看到文字倒着，把这个勾上（需要重新打包）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bFlipImageVertically = false;

	/** 是否在关卡里没有 ScanActor 时自动生成一个（关掉则必须手动放一个 ACalliScanActor） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	bool bSpawnScanActorIfMissing = true;

	/**
	 * 指定使用的扫描 Actor（留空就从关卡里找第一个，找不到再自动生成）。
	 * 本 Actor 会接管它的显示参数（关掉指针交互、铺冻结画面、设纸张宽度）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	TObjectPtr<ACalliScanActor> ScanActorOverride = nullptr;

	// ==================================================================
	// 8 逐字生成
	// ==================================================================

	/**
	 * 每帧最多生成几个 3D 字块（M6）。
	 * 一个字块要建几千个三角面，一帧建太多会把主线程拖住；默认 1 个/帧最稳。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "1", ClampMax = "8"))
	int32 GlyphsPerFrame = 1;

	/** 识别成功生成3D字迹时播放，不赋值就不播放，建议短促提示音 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|4 扫描与生成")
	TObjectPtr<USoundBase> GlyphSuccessSound = nullptr;

	/**
	 * 单字达标：视线与该字方向的夹角余弦下限（0.72 ≈ 44°）。
	 * 1 = 完全正对纸面。真机实测：桌边俯视纸面时人眼姿态只有 0.72~0.85，
	 * 原来写 0.90 会让几乎全部候选都判「正对未达标」（2.log 实录）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "1.0"))
	float GlyphAcceptMinCos = 0.50f;

	/**
	 * 单字达标：重采样图的最大毫米/像素（越小 = 字在画面里越大、笔画越清楚）。
	 * 只和「同一帧解出来的物理比例」有关，不受环境亮度影响。
	 *
	 * 真机实测：这个值≈相机在这个距离上的地面分辨率，70cm 处就是 0.85~0.90，
	 * 原来写 0.60 等于要求玩家站到 45cm 以内 —— 2.log 里「正对着纸也 39 个候选全被拒」
	 * 就是这条卡住的。现在放宽到 0.95，真正的「太小了」由下面的像素下限和尺寸下限去挡。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.05", UIMax = "3.0"))
	float GlyphAcceptMaxMmPerPixel = 0.95f;

	/**
	 * 单字达标：框内墨迹相对背景的最小反差 (背景-最暗)/背景。
	 * 纯比值，和曝光/环境光无关；0.12 ≈ 墨迹比纸暗 12% 以上才算「真的写上了字」。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.0", ClampMax = "0.9", UIMin = "0.0", UIMax = "0.5"))
	float GlyphAcceptMinContrast = 0.12f;

	/**
	 * 单字达标：字块长边的绝对下限（厘米），只用来挡噪点/纸纹。
	 * 「是不是一个正常的字」由「字高中位数 × GlyphSizeRatioMinOfMedian」判定，
	 * 所以这里可以放到 0.6，让 1cm 左右的小字也能做（大纸小字场景）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.1", UIMax = "10.0"))
	float GlyphAcceptMinSizeCm = 0.6f;

	/** 单字达标：字块长边的物理尺寸上限（厘米）。太大 = 把整片字当成一个字，不该 3D 化。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "1.0", UIMax = "60.0"))
	float GlyphAcceptMaxSizeCm = 25.0f;

	/**
	 * 单字达标：字块长边至少多少像素。
	 * 物理尺寸靠纸面解算，而纸面尺寸每帧都会漂；像素数是「相机真的拍到了多少细节」，
	 * 更不容易被解算误差骗到。16px 以下建出来的网格基本是马赛克。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "4", UIMax = "200"))
	int32 GlyphAcceptMinLongSidePx = 16;

	/**
	 * 单字达标「是不是一个完整的字」①：长宽比上限（长边 / 短边）。
	 * 汉字大致是方块，单个笔画（横/竖/撇）或只截到一半的字会非常扁长。
	 * 3.0 能放过「一」「二」这种本来就扁的字，又能挡掉细长碎片。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "1.0", UIMax = "10.0"))
	float GlyphAcceptMaxAspect = 3.0f;

	/**
	 * 单字达标「是不是一个完整的字」②：框外紧邻一圈（外扩 12% 长边）的墨量占比上限。
	 *
	 * 为什么这样判：字块是「连通墨迹的外接框」。一个完整的字，框外应该是纸（留白）；
	 * 如果框外紧贴着还有大量墨，说明这一块是从更大的一团墨里切出来的 —— 也就是「半个字」。
	 * 纯比值，不受曝光影响。0.30 偏保守：竖排时相邻列的字也可能探进这一圈，
	 * 阈值太低会把正常的字也挡掉（表现就是「正对着也识别不出来」）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "0.6"))
	float GlyphAcceptMaxRingInk = 0.30f;

	/**
	 * 单字达标：字块长边 ≥ 「本帧字高中位数 × 这个系数」。
	 *
	 * 为什么基准从纸宽换成字高中位数：纸宽每帧都在漂（实测 6~57.8cm），
	 * 拿它做基准等于让阈值跟着漂；而同一页上的字大小是接近的，
	 * 一页字的中位高度是自洽的基准 —— 纸再大、只看到一角也成立。
	 * 0.45 用来挡「半个字 / 一截笔画」：它们通常只有正常字高的三到五成。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.05", ClampMax = "1.0", UIMin = "0.1", UIMax = "0.9"))
	float GlyphSizeRatioMinOfMedian = 0.45f;

	/**
	 * 单字达标：字块长边 ≤ 「本帧字高中位数 × 这个系数」。
	 * 用来挡掉「把两三个字并成一个大框」的候选（实录：20.3 / 13.8 / 12.7cm 的框）。
	 * 2.5 允许同一页里大小字混排（大字约是小字的两倍）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0.5", ClampMax = "10.0", UIMin = "1.0", UIMax = "4.0"))
	float GlyphSizeRatioMaxOfMedian = 2.5f;

	/**
	 * 单字达标：候选框离重采样图边界少于这么多像素 → 不做。
	 *
	 * 重采样图边缘是「纸掩膜边界 + 纸外填充」的位置：贴着边的候选十有八九被切过一半，
	 * 这就是「3D 字块只有半个字」的来源之一。判死不亏：同一张纸换个角度还能再做一次。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|8 逐字扫描会话",
		meta = (ClampMin = "0", UIMax = "40"))
	int32 GlyphAcceptBorderMarginPx = 3;

	// ==================================================================
	// 9 纸面区域（同一轮扫描尽量认同一张纸）
	// ==================================================================

	/**
	 * 纸掩膜向外扩多少厘米再用来做重采样裁剪。
	 *
	 * 原来 0.2：掩膜边界正好压在纸边，纸边上的字会被「纸外填充」抹掉一半，
	 * 剩下的那半截再被当成一个字 3D 化（真机录屏里「半个字」的直接画面证据）。
	 * 往外放宽到 0.6 之后，被抹掉的只剩纸外的桌子，字不会被切。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|9 纸面区域",
		meta = (ClampMin = "0.0", ClampMax = "3.0", UIMin = "0.0", UIMax = "1.5"))
	float PaperMaskDilateCmNew = 0.6f;

	/**
	 * 以墨为锚时，把「离字迹块不远」的墨簇也并进来（单位厘米）。
	 *
	 * 真机 2.log：同一张纸解出来的识别区域在 5.8~60.7cm 之间乱跳，
	 * 因为「字迹块」只选中了其中一列/一块。同一页的列间距只有 1~2cm，
	 * 2.5cm 的合并间距足以把它们并成一整页，又不会把远处的笔/桌边并进来。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|9 纸面区域",
		meta = (ClampMin = "0.0", ClampMax = "15.0", UIMin = "0.0", UIMax = "6.0"))
	float InkClusterMergeGapCm = 2.5f;

	/**
	 * 合并墨簇后，包围盒面积最多能涨到原来的几倍；超了就当并进了杂物，放弃合并。
	 * 1 页字并成一整页大约 1.5~2.5 倍；并到桌上的笔/手通常 4 倍以上。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|9 纸面区域",
		meta = (ClampMin = "1.0", ClampMax = "20.0", UIMin = "1.2", UIMax = "8.0"))
	float InkClusterMergeMaxAreaRatio = 4.0f;

	// ==================================================================
	// 10 字块面数（性能）
	// ==================================================================

	/**
	 * 动态识别字块的厚度倍数（透传给 ScanActor->GlyphReliefScale）。
	 * MR 实时字块与图片识别一致：总厚度 = 笔画宽 × ScanActor->MrGlyphThicknessRatio(1.0) × 本倍数。
	 * 1 = 默认（约等于笔画宽）；>1 更厚。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|10 字块面数",
		meta = (ClampMin = "0.3", ClampMax = "3.0", UIMin = "0.3", UIMax = "1.5"))
	float GlyphReliefScale = 1.0f;

	/**
	 * 单个字的三角面预算（小字档）。
	 * 混合浮雕按这个预算控制：轮廓点 ≈ 预算/8，内部采样点按步长自动增减；
	 * 超预算时自动加大内部步长（上限 3px），不会无限加面。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|10 字块面数",
		meta = (ClampMin = "64", ClampMax = "20000", UIMin = "500", UIMax = "5000"))
	int32 GlyphMeshTriangleBudget = 3000;

	/** 大字档：4000 面，内部步长会自动放大以保住这个上限 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|10 字块面数",
		meta = (ClampMin = "64", ClampMax = "20000", UIMin = "600", UIMax = "6000"))
	int32 GlyphMeshTriangleBudgetLarge = 4000;

	/** 超过这么多像素的字块算「大字」，用上面的高预算 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|10 字块面数",
		meta = (ClampMin = "16", ClampMax = "1024", UIMin = "48", UIMax = "400"))
	int32 GlyphMeshLargeLongSidePx = 120;

	// ==================================================================
	// 7 日志
	// ==================================================================

	/** 相机运行期间每隔多少秒打印一次状态（位姿/时间戳/内参）。设 0 = 不打印。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|7 日志",
		meta = (ClampMin = "0.0", UIMax = "10.0"))
	float StatusLogIntervalSeconds = 1.0f;

private:
	/** 单只 PICO 相机的运行时句柄与会话（定义见下方运行时对象区） */
	struct FCalliPicoEyeCamera;

	// ------------------------------------------------------------------
	// 流程
	// ------------------------------------------------------------------

	/** 启动左目相机（创建相机对象/纹理、建 RHI 资源、Play）。返回是否在播 */
	bool StartCameraInternal();

	/** 停左目相机 */
	void StopCameraInternal();

	/**
	 * 请求一次扫描。
	 * 相机没在播就现开，并等 CaptureWarmupSeconds 后取帧；已在播则立即取帧。
	 */
	void RequestScan(const FString& Reason);

	/** 相机预热结束，真正发起读回 */
	void HandleWarmupTimer();

	/** 从 PICO 透视相机同步抓取左右目一帧（CPU 图像），直接交给扫描 Actor */
	void BeginReadback();

	/** 抓帧失败后的短间隔重试 */
	void RetryReadback();

	/** 像素 → 摆放面板 → 交给 ACalliScanActor 识别 */
	void ApplyPixelsToScanActor(const TArray<FColor>& Pixels, int32 Width, int32 Height);

	/** 释放相机 / 采集会话 */
	void ReleaseReadback();

	/** 找到 / 生成并配置 ACalliScanActor */
	ACalliScanActor* EnsureScanActor();

	/** 把扫描 Actor 摆到眼前 PlaneDistanceCm，并让它正对面部 */
	void PlaceScanActorAtView();

	// ------------------------------------------------------------------
	// 单字识别状态机（抓帧 → 求解 → 选字 → 判质量 → 生成）
	// ------------------------------------------------------------------

	/** 单次识别状态机（每帧推进）：抓帧 → 识别 → 选右边一个字 → 生成 → 自动结束 */
	void TickScanSession(float DeltaSeconds);

	/** 推进所有「从纸面升起」的字块动画（每个字块各自计时） */
	void UpdateGlyphRise(float DeltaSeconds);

	/** 每帧推进未抓取字迹的失重漂浮；离玩家过远时软回拉 */
	void UpdateGlyphFloat(float DeltaSeconds);

	/** 把一个已落定的字块纳入漂浮（重复调用只刷新基准点，不动相位） */
	void RegisterFloatingGlyph(UCalliGlyphComponent* Glyph, const FVector& AnchorWorld);

	/** 把字块从漂浮表移除（销毁 / 交给蓝图淡出前调用） */
	void RemoveFloatingGlyph(const UCalliGlyphComponent* Glyph);

	/** 按字块找漂浮状态 */
	FCalliFloatingGlyph* FindFloatingGlyph(const UCalliGlyphComponent* Glyph);

	/** 指尖 hit 后开启该字块的悬浮（以当前位置为新基准，幅度渐入） */
	void EnableGlyphFloat(UCalliGlyphComponent* Glyph);

	/** 把状态机退回「空闲」（读回超时 / 求解失败 / 生成完毕时调） */
	void ResetScanPhaseToIdle();

	/**
	 * M3 单字达标判定：视线余弦 / 毫米每像素 / 框内墨迹反差 / 物理尺寸 / 像素尺寸 /
	 * 长宽比 / 框外一圈墨量（判「是不是一个完整的字」）。
	 * 任何一项不达标都返回 false（调用方据此给出调整提示）。
	 */
	bool EvaluateCandidateQuality(int32 Index, float& OutCos, float& OutContrast,
		float& OutSizeCm, float& OutRingInk, float& OutAspect, FVector& OutWorld) const;

	/** M6：每帧从队列里取最多 GlyphsPerFrame 个字生成，避免一帧建太多网格卡住主线程 */
	void ProcessPendingGeneration();

	/**
	 * 本帧的「最小字尺寸」下限（厘米）。
	 * 取 max(绝对下限 GlyphAcceptMinSizeCm, GlyphSizeRatioMinOfMedian × 本帧字高中位数)：
	 * 小楷页约 0.7cm，大字页（字高 6cm）约 2.7cm，换纸不用改参数。
	 */
	float GetEffectiveMinGlyphSizeCm() const;

	/** 本帧的「最大字尺寸」上限（厘米）：比例上限 × 本帧字高中位数（再夹一个绝对上限保护） */
	float GetEffectiveMaxGlyphSizeCm() const;

	/**
	 * 本帧字高中位数（厘米）：把所有候选框的长边按厘米排序取中位。
	 * 同一页的字大小接近，这个值是「1 个字」的自洽基准；
	 * 候选太少（<5 个）时返回 0，调用方退回绝对阈值。
	 */
	float ComputeFrameMedianGlyphCm() const;

	/** 这个字块该给多少三角面（按长边像素分档：小字省面、大字多给） */
	int32 ComputeGlyphTriangleBudget(int32 LongSidePx) const;

	/**
	 * 框内墨迹反差 (背景均值 - 最暗 10% 均值) / 背景均值。
	 * 纯局部比值，和曝光/环境光无关；框非法返回 0。
	 */
	static float MeasureBoxInkContrast(const TArray<FColor>& Pixels, int32 Width, int32 Height,
		const FCalliGlyphBox& Box);

	/**
	 * 框外紧邻一圈的墨量占比（0~1）：判断这个框是不是「从一个更大的字里切出来的一块」。
	 *
	 * 采样范围 = 框按 MarginRatio × 长边 向外扩一圈，统计其中落在原框之外的像素；
	 * 墨/纸的分界用「外扩区域自身的均值」和「最暗 10% 均值」的中点，
	 * 所以同样只看同一帧内的相对关系，环境光变了也不会误判。
	 * 框非法 / 外扩后没有像素时返回 0（按「框外干净」处理）。
	 *
	 * CoverMask（可空）：1 = 该像素属于别的候选框。这些像素直接从「框外墨」里剔除，
	 * 否则竖排字距 1~1.5cm 时，邻列的字会被算成「我这个字的一部分」。
	 */
	static float MeasureBoxRingInk(const TArray<FColor>& Pixels, int32 Width, int32 Height,
		const FCalliGlyphBox& Box, float MarginRatio, const TArray<uint8>* CoverMask = nullptr);

	// ------------------------------------------------------------------
	// 输入 / 日志
	// ------------------------------------------------------------------

	/** 阻断角色（XRPawn）的输入组件：左摇杆的 IA_Move 传送会把虚拟空间相对真实房间挪走 */
	void BlockPawnLocomotionInput();

	/** 还原角色输入（EndPlay 时） */
	void RestorePawnInput();

	// ---- 视角文字提示（M8）----

	/** 运行时建提示文字组件（世界空间，每帧摆到相机前下方） */
	void CreateHintTextComponent();

	/** 每帧摆位置，并按「会话状态 + 视角质量」刷新文案与颜色 */
	void UpdateHintText(float DeltaSeconds);

	/** 把提示文字换算成固定单字 HintTextHeightCm（默认 1cm）：只在 Text3D 网格首次有效时换算一次，之后永不改变 */
	void EnsureHintTextScale();

	/** 写文案与颜色（内容没变就不重设，避免每帧重建顶点） */
	void SetHintText(const FString& Text, const FLinearColor& Color);

	/** 用最近一次纸面解算结果算「正对程度」和「距离」，供黄/红提示用 */
	void RefreshViewQuality();

	/** 周期性状态日志 */
	void UpdateStatusLog(float DeltaSeconds);

	/** 打印相机状态（位姿 / 时间戳 / 播放状态 / 内参） */
	void LogEyeStatus(const FString& Tag, const FCalliEyeCapture& Capture);

	/** 打印相机内参 */
	void LogIntrinsics(const FString& Tag, const FPICOCameraIntrinsics& Intrinsics);

	/** 打印各眼支持的分辨率列表 */
	void LogSupportedResolutions();

	/** 当前世界里的相机位置与朝向（拿不到时返回 false） */
	bool GetViewCameraPose(FVector& OutLocation, FRotator& OutRotation) const;

	// ------------------------------------------------------------------
	// 双目（纸面位姿求解）
	// ------------------------------------------------------------------

	/** 开始枚举 PICO 相机并异步建立左右目设备/会话 */
	bool BeginPicoCameraSetup();

	/** 用给定 cameraId 异步创建设备 */
	void RequestPicoDevice(int64 CameraId, FCalliPicoEyeCamera* Eye);

	/** 用给定设备异步创建会话 */
	void RequestPicoSession(FCalliPicoEyeCamera* Eye);

	/** latent 创建回调（设备/会话共用，按 PicoSetupStage 分发） */
	UFUNCTION()
	void OnPicoCameraAsyncStep();

	/** 会话就绪后开始采集 */
	void StartPicoCapture(FCalliPicoEyeCamera& Eye);
	void StopPicoCapture(FCalliPicoEyeCamera& Eye);
	void DestroyPicoEye(FCalliPicoEyeCamera& Eye);

	/** 选择最接近请求尺寸的支持分辨率 */
	bool PickPicoResolution(int64 CameraId, int32 DesiredWidth, int32 DesiredHeight,
		int32& OutWidth, int32& OutHeight) const;

	/** 从一帧 PICO 图像转成 FColor 数组（PICO 返回 RGBA、row0 = 顶部） */
	bool ConvertPicoImage(const FPICOCameraImageData& Image, TArray<FColor>& OutPixels,
		int32& OutWidth, int32& OutHeight) const;

	/** 把 HMD 世界位姿 + 外参组合成相机世界位姿（外参是相对 HMD 的） */
	bool ComposePicoEyePose(const FPICOCameraExtrinsics& Extrinsics,
		FVector& OutLocation, FRotator& OutRotation, FCalliEyeCapture& OutDiag) const;

	/** 提交读回那一刻抓位姿 / 内参 / 时间戳 */
	void CaptureEyeState(const FCalliPicoEyeCamera& Eye, FCalliEyeCapture& Out);

	/** 双目处理：拷帧 → 后台求解纸面（求解在 AnyBackgroundHiPri，不占游戏线程） */
	void ProcessStereoFrame(const TArray<FColor>& LeftPixels, int32 LeftWidth, int32 LeftHeight,
		const TArray<FColor>& RightPixels, int32 RightWidth, int32 RightHeight);

	/**
	 * 后台求解完成后回到游戏线程：成功贴真纸面 / 失败退回老路径。
	 * @param InGeneration 发起求解时的代数；和当前 SolveGeneration 对不上说明已经开了新一轮，直接丢弃。
	 */
	void HandleStereoSolution(int32 InGeneration,
		const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
		FCalliPaperSolution&& Solution, float SolveMs);

	/**
	 * 求解成功：把扫描 Actor 摆到真实纸面位姿，用米制重采样图去识别。
	 * @param bRequirePaperOutline 认不出纸外轮廓时是否放弃。画圈路径由用户圈定范围，可以放宽。
	 * @return true = 已经把重采样图交给识别（异步出结果）；false = 这帧放弃（内部已置 bBusy=false）
	 */
	bool ApplyAlignedScan(const FCalliPaperSolution& Solution, bool bRequirePaperOutline = true);

	/**
	 * 落盘左右目原图 + 求解参数到 Saved/CalliStereo/（成功也存，调精度用）。
	 *
	 * 纯静态、只用参数和局部变量，可以在任意后台线程调用：
	 * 三张 PNG 的编码 + 写盘约 400~500ms，跑在后台就不占游戏线程。
	 */
	static void DumpStereoFrameToDisk(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
		const FCalliPaperSolution& Solution, const FVector2D& RoiMin, const FVector2D& RoiMax,
		float PlaneLiftCm);

	// ------------------------------------------------------------------
	// 运行时对象
	// ------------------------------------------------------------------

	/**
	 * 单只 PICO 相机的运行时句柄与会话。
	 * PICO Camera 的设备/会话都是 XR 原生句柄，不能作为 UPROPERTY，销毁时务必显式 Destroy。
	 */
	struct FCalliPicoEyeCamera
	{
		int64 CameraId = -1;
		FPICOCameraDeviceHandle Device;
		FPICOCameraCaptureSessionHandle Session;
		bool bDeviceValid = false;
		bool bSessionValid = false;
		bool bCapturing = false;
		/** 上一次成功取到图像的帧时间（回传给 AcquireCameraImage 只取更新的帧） */
		FTimespan LastCaptureTime = FTimespan::Zero();
		int32 Width = 0;
		int32 Height = 0;
	};

	/** 左右目 PICO 相机（只有一台可用相机时右目无效，走单目兜底） */
	FCalliPicoEyeCamera LeftPicoEye;
	FCalliPicoEyeCamera RightPicoEye;

	/** PICO 相机异步建链阶段（latent 创建一次只能有一个在飞，按阶段串行推进） */
	enum class EPicoCameraSetupStage : uint8
	{
		None,
		CreatingLeftDevice,
		CreatingLeftSession,
		CreatingRightDevice,
		CreatingRightSession,
		Ready,
		Failed
	};
	EPicoCameraSetupStage PicoSetupStage = EPicoCameraSetupStage::None;

	/** latent 输出必须用成员变量承接，否则异步回调写入时会悬空 */
	bool bPicoAsyncSuccess = false;
	FPICOCameraDeviceHandle PicoAsyncDeviceOut;
	FPICOCameraCaptureSessionHandle PicoAsyncSessionOut;

	/**
	 * 相机异步建链操作在途标记（CreateCameraDeviceAsync / CreateCaptureSessionAsync 已发起、
	 * latent 回调还没回来）。在途期间绝不能销毁句柄或再发起新的异步操作 ——
	 * 真机现场（首次安装授权弹窗引发 4ms 内切后台→回前台）：回前台立刻销毁重建，
	 * 与在途创建撞车报 -10，而撞车前发起的那次实际创建成功了却没人认领（孤儿句柄），
	 * 之后所有 CreateCameraDeviceAsync 永远 -10，首次运行卡死在「正在搜索」。
	 */
	bool bPicoAsyncPending = false;
	/** bPicoAsyncPending 连续在途的秒数（Tick 累计）；超过 5 秒视为引擎侧操作卡死，强制复位 */
	float PicoAsyncPendingSeconds = 0.0f;

	/** 本次是否成功进入双目流程（只有一台可用相机时置 false，走单目兜底） */
	bool bStereoCaptureActive = false;

	/** 提交读回瞬间的左右目几何快照 */
	FCalliEyeCapture LeftCapture;
	FCalliEyeCapture RightCapture;

	/** 实际使用的扫描 Actor（关卡里找到的，或运行时生成的） */
	UPROPERTY(Transient)
	TObjectPtr<ACalliScanActor> ScanActor = nullptr;

	/** 本次读回的图像尺寸（主目，供单目路径使用） */
	int32 CapturedWidth = 0;
	int32 CapturedHeight = 0;

	/** 抓帧流程占用中 */
	bool bReadbackPending = false;

	/** 抓帧失败重试次数 */
	int32 ReadbackRetryCount = 0;

	/** 抓帧失败重试定时器 */
	FTimerHandle ReadbackRetryTimerHandle;

	/** 扫描流程是否占用中（取帧 / 求解），期间忽略重复触发 */
	bool bBusy = false;

	// ---- 单字识别 ----

	/**
	 * 纸面位姿是否已经锁定。
	 * 锁定后不再移动扫描 Actor：已经浮起来的字必须待在原地（解算误差几毫米，
	 * 每帧重摆会让它们整体抖动）。
	 */
	bool bPaperPoseLocked = false;

	/** 状态机当前阶段 */
	ECalliScanPhase ScanPhase = ECalliScanPhase::Idle;

	/** 当前阶段已累计的秒数 */
	float ScanPhaseElapsedSeconds = 0.0f;

	/**
	 * 本帧纸面解算结果（要留着重采样图给 M3 量反差）。
	 * 每次选字判定做完就把像素清掉，避免长期占着几 MB 内存。
	 */
	FCalliPaperSolution PendingSolution;

	/** 正在「从纸面升起」的字块（各自独立计时，升完就从这里移除） */
	TArray<FCalliRisingGlyph> RisingGlyphs;

	/** 已落定、正在失重漂浮的字块（运行时；组件失效后自动清理） */
	TArray<FCalliFloatingGlyph> FloatingGlyphs;

	/** 整页共享的漂浮时间轴（秒）：所有字用同一条气流，只错开相位 */
	float GlyphFloatFieldTime = 0.0f;

	/** 达标待生成的候选序号（M6 分帧生成队列；序号对应本轮 ScanActor 的候选） */
	TArray<int32> PendingGenerateIndices;

	/** 周期日志累计时间 */
	float StatusLogElapsedSeconds = 0.0f;

	/** 被阻断输入的角色（EndPlay 时还原） */
	TWeakObjectPtr<APawn> BlockedPawn;
	bool bPawnInputBlocked = false;

	FTimerHandle WarmupTimerHandle;

	// ==================================================================
	// 9 提示（放在类尾：不改动前面 UCLASS/GENERATED_BODY 的行号）
	// ==================================================================

	/** 是否显示跟随视角的文字提示。没有它，玩家按了键也不知道有没有生效。 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示")
	bool bShowScanHint = true;

	/** 还没有识别到纸面时，提示文字离眼睛的距离（厘米）。纸面有效后改为贴在注视点下方。 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示",
		meta = (ClampMin = "15.0", UIMax = "200.0"))
	float HintDistanceCm = 50.0f;

	/**
	 * 提示词字高：固定单字 2cm，运行时不做任何缩放（不跟纸高、不跟距离、不按纸宽反推）。
	 * 贴纸面和相机正前两个分支共用这一个尺寸。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示",
		meta = (ClampMin = "0.5", ClampMax = "10.0"))
	float HintTextHeightCm = 3.0f;

	/** 提示词沿纸面法线朝观察者抬起的距离（厘米），避免和纸面 z-fighting */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示",
		meta = (ClampMin = "0.0", ClampMax = "3.0"))
	float HintNormalOffsetCm = 0.25f;

	/** 提示词顶端放在注视点下方多少厘米（沿玩家视角的「下方」在纸面上的投影） */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示",
		meta = (ClampMin = "0.5", ClampMax = "20.0"))
	float HintBelowOffsetCm = 8.0f;

	/**
	 * 提示字体（Text3D 用）。留空 = 运行时用引擎自带 DroidSansFallback 字体面
	 * 拼一个 UFont（含中文字形），不需要额外导入字体资产。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示")
	TObjectPtr<class UFont> HintFont = nullptr;

	/** Text3D 内部字号；最终世界高度由 HintTextHeightCm 控制。字号码放（512）能让缩放后的字边缘更细腻 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示",
		meta = (ClampMin = "8.0", ClampMax = "1024.0"))
	float HintText3DFontSize = 256.0f;

	/** 提示文字厚度（Text3D 挤出）；不要设 0，前后两面共面会闪 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示",
		meta = (ClampMin = "0.5", ClampMax = "50.0"))
	float HintText3DExtrude = 10.0f;

	/**
	 * 提示词自定义材质（Style=Custom + 单材质槽）。
	 * 想让提示词不被桌子/墙壁的环境深度遮挡：把引擎 Text3D 默认材质
	 * （/Text3D/Materials/M_Text3DOpaqueUnlit）复制进项目，在材质上取消勾选
	 * "XR Soft Occlusions"（Details → Advanced Display），再赋到这里。
	 * 为空时保持插件默认材质（会被环境深度遮挡）。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|9 提示")
	TObjectPtr<class UMaterialInterface> HintTextMaterial = nullptr;

	/** 跟随视角的 3D 提示文字 */
	UPROPERTY(Transient)
	TObjectPtr<class AText3DActor> ScanHintTextActor = nullptr;

	/** BP 是否已调 StartCamera 且还没 StopCamera：提示词只在这之后才创建/显示 */
	bool bCameraRequested = false;

	/** 运行时拼出来的中文 UFont，由本对象持有，避免被 GC */
	UPROPERTY(Transient)
	TObjectPtr<class UFont> HintRuntimeFont = nullptr;

	/** 提示文字是否已按 HintTextHeightCm 换算过尺寸（Text3D 网格异步生成，首次有效时换算一次，此后永不缩放） */
	bool bHintTextScaleInitialized = false;

	/** 提示词尺寸诊断的节流计时（只在未锁定时每秒打一条，锁定后静默；排查完可删） */
	float HintDiagLogSeconds = 0.0f;

	/**
	 * 纸面求解代数：每次开新一轮扫描 +1。
	 * 求解在后台跑，回调回来时若代数对不上（玩家已经结束并重开一轮），结果直接丢弃，
	 * 避免上一轮的纸面位姿把新一轮的扫描 Actor 摆错地方。
	 */
	int32 SolveGeneration = 0;

	/**
	 * 本帧字高中位数（厘米），每次判定候选前重算。
	 * 0 = 本帧候选太少，尺寸判据退回绝对阈值。
	 */
	float FrameMedianGlyphCm = 0.0f;

	/**
	 * 本帧所有候选框覆盖的像素（1 = 被某个候选框占住）。
	 * 判「框外一圈还有墨」时要把这些像素排除：竖排字距只有 1~1.5cm，
	 * 外扩 12% 必然圈到邻列的字，不排除就会把正常字误判成「半个字」。
	 */
	TArray<uint8> CandidateCoverMask;

	/** 当前提示缓存（内容没变就不重设，避免每帧重建文字网格） */
	FString HintCurrentText;
	FLinearColor HintCurrentColor = FLinearColor::White;

	/** 最近一次纸面解算的观察质量（RefreshViewQuality 更新） */
	bool bHasViewQuality = false;
	float ViewCos = 1.0f;
	float ViewDistanceCm = 0.0f;

	// ==================================================================
	// 11 单字识别（注视定位，不再有指点头 / 手柄瞄准）
	// ==================================================================

	/**
	 * 求解窗口的半边长（厘米）：以注视点为中心、左右上下各这么多厘米。
	 * 作用只是把「注视点附近这一小片」交给求解器，避免键盘/桌角/地板被当成纸。
	 * 它同时决定「那个字」最多能有多大：默认 10cm，能完整容纳 10cm 内的大字。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|11 单字识别",
		meta = (ClampMin = "3.0", ClampMax = "30.0", UIMin = "5.0", UIMax = "15.0"))
	float PointerRoiHalfCm = 10.0f;

	/**
	 * 一轮会话里，上一帧没达标后隔多少秒再抓下一帧。
	 * 会话没有超时：一直重抓重识别，直到锁定出字，或头动超过阈值取消。
	 * 识别本身要 0.5~1.5 秒，间隔压到 0.6 秒以内，玩家换角度看时更快出字。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|11 单字识别",
		meta = (ClampMin = "0.2", ClampMax = "5.0", UIMin = "0.5", UIMax = "2.0"))
	float PointerRetryIntervalSeconds = 0.6f;

	/** 会话里发一次抓帧：锁当前注视点 → 请求扫描 */
	void StartPointerCapture();

	/** 结束本轮会话（清标记并给提示） */
	void EndPointerSession(const FString& Hint, const FLinearColor& HintColor);

	/** 识别结果就绪：锁定整字 → 判质量 → 达标就浮出识别圈倒计时，倒计时走完才 3D 化并结束本次识别 */
	void EvaluatePointerTarget();

	/** 世界点 → 纸面重采样图像素（纸面局部 +Y 是图的右、+Z 是图的上） */
	bool ProjectPointToRectified(const FCalliPaperSolution& Solution, const FVector& WorldPoint,
		FVector2D& OutPixel) const;

	/** 纸面重采样图像素 → 纸面上的世界点（ProjectPointToRectified 的逆运算） */
	FVector RectifiedPixelToWorld(const FCalliPaperSolution& Solution, const FVector2D& Pixel) const;

	/**
	 * 送识别之前把画面裁成「只剩指点右边那一个字」：其余区域填成纸色。
	 * 这样插件的整页估计算法（笔画宽、字高、聚类）不会被手、手柄和别的字带偏。
	 * 返回是否真的锁到了单个字；失败时 OutReason 是可以直接显示给玩家的英文提示。
	 */
	bool BuildSingleGlyphImage(FCalliPaperSolution& Solution, FString& OutReason);

	/** 用任意一个像素框判质量（单字锁定时用自己量出来的框，而不是插件候选的小碎片） */
	bool EvaluateBoxQuality(const FCalliGlyphBox& Box, const FVector& World, float& OutCos,
		float& OutContrast, float& OutSizeCm, float& OutRingInk, float& OutAspect,
		bool bCheckInsideImage) const;

	/** 写一条单次提示，在 UpdateHintText 里按剩余秒数显示 */
	void FlashPointerHint(const FString& Text, const FLinearColor& Color, float Seconds);

	/** 重建「候选框覆盖掩膜」：判框外墨量时用来排除邻列的字 */
	void BuildCandidateCoverMask();

	/** 按下触发那一瞬间锁定的纸上世界点（抓帧/求解期间头可能会动，判定要用触发的那个位置） */
	FVector PointerShotWorldLocation = FVector::ZeroVector;

	/** 是否有一轮识别会话在跑：注视触发开始，锁定成功 / 头动取消 / 停相机才结束 */
	bool bPointerSessionActive = false;

	/** 本轮会话里一共抓了几帧（只用于日志） */
	int32 PointerShotCount = 0;

	/** 单次提示（成功 / 失败原因），剩余秒数 > 0 时优先显示 */
	FString PointerHintText;
	FLinearColor PointerHintColor = FLinearColor::White;
	float PointerHintRemaining = 0.0f;

	/**
	 * 本帧「单字锁定」量出来的字块框（重采样图像素坐标）。
	 * 判定和生成都用它：插件的候选可能只覆盖这个字的一部分，用它才不会生成半个字。
	 */
	FCalliGlyphBox PointerLockedBox;
	bool bPointerLockedBoxValid = false;

public:
	// ==================================================================
	// 12 注视触发 + 识别圈倒计时
	//
	// 最终交互：看着某个字停留 → 自动扫描 → 纸面上浮出识别圈把这个字圈住
	//          → 圈在 ConfirmCountdownSeconds 内顺时针消失 → 走完才 3D 化。
	// （旧的「指尖碰确认框才生成」链路已删除，相关命名 ConfirmBox* 现用于识别圈材质/颜色。）
	// 当前流程不开眼动，用「头部正前方 + 准星」代替注视，后面的流程完全一样。
	//
	// 注意：这一段属性必须放在 public 下 —— UHT 不允许 private 成员使用
	// BlueprintReadWrite（会直接报 "BlueprintReadWrite should not be used on private members"）。
	// ==================================================================

	/**
	 * 注视来源。
	 * 当前调试期默认用头动（头显前方固定位置 + 固定朝向，Quest 3 上验证过的方式）；
	 * 眼动链路调通后再改回 EyeTracking。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	ECalliGazeSource GazeSource = ECalliGazeSource::HeadCenter;

	/**
	 * 眼位相对 HMD 位姿原点（头心）的前向偏移（厘米）。
	 *
	 * 注视射线应该从眼睛出发，而 HMD 位姿原点在两眼中点：眼睛在它前方约 2~3cm。
	 * 斜着看纸时这两三厘米会差出同样量级的落点，垂直分量还会沿视线投影到纸面上；
	 * 正对着看时影响很小。眼动接入后这里会被真实眼位取代。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "-10.0", ClampMax = "10.0", UIMin = "-2.0", UIMax = "5.0"))
	float EyeForwardOffsetCm = 2.5f;

	/** 眼位相对头心的垂直偏移（厘米，负 = 略低于头心）。低头看桌上的纸时会影响落点前后几毫米。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "-10.0", ClampMax = "10.0", UIMin = "-3.0", UIMax = "3.0"))
	float EyeVerticalOffsetCm = -0.5f;

	/**
	 * 准星与识别目标沿「视野下方」在纸面上的额外偏移（厘米，正 = 往画面下方、离观者更近）。
	 *
	 * 没有眼动时射线的方向就是头部正前方，而人看纸通常是「头没低到位、眼睛往下看」，
	 * 于是头部射线落在纸上的点比真正注视的那一笔偏上（坐姿头抬得更平，偏离更大）。
	 * 实测表现：准星离最近的墨 0.64~0.81cm（门限 0.60cm）、停留点落在纸面上沿外 0.1~0.3cm，
	 * 全都被拒。这里沿「相机 Up 投影到纸面后取负」的方向把落点挪下来，平放纸时
	 * 正好指向靠观者这一侧，贴墙纸时指向墙的下方。
	 * 准星、停留点、扫描 ROI、提示词共用这一偏移，保证「看到的准星」就是「要识别的字」。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "-20.0", ClampMax = "20.0", UIMin = "-10.0", UIMax = "15.0"))
	float GazeAimOffsetDownCm = 2.5f;

	/** 是否开启「注视停留自动触发扫描」 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	bool bAutoGazeScan = true;

	/** 停留多久算触发（秒）。调试时可以调到 0.5 加快节奏 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.2", ClampMax = "6.0", UIMin = "0.5", UIMax = "3.0"))
	float GazeDwellSeconds = 2.0f;

	/** 停留点允许漂移的半径（厘米）：超出就重新计时（防止「扫视途中刚好停一下」被判成注视） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.3", ClampMax = "6.0"))
	float GazeDwellRadiusCm = 1.5f;

	/** 眼动模式下的停留半径（厘米）：眼动天然抖动比头动大，半径要比头部模式宽 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.5", ClampMax = "12.0"))
	float EyeGazeDwellRadiusCm = 3.5f;

	/** 眼动数据的最低置信度（0~1）：低于它就不算「正在注视」 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float EyeGazeMinConfidence = 0.3f;

	/** 眼动方向平滑速率（1/s）：越大越跟手、越小越稳。眼动原始信号抖动明显，需要平滑 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "1.0", ClampMax = "40.0"))
	float EyeGazeSmoothingRate = 14.0f;

	/** 眼动短暂丢失的宽限（秒）：眨眼时不至于每帧都重置停留计时；超过就暂停注视触发 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float EyeGazeLostGraceSeconds = 0.3f;

	/** 眼动模式下触发后允许注视点漂移的距离（厘米）：超过它取消本次扫描 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "2.0", ClampMax = "30.0"))
	float EyeGazeCancelDriftCm = 6.0f;

	/** 触发之后头一动就取消本次扫描（玩家用「动头」表达「不要这个」） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	bool bCancelOnHeadMove = true;

	/** 取消阈值：头位移（厘米）。自然微动只有 1~2cm，10cm 已经是明确的「走开」 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "2.0", ClampMax = "40.0"))
	float GazeCancelMoveCm = 10.0f;

	/** 取消阈值：头转角（度） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "2.0", ClampMax = "60.0"))
	float GazeCancelTurnDeg = 12.0f;

	/** 触发后多久内不判头动（秒）：人刚停住会有一点点回弹，别被自己判掉 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "2.0"))
	float GazeCancelGraceSeconds = 0.5f;

	/**
	 * 合并间隙的绝对上限（厘米），默认 4cm。
	 * 自适应空隙再大也不会超过它：1cm 小字的空隙本来只有几毫米，不受影响；
	 * 15cm 大字的偏旁间隙可能到 2~3cm，所以上限要足够大。调小可以强行阻止跨字合并。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.5", ClampMax = "8.0"))
	float GazeMaxMergeGapCm = 4.0f;

	/**
	 * 识别圈完整显示多久后开始倒计时（秒）。
	 * 先让玩家看清「这个字已经识别到了」，再开始从 12 点顺时针消失的 3 秒倒计时。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "1.0", DisplayName = "识别圈稳定显示秒数"))
	float ConfirmStableSeconds = 0.25f;

	/** 注视停留在识别圈内的倒计时时长（秒）：圈从完整转到刚好消失。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.5", ClampMax = "15.0", DisplayName = "识别圈倒计时秒数"))
	float ConfirmCountdownSeconds = 3.0f;

	/**
	 * 准星离开识别圈允许的宽限（秒）。
	 * 实际宽限 = min(这个值, 剩余时间)：倒计时剩余不足 0.5 秒时离开会立即取消。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "2.0", DisplayName = "识别圈离开宽限秒数"))
	float ConfirmCancelGraceSeconds = 0.5f;

	/** 生成 3D 字迹后冻结识别多久（秒）：留足时间给玩家把字迹拾走。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "15.0", DisplayName = "生成后冻结识别秒数"))
	float ConfirmCooldownSeconds = 5.0f;

	/**
	 * 识别圈材质。要能看到颜色/淡出，最好用无光照半透明材质，参数名 Color（向量）/ Opacity（标量）。
	 * 留空 = 用 ScanActor 的候选框材质；再为空则退回引擎默认材质（灰色，仅保证可见）。
	 * （属性名保留 ConfirmBoxMaterial 是为了不丢关卡里已序列化的赋值，面板显示名已改为识别圈）
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (DisplayName = "识别圈材质"))
	TObjectPtr<UMaterialInterface> ConfirmBoxMaterial = nullptr;

	/** 识别圈主色（A 为不透明度）。稳定期只做轻微呼吸，倒计时按进度隐藏圆弧。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (DisplayName = "识别圈颜色"))
	FLinearColor ConfirmBoxColor = FLinearColor(1.0f, 0.78f, 0.15f, 0.85f);

	/**
	 * 识别圈粒子系统（可选）。
	 * 指定后不再显示程序化圆环，改为在圈位置播放该 Niagara 并推送用户参数：
	 * User.MyRingRadiusCm（半径）、User.MyParticleCount（按半径算出的粒子数）、
	 * User.MyTime（本轮确认总时长，进度由粒子系统自行按时间计算）、
	 * User.MybCancel（取消消散）。留空则沿用原来的网格圆环。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (DisplayName = "识别圈粒子系统"))
	TObjectPtr<UNiagaraSystem> ConfirmRingNiagaraSystem = nullptr;

	/** 识别圈粒子沿圆周的间距（厘米）：按半径算粒子数，保证任何半径下都基本铺满一圈 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.05", ClampMax = "3.0", DisplayName = "识别圈粒子间距(cm)"))
	float ConfirmRingNiagaraSpacingCm = 1.0f;

	/**
	 * 是否显示准星（默认开）。
	 * 没有眼动时用头部正前方替代注视，准星让你看见「现在到底看着纸上哪个位置」；
	 * 换眼动头显后可以关掉。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	bool bShowGazeReticle = true;

	/** 准星大小（厘米，整个十字的边长） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.5", ClampMax = "6.0"))
	float GazeReticleSizeCm = 1.6f;

	/**
	 * 找「注视点脚下那块墨」时的搜索半径系数（相对准星半边长，默认 1.5）。
	 *
	 * 1.5 时搜索半径约 1.2cm：真机日志里「准星周围 0.8cm 内没有墨」导致单字锁定失败 16 次，
	 * 所以从 1.0 放宽到 1.5。误触发由 GazeMaxInkDistanceCm 与分字评分单独兜住。
	 * 调大 → 更容易吸到旁边的字；调小 → 必须更精确地指到笔画上。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.2", ClampMax = "3.0"))
	float GazeSeedSearchRadiusScale = 1.5f;

	/**
	 * 硬门限：最近墨迹离注视点超过这个距离（厘米）就判「准星没落在字上」，不启动倒计时。
	 * 按当前纸面尺度（MmPerPixel）换算，不是固定像素；空白区域因此不会再被误触发。
	 * 0.6cm 时日志里有 5 次以 0.64~0.81cm 被判失败，放宽到 1.2cm。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.1", ClampMax = "5.0"))
	float GazeMaxInkDistanceCm = 1.2f;

	/**
	 * 字框与注视点的容差（厘米）：注视点落在框外但不超过这个距离，仍算「指着这个字」。
	 * 笔画空档、字边缘抗锯齿会让注视点差几像素，留 0.3~0.5cm 余量；调大等于放宽拾取精度。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "3.0"))
	float GazeBoxGazeMarginCm = 0.4f;

	/**
	 * 准星粒子系统（可选）。
	 * 指定后不再显示程序化十字准星，改为在准星位置生成该 Niagara 系统：
	 * **只在第一次出现时创建一次**，之后每帧只跟随位置与朝向，用显隐控制出现/消失
	 * （与 Quest3 版本一致，不在移动时重启粒子，避免准星闪一下或生成第二次）。
	 * 留空则沿用原来的网格准星。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	TObjectPtr<UNiagaraSystem> GazeReticleNiagaraSystem = nullptr;

	/**
	 * 识别成功（锁定候选、识别圈出现那一刻）推给准星粒子系统的浮点参数名。
	 * 触发后在 GazeHitPulseSeconds 内从 0 线性升到 1，到达 1 的瞬间立即归零并结束；
	 * 资产里用它驱动一次「命中脉冲」发射器。
	 * 若资产里没有这个 User 参数，设置会被忽略，不影响原有表现。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	FName GazeHitPulseParameter = TEXT("User.HitPulse");

	/** 命中脉冲参数 0→1 的爬升时长（秒），到达 1 后保持 GazeHitPulseHoldSeconds 再归零 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.05", ClampMax = "2.0"))
	float GazeHitPulseSeconds = 1.5f;

	/** 命中脉冲到达 1 后保持满值的时长（秒），保持结束后立即归零 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float GazeHitPulseHoldSeconds = 0.2f;

	/**
	 * 准星只在「纸面矩形 + 该余量」内显示（cm）。原来留 15cm，视线扫到纸外时准星仍然贴在
	 * 纸面所在平面的延长线上，看起来就是「离纸几厘米飘着」；收紧后离开纸面就隐藏。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "15.0"))
	float GazeReticlePaperMarginCm = 0.5f;

	/**
	 * 准星 + 识别圈沿纸面法线的整体微调（厘米，正 = 朝观者/离纸更远，负 = 往纸里压）。
	 * 只用于补偿「特效资产自带偏移」导致的浮空：实测特效整体离纸几厘米，就填几厘米，
	 * 两个特效一起移动（纸面几何、字迹位置都不受影响）。
	 * 这是现场标定值，不是纸张尺寸，换纸/换桌不需要改。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "-15.0", ClampMax = "15.0"))
	float EffectSurfaceOffsetCm = 0.0f;

	/** 注视停留允许落在纸面矩形外的余量（厘米）。默认 5cm：原来写死 15cm 时纸旁边 15cm 内的
	 *  桌面/平板也会被当成「在看纸」；但纸面矩形是「墨迹外接矩形」，比真纸小，3cm 时日志里
	 *  有 14 次只差 0.1~0.3cm 就被判纸面外、连停留计时都没开始，所以放到 5cm。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "15.0"))
	float GazeDwellPaperMarginCm = 5.0f;

	/**
	 * 单字识别走旧版（Stable_20261115_1852）的并块规则，默认开启。
	 *
	 * 旧版：缝 ≤ 0.15×当前框长边，且 ≤ 0.25×该墨块自身长边，框重叠无条件并；最多 12 步。
	 * 新版：局部尺度 × 5 档系数 + 密度/长宽比/尺寸评分（见 GazeMoatScale 等）。
	 *
	 * 只影响「裁哪一块」；字迹颜色、厚度、面数都在裁切之后，切换不会改变它们。
	 * 想 A/B 对比时把它关掉即可回到新版多尺度评分。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	bool bUseLegacyGazeRecognition = true;

	// ---------------- 旧版识别的并块参数（仅 bUseLegacyGazeRecognition=true 时生效） ----------------

	/**
	 * 旧版并块条件之一：空隙 ≤ 该比例 × 当前框长边，默认 0.13。
	 * 调大 → 更容易并进偏旁（也更容易并到邻字）；调小 → 更保守。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.03", ClampMax = "0.60"))
	float GazeLegacyMoatWidthRatio = 0.13f;

	/**
	 * 旧版并块条件之二：空隙 ≤ 该比例 × 该墨块自身长边，默认 0.20。
	 * 与上一条是「且」关系。小字被并成一串时降到 0.15~0.20；偏旁被切掉时升到 0.30~0.35。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.05", ClampMax = "1.0"))
	float GazeLegacyMoatMergeRatio = 0.2f;

	/** 旧版并块最大步数，默认 12。太大容易链式扩散，太小偏旁并不回来 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "1", ClampMax = "32"))
	int32 GazeLegacyMaxGrowSteps = 12;

	/** 旧版并块：小于该像素数的斑点当噪声，默认 8 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "1", ClampMax = "200"))
	int32 GazeLegacyMinComponentPixels = 8;

	// ---------------- 墨迹掩膜（新旧识别共用） ----------------

	/**
	 * Sauvola 局部窗口半径（厘米），默认 0.9。
	 * 纸面明暗不均、阴影重时调大（1.2~1.5）；小字笔画细、想让阈值更贴合局部时调小（0.6~0.8）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.3", ClampMax = "3.0"))
	float GazeSauvolaRadiusCm = 0.9f;

	/**
	 * Sauvola K，默认 0.25。
	 * 调大 → 只保留更暗的笔画芯（字变细、线更容易被排掉）；调小 → 淡边也算墨（字变粗、可能把格线带进来）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.05", ClampMax = "0.5"))
	float GazeSauvolaK = 0.25f;

	/** 纸边抑制比例（按纸短边），默认 0.03。纸边阴影/桌面残留时调到 0.04~0.06 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.0", ClampMax = "0.10"))
	float GazeBorderRatio = 0.03f;

	/**
	 * 单个字的最大边长（厘米），默认 15cm。只做兜底上限，真正防失控靠自适应并块尺度；
	 * 换更大的纸/字时调大；需求范围是 1~15cm。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "1.5", ClampMax = "25.0"))
	float GazeGlyphMaxSizeCm = 15.0f;

	/** 单个字的最小边长（厘米），默认 1cm；小于它的框是笔画碎片，不生成 3D 字块 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.5", ClampMax = "5.0"))
	float GazeGlyphMinSizeCm = 1.0f;

	/**
	 * 并块尺度倍率，默认 1.0。
	 * 小字被并成「一串字」时降到 0.70~0.85；大字只出来一半/偏旁被切掉时升到 1.1~1.3。
	 * 它是 5 档空隙系数（0.15~0.50 × 局部尺度）的总倍率，只影响并块，不影响字号上限。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.4", ClampMax = "2.0"))
	float GazeMoatScale = 1.0f;

	/**
	 * 框内最低墨密度，默认 0.07。
	 * 单字一般 0.10~0.45；偏细的笔迹 / 大字（字框留白多）实测只有 0.08~0.10。
	 * 新版默认值从 0.10 放宽到 0.07：真机实测同一个「好」字连续 5 帧都是 0.09，
	 * 被 0.10 全部挡掉，重抓 5 轮才勉强过一帧（密度 0.11）。
	 * 调到 0.12 以上可以直接挡掉「一串字」，但稀疏大字会更容易被误挡。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.02", ClampMax = "0.30"))
	float GazeMinInkDensity = 0.07f;

	/** 准星颜色（停留计时中会变成黄色，扫描中变绿色） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	FLinearColor GazeReticleColor = FLinearColor(1.0f, 1.0f, 1.0f, 0.9f);

	/**
	 * 眼动/注视触发是否处于「需要先离开当前停留点」的状态。
	 * 一个字生成完之后玩家往往还盯着同一个字：不要求先移开视线，2 秒后会又自动扫一遍同一个字。
	 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CalliMR|12 注视触发")
	bool bGazeAwaitingRearm = false;

	/**
	 * 启动后自动在后台解算纸面位姿（不需要手动触发标定）。
	 * 还没成功时按 AutoCalibrateIntervalSeconds 重试；成功之后按 PaperPoseRefreshSeconds 周期刷新，
	 * 这样玩家换位置、纸被挪动之后注视点仍然投得准。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发")
	bool bAutoCalibratePaper = true;

	/** 还没拿到纸面位姿时，两次自动解算之间的间隔（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "0.5", ClampMax = "30.0"))
	float AutoCalibrateIntervalSeconds = 2.0f;

	/** 已经有纸面位姿后，后台刷新间隔（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|12 注视触发",
		meta = (ClampMin = "1.0", ClampMax = "60.0"))
	float PaperPoseRefreshSeconds = 6.0f;

private:
	/** 取当前注视射线（眼动模式用眼动、否则用头部；眼动不可用时回退头部）；拿不到返回 false */
	bool GetGazeRay(FVector& OutOrigin, FVector& OutDir) const;

	/** 只取头部正前方的射线：纸面求解/认纸/刷新位姿一律用它，不受眼动抖动影响 */
	bool GetHeadRay(FVector& OutOrigin, FVector& OutDir) const;

	/**
	 * 把纸面上的命中点沿「视野下方」挪 GazeAimOffsetDownCm。
	 * 准星、停留点、提示词锚点都要过这一道，否则准星和真正要识别的字会错开。
	 */
	FVector ApplyGazeAimOffsetDown(const FVector& HitOnPlane, const FVector& PlaneNormal) const;

	/** 当前头（相机）的世界位姿 */
	bool GetHeadPose(FVector& OutPos, FQuat& OutRot) const;

	/** 注视射线 ∩ 纸面（没有缓存时退回眼前 50cm）；拿不到射线返回 false */
	bool ComputeGazeTargetWorld(FVector& OutTarget) const;

	/** 每帧把准星摆到「注视射线打在纸面上的那一点」；没纸面/看别处时隐藏 */
	void UpdateGazeReticle(float DeltaSeconds);

	/** 识别成功：触发一次准星命中爆发（参数从 1 衰减到 0） */
	void TriggerGazeHitPulse();

	/** 每帧把命中爆发参数推给准星粒子组件（归零帧也会推，确保复位） */
	void UpdateGazeHitPulse(float DeltaSeconds);

	/** 造准星几何（纸面上一个很薄的十字） */
	void BuildGazeReticleMesh();

	/** 每帧推进「注视停留」：停留够了就发起一次扫描 */
	void UpdateGazeDwell(float DeltaSeconds);

	/** 后台自动标定 / 刷新纸面位姿（bCalibrationOnly，只求解不解字） */
	void UpdateAutoCalibration(float DeltaSeconds);

	/** 触发之后注视是否已经偏离目标（取消判定）：眼动模式看注视点漂移，头部模式看头动 */
	bool HeadMovedBeyondThreshold() const;

	/** 眼动模式下：当前注视点是否已经从冻结目标漂移出去 */
	bool GazeDriftedBeyondThreshold() const;

	/** 眼动追踪：按需启动，失败按固定间隔重试 */
	void EnsurePicoEyeTracking(float DeltaSeconds);

	/** 每帧采样一次眼动数据：置信度过滤 + EMA 平滑 + 短暂丢失宽限 */
	void UpdateEyeGaze(float DeltaSeconds);

	/** 眼动数据当前是否可信（非眼动模式恒为 true） */
	bool IsEyeGazeTrusted() const;

	/** 把眼动射线同步给虚拟纸 / 掌中菜单；不可信时喂空，让它们退回头部注视 */
	void PushEyeGazeToPaperWorld();

	/** 会话入口：从「注视点」发起一轮扫描 */
	void BeginPointerShotAt(const FVector& TargetWorld, bool bGazeSession);

	/**
	 * 注视点所在的**一个字**的框（全部无量纲，不预设字号）。
	 *
	 * 1) Sauvola 墨迹掩膜（彩色格线不算墨，纸边按纸短边的 3% 去掉）；
	 * 2) 只认「注视点脚下」那个墨块当种子：注视点在墨上就用那一块；
	 *    落在笔画空档里（如「我」的中间）时，只在准星半径内找最近的一块。
	 *    —— 不再全图找最近墨块：那会把隔了一个字距的邻字吸过来；
	 * 3) 从这块开始按「比例空隙」并周围墨块：空隙 ≤ 种子块长边×15% 且 ≤ 该墨块长边×25%
	 *    （前者只跟种子走、全程不变，否则框越大阈值越大，会一路扩散到整页；
	 *      后者让小字旁边的大字不会被吞：小字自己的字距相对它自己很大）；
	 * 4) 若这一列的行距/字距呈规则周期，用「最薄的一行」把框收敛到一个周期（防止并到上下邻字）；
	 * 5) 并块后的框必须真的罩住注视点（容差 = 准星半径），否则拒绝 —— 绝不把框拽到注视点上；
	 * 6) 框涨过纸图 55% 时（大字/密集手写，字距比种子尺度的空隙还小），改用列/行墨量投影
	 *    找字间空白带，把注视点所在的那一格切回来（SplitOversizeBoxByProjection）；
	 * 7) 只保留像素级下限（长边 ≥20px）和一个相对上限（不超过纸图的 55%），不写死任何厘米。
	 */
	bool FindGazeGlyphBox(const FCalliPaperSolution& Solution, const FVector2D& TargetPixel,
		FCalliGlyphBox& OutBox, FString& OutReason) const;

	/**
	 * 整幅墨迹做 8 连通标记。OutLabels 与像素一一对应（0 = 背景，1..N = 连通块序号），
	 * OutBoxes[1..N] 是每块的外接框（X1/Y1 为开区间），OutCounts 是每块的像素数。
	 */
	void LabelInkComponents(const TArray<uint8>& Ink, int32 Width, int32 Height,
		TArray<int32>& OutLabels, TArray<FCalliGlyphBox>& OutBoxes, TArray<int32>& OutCounts) const;

	/**
	 * 从种子墨块开始，把同一个字的碎笔画/偏旁并进来。
	 * 尺度自适应（支持 1cm~15cm）：
	 *  1) 局部尺度 = 种子中心附近最近的 8 个墨块长边的中位数；
	 *  2) 空隙阈值 = 局部尺度 × MoatFactor（调用方会试 0.15/0.22/0.30/0.40/0.50 五档再评分）；
	 *  3) 只并「种子周围这一圈」，空隙按**种子**算，不按当前框算（切断传递链）；
	 *  4) 单个墨块不能超过局部尺度 × 2.5；合并后不超过 GazeGlyphMaxSizeCm（默认 15cm）
	 *     和纸图短边 85%；最多 24 块。
	 * 旧版按当前框算空隙且允许任意「框重叠」直接并，一次并进 158 块、框从 37×87 涨到
	 * 376×561 px；现在不可能越过种子那一圈。
	 */
	bool GrowGlyphBoxFromSeed(const TArray<FCalliGlyphBox>& ComponentBoxes,
		const TArray<int32>& ComponentCounts, int32 SeedLabel, int32 Width, int32 Height,
		float CmPerPx, float MoatFactor, FCalliGlyphBox& OutBox, FString& OutReason,
		int32* OutLocalScalePx = nullptr) const;

	/**
	 * 旧版并块（Stable_20261115_1852）：单次、双比例。
	 * 缝 ≤ 0.15×当前框长边且 ≤ 0.25×该墨块自身长边才并；框重叠无条件并；最多 12 步。
	 * 只在 bUseLegacyGazeRecognition 为 true 时使用。
	 */
	bool GrowGlyphBoxFromSeedLegacy(const TArray<FCalliGlyphBox>& ComponentBoxes,
		const TArray<int32>& ComponentCounts, int32 SeedLabel, int32 Width, int32 Height,
		FCalliGlyphBox& OutBox, FString& OutReason) const;

	/**
	 * 并块涨过头（大字/密集手写：字距比种子尺度的空隙阈值还小）时，把注视点那一格切回来。
	 *
	 * 做法：在合并框内统计列/行方向的墨量投影，找「空白带」（墨量 ≤ 峰值 8% 的连续列/行），
	 * 用相邻带中心间距的中位数当本帧字距 → 字格尺寸（连笔/不规则测不出字距时退回
	 * 种子块长边 ×1.4，仍是相对量）；再以「注视点 ± 半格」为名义边界，在附近找墨量最少
	 * 且离名义边界最近的一条线切开（SnapEdge），保证空白优先、切歪有惩罚。
	 *
	 * 只在原本就会判失败的帧里调用，小字正常的帧不会走到这里。全是本帧相对量，无固定厘米。
	 * 切不出合理的一格（太窄 / 罩不住注视点）时返回 false，调用方按原逻辑继续判失败。
	 */
	bool SplitOversizeBoxByProjection(const TArray<uint8>& Ink, int32 ImageW, int32 ImageH,
		int32 GazeX, int32 GazeY, int32 SeedLongPx, const FCalliGlyphBox& MergedBox,
		FCalliGlyphBox& OutBox) const;

	/**
	 * 估这一列的行距/字距（像素）。只有「行段高度和空隙都足够整齐」时才返回 >0，
	 * 用来把框收敛到一个周期；整块手写大字、连笔等不规则情况返回 0（不用节距约束）。
	 */
	float EstimateRegularRowPitch(const TArray<uint8>& Ink, int32 Width, int32 Height,
		const FCalliGlyphBox& Box) const;

	// ---- 识别确认圈（注视停留倒计时确认生成） ----

	/** 识别成功：把字框转成纸面上的识别圈，进入「稳定 → 倒计时」流程 */
	void BeginConfirmCountdown(int32 Index, const FCalliGlyphBox& Box);

	/** 每帧推进识别圈：判断准星是否在圈内、倒计时、取消淡出、到时生成 */
	bool UpdateConfirmCountdown(float DeltaSeconds);

	/** 取消识别圈（淡出后隐藏，等下一轮注视） */
	void CancelConfirmCountdown();

	/** 立刻收起识别圈（不淡出；会话取消 / 停相机用） */
	void HideConfirmRing();

	/** 粒子圈收尾：停掉识别逻辑，但保留组件演飞溅，HoldSeconds 后再销毁 */
	void FinishConfirmRingNiagara(float HoldSeconds);

	/** 按当前进度重建圆环：HiddenFraction 0 = 完整，1 = 整圈消失 */
	void BuildConfirmRingMesh(float RadiusCm, float HiddenFraction, float Alpha);

	/** 准星是否落在识别圈内（用圆环平面求交） */
	bool IsGazeInsideConfirmRing() const;

	// ---- 识别门控 ----

	/** 手持字迹 / 比对中 / 刚发生 hit：隐藏准星与提示词并暂停识别 */
	bool IsRecognitionSuppressed() const;

	/** 实时识别总开关（掌中菜单控制；关闭时只停识别链路，相机保持运行） */
	bool IsRealtimeRecognitionAllowed() const;
	bool bRecognitionWasAllowed = false;

	/** 是否有任意已生成字迹正被手抓着 */
	bool IsAnyGlyphGrabbedByHand() const;

	/** 识别成功：结束本次会话，但保留识别圈继续倒计时 */
	void FinishGazeScanForConfirm();

	/** 缓存的最近一次成功解算（像素清空，只留纸面位姿/尺度）：注视投影用 */
	FCalliPaperSolution CachedPaper;
	bool bCachedPaperValid = false;

	/**
	 * 纸面连续性：纸心在世界里的位置（厘米）与连续跳变帧数。
	 * 纸放着不动时纸心不该突然平移几厘米；离得太远多半是这一帧把桌面/背景/旁边的物体当成了纸。
	 */
	bool bHasPaperHeightRef = false;
	FVector PaperCenterRef = FVector::ZeroVector;
	/** 正在等确认的新纸心 / 新法线（厘米）：连续几帧都跳到相近位置和朝向才采信 */
	FVector PaperCenterPending = FVector::ZeroVector;
	FVector PaperNormalPending = FVector::ZeroVector;
	int32 PaperHeightJumpStreak = 0;

	/**
	 * 纸心/法线突变后，需要连续多少帧「彼此一致」才采信新解。
	 * 1 = 立刻采信突变（旧行为）；2 = 两帧一致（默认）；调大更稳但会更慢。
	 * 这一条只对「和当前缓存纸面不一致」的解生效，首次解出纸面仍然一帧发布。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "1", ClampMax = "6"))
	int32 PaperJumpConfirmFrames = 2;

	/** 待确认帧之间允许的法线夹角（度）：连续几帧法线也要一致，避免「位置没跳但纸面歪了」被采信 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.5", ClampMax = "15.0"))
	float PaperNormalConfirmDegrees = 3.0f;

	/**
	 * 纸心位置允许的跳变（厘米）：超过它要连续两帧一致才采信新解。
	 * 这是连续性判断，不是纸张尺寸；小纸/远距离可调小，快速移动时调大。
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "0.2", ClampMax = "30.0"))
	float PaperHeightJumpToleranceCm = 1.5f;

	/**
	 * 纸面法线允许的突变（度）：超过它直接判为「换了一张纸/换了场景」，立即采信新解
	 * （例如从桌面换到墙面）。不参与连续性累计。
	 * （曾改成两帧确认+分数门限，实测影响正常识别已回退，2026-12-11）
	 */
	UPROPERTY(EditAnywhere, Category = "CalliMR|4 扫描与生成",
		meta = (ClampMin = "5.0", ClampMax = "90.0"))
	float PaperNormalJumpDegrees = 35.0f;

	/** 自动标定计时 / 本次抓帧是不是「只解纸面、不解字」 */
	float AutoCalibrateElapsedSeconds = 0.0f;
	bool bCalibrationOnly = false;

	/** 停留累计时间 / 当前停留点（世界）/ 当前注视像素（只看日志） */
	float GazeDwellAccum = 0.0f;
	FVector GazeDwellWorld = FVector::ZeroVector;
	FVector2D GazePixelCurrent = FVector2D::ZeroVector;

	/** 触发瞬间的头姿基准（取消判定） */
	FVector GazeShotHeadPos = FVector::ZeroVector;
	FQuat GazeShotHeadRot = FQuat::Identity;
	/** 触发瞬间冻结的纸面目标点（眼动模式判「注视漂移」用） */
	FVector GazeShotTargetWorld = FVector::ZeroVector;
	/** 触发时是否真的拿到了头姿（拿不到就不做头动取消） */
	bool bGazeShotHeadValid = false;
	float GazeCancelGraceRemaining = 0.0f;

	/**
	 * 触发瞬间的那条视线（世界系）。
	 * 触发时的落点是用「上一次缓存的纸面平面」算的，和本帧解出的平面可能差几厘米；
	 * 保留射线后，每解出一帧都用当帧平面重新求交，落点才能和纸面图严格对齐。
	 */
	FVector PointerGazeRayOrigin = FVector::ZeroVector;
	FVector PointerGazeRayDir = FVector::ZeroVector;
	bool bPointerGazeRayValid = false;

	/** 本轮会话已经跑了多少秒：注视模式前 6 秒不打扰玩家，之后才提示 Move closer */
	float PointerSessionElapsedSeconds = 0.0f;

	/** 本次会话是不是注视触发的（注视成功后才进入识别圈倒计时） */
	bool bGazeSessionActive = false;

	// ---- 识别圈倒计时（替代旧的指尖触碰确认框） ----

	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> ConfirmRingMesh = nullptr;
	/** 识别圈动态材质（颜色 / 淡出走它，避免每帧重建组件） */
	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> ConfirmRingMID = nullptr;
	/** 识别圈粒子组件：当前正在倒计时的那一圈（每圈新建，不复用） */
	UPROPERTY(Transient)
	TObjectPtr<UNiagaraComponent> ConfirmRingNiagara = nullptr;
	/** 演飞溅中的粒子圈：取消 / 完成后独立存在 5 秒，互不复用 */
	struct FConfirmRingNiagaraSplash
	{
		TObjectPtr<UNiagaraComponent> Component = nullptr;
		float Remaining = 0.0f;
	};
	TArray<FConfirmRingNiagaraSplash> ConfirmRingNiagaraSplashes;

	int32 PendingConfirmIndex = INDEX_NONE;
	FCalliGlyphBox PendingConfirmBox;
	/** 识别圈是否正在等待（稳定期 / 倒计时 / 取消淡出） */
	bool bConfirmActive = false;
	/** false = 完整圈稳定期；true = 圆弧正在顺时针收缩 */
	bool bConfirmCounting = false;
	float ConfirmStableElapsed = 0.0f;
	float ConfirmCountdownElapsed = 0.0f;
	float ConfirmGraceElapsed = 0.0f;
	/** 取消淡出的剩余秒数（>0 表示正在淡出） */
	float ConfirmCancelFadeRemaining = 0.0f;
	/** 生成后暂停识别的剩余秒数 */
	float ConfirmCooldownRemaining = 0.0f;

	/** 识别圈所在的纸面平面（世界）：准星是否在圈内都按这个平面算 */
	FVector ConfirmRingCenter = FVector::ZeroVector;
	FVector ConfirmRingNormal = FVector::UpVector;
	FVector ConfirmRingRight = FVector::RightVector;
	FVector ConfirmRingUp = FVector::UpVector;
	float ConfirmRingRadiusCm = 0.0f;

	/** 准星组件（纸面上的薄十字）：运行时创建，不挂碰撞 */
	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> GazeReticleMesh = nullptr;
	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> GazeReticleMID = nullptr;

	/** 准星粒子组件：仅在指定了 GazeReticleNiagaraSystem 时运行时创建（全程只有这一个） */
	UPROPERTY(Transient)
	TObjectPtr<UNiagaraComponent> GazeReticleNiagara = nullptr;

	/** 命中脉冲剩余秒数：>0 时每帧推 0→1 爬升（结尾保持满值），保持结束后推一次 0 收尾 */
	float GazeHitPulseRemaining = 0.0f;

	// ---- 眼动追踪运行时 ----
	/** StartEyeTrackingPICO 成功且当前仍在运行 */
	bool bEyeTrackingReady = false;
	/** 启动失败只警告一次，避免刷日志 */
	bool bEyeTrackingWarned = false;
	float EyeTrackingRetryRemaining = 0.0f;
	/** 本帧眼动数据是否可用（置信度够、方向有效、且在丢失宽限内） */
	bool bEyeGazeFrameValid = false;
	/** 连续丢失眼动的秒数 */
	float EyeGazeLostSeconds = 0.0f;
	FVector EyeGazeOrigin = FVector::ZeroVector;
	FVector EyeGazeDirection = FVector::ForwardVector;
	FVector EyeGazeSmoothedDirection = FVector::ForwardVector;
	bool bEyeGazeSmoothedValid = false;

	/** 准星淡入淡出的当前透明度（0~1） */
	float ReticleAlpha = 0.0f;
	/** 刚发生指尖 hit / 字迹即将销毁后的识别抑制剩余秒数 */
	float GlyphHitSuppressRemaining = 0.0f;

	/** 提示词朝向的平滑状态：绕着纸面法线转，让文字在玩家视野里始终是「正」的 */
	FQuat HintSmoothedRotation = FQuat::Identity;
	bool bHintRotationInitialized = false;

public:
	// ==================================================================
	// 13 纸面重识别
	//
	// 玩家看哪里 → 后台识别那里的纸面 → 注视停留后自动分字 + 注视确认圈倒计时生成 3D。
	// 视角变化或注视点离开纸面时重新识别。
	// ==================================================================

	/** 视角方向变化超过多少度就重新识别一次纸面（度） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|13 纸面重识别",
		meta = (ClampMin = "2.0", ClampMax = "60.0", UIMin = "6.0", UIMax = "25.0"))
	float PaperViewChangeDegrees = 12.0f;

	/** 纸面重识别：注视点超出当前纸面多少厘米也算「离开这张纸」（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|13 纸面重识别",
		meta = (ClampMin = "2.0", ClampMax = "40.0", UIMin = "5.0", UIMax = "20.0"))
	float PaperSearchMarginCm = 20.0f;

	/** 纸面重识别：视线稳定多久才发起一次识别（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|13 纸面重识别",
		meta = (ClampMin = "0.2", ClampMax = "3.0"))
	float PaperSearchHoldSeconds = 1.0f;

	/** 纸面重识别：两次识别的最小间隔（秒）；失败后逐级翻倍，直到 PaperSearchMaxBackoffSeconds */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|13 纸面重识别",
		meta = (ClampMin = "0.3", ClampMax = "5.0"))
	float PaperSearchIntervalSeconds = 1.0f;

	/** 纸面重识别：失败退避的上限（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|13 纸面重识别",
		meta = (ClampMin = "2.0", ClampMax = "30.0"))
	float PaperSearchMaxBackoffSeconds = 3.0f;

	/** 连续多少次纸面求解失败后作废旧纸面缓存（准星隐藏、提示词进入搜索态） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|13 纸面重识别",
		meta = (ClampMin = "2", ClampMax = "12"))
	int32 PaperSearchFailStreakToInvalidate = 4;

private:
	/** 纸面重识别：在纸外 / 视角变化累计时长、视线稳定累计、冷却、退避 */
	float PaperSearchOutElapsedSeconds = 0.0f;
	float PaperSearchStableSeconds = 0.0f;
	float PaperSearchCooldownSeconds = 0.0f;
	float PaperSearchBackoffSeconds = 0.0f;
	FVector PaperSearchLastDir = FVector::ZeroVector;
	/** 上一次识别失败时的视线方向：换方向后要立刻重试，不能带着旧退避干等 */
	FVector PaperSearchFailDir = FVector::ZeroVector;
	/** 连续纸面求解失败次数：连败多次说明CachedPaper指向的纸大概率已不在，作废缓存进入搜索态 */
	int32 PaperSearchFailStreak = 0;
	/** 看墙/看地板离开过纸面：看回纸面时强制重识别一次（视角碰巧回到原方向也要认） */
	bool bPaperLeftSinceSolve = false;

	/** 上一次成功识别纸面时的视线方向；视角变了多少度靠它判断 */
	FVector PaperSolvedGazeDir = FVector::ZeroVector;

public:
	// ==================================================================
	// 14 字迹触摸（指尖 hit）
	//
	// 用字迹的抓取代理盒做命中体积：每帧读 PICO 手部追踪的「拇指尖 / 食指尖」关节，
	// 食指尖进入代理盒、且这只手「拇指尖 ⇄ 食指尖」的距离大于阈值才算点触
	// （捏合拾取时两指很近，不会误触发）。
	// ==================================================================

	UPROPERTY(BlueprintAssignable, Category = "CalliMR|14 字迹触摸")
	FCalliGlyphFingertipHitSignature OnGlyphFingertipHit;

	/** 字迹正被一只手抓着，又被另一只手点触到：即将销毁 */
	UPROPERTY(BlueprintAssignable, Category = "CalliMR|14 字迹触摸")
	FCalliGlyphAboutToDestroySignature OnGlyphAboutToDestroy;

	/** 总开关 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|14 字迹触摸")
	bool bEnableGlyphTouchHit = true;

	/**
	 * 点触判定：拇指尖与食指尖的距离必须大于这个值（厘米）。
	 * 食指伸出点触时两指距离通常在 8~12cm；捏合拾取时约 0~3.4cm。
	 * 真机反馈 hit 不灵敏：拇指内收指点时两指距离常只有 4~6cm，5.0 降到 4.5 提高触发率。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|14 字迹触摸",
		meta = (ClampMin = "0.0", ClampMax = "30.0"))
	float GlyphHitMaxFingerDistanceCm = 4.5f;

	/** 点触判定时命中盒的外扩距离（厘米）：指尖擦边也算碰到，提升 hit 灵敏度 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|14 字迹触摸",
		meta = (ClampMin = "0.0", ClampMax = "10.0"))
	float GlyphHitBoxPaddingCm = 1.5f;

	/** 指尖离开后要隔多久（秒）才允许下一次 hit；防止薄字迹重叠闪烁导致重复计数 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|14 字迹触摸",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float GlyphHitReArmSeconds = 0.15f;

	/**
	 * 指尖 hit / 字迹即将销毁之后，暂停识别多久（秒）。
	 * 玩家正在和 3D 字迹交互时显然不想再识别纸面，这段时间内准星与提示词一起隐藏。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|14 字迹触摸",
		meta = (ClampMin = "0.0", ClampMax = "5.0"))
	float GlyphInteractionSuppressSeconds = 1.0f;

	/** 取某个 3D 字迹对应的动态材质实例（MR 实时生成路径） */
	UFUNCTION(BlueprintPure, Category = "CalliMR|14 字迹触摸")
	UMaterialInstanceDynamic* GetGlyphMaterialInstance(UCalliGlyphComponent* Glyph) const;

	/** 字迹最长边（厘米）；无效字迹返回 0 */
	UFUNCTION(BlueprintPure, Category = "CalliMR|14 字迹触摸")
	float GetGlyphMaxSideCm(UCalliGlyphComponent* Glyph) const;

	/**
	 * 销毁一个 3D 字迹（立即销毁，不做淡出）。
	 * 推荐用这个而不是蓝图里直接对组件调 Destroy Component：
	 * 内部会同步摘掉抓取组件、清理动态材质记录和候选状态。
	 * 需要淡出请自己在蓝图里做（先 DetachGlyphGrab，再用材质参数淡化，最后调本节点）。
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliMR|14 字迹触摸")
	bool DestroyGlyph(UCalliGlyphComponent* Glyph);

	/**
	 * 让字迹脱离手，并且之后手不能再拾取它（抓取组件一并销毁）。
	 * 适合做淡出/消散前的准备；想恢复拾取再调 EnableGlyphGrab。
	 * @return 找到字迹并已处理返回 true
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliMR|14 字迹触摸", meta = (DisplayName = "脱离抓取（不可再拾取）"))
	bool DetachGlyphGrab(UCalliGlyphComponent* Glyph);

	/**
	 * 拾取该字迹：恢复它可被手抓取（与 DetachGlyphGrab 相反）。
	 * 内部会重建抓取代理盒 + PICO 捏合抓取登记；已可抓时无副作用。
	 * @return 找到字迹并已开启抓取返回 true
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliMR|14 字迹触摸", meta = (DisplayName = "拾取该字迹（恢复抓取）"))
	bool EnableGlyphGrab(UCalliGlyphComponent* Glyph);

private:
	/** 给一个字迹绑命中盒（EnableGlyphGrab 之后调，重复调用无副作用） */
	void RegisterGlyphTouch(UCalliGlyphComponent* Glyph);

	/** 按字块找触摸状态 */
	FCalliGlyphTouchState* FindGlyphTouchState(const UCalliGlyphComponent* Glyph);

	/** 每帧推进：用 PICO 手部关节判定点触、触发回调、识别「另一只手点触抓着字迹」 */
	void UpdateGlyphTouch(float DeltaSeconds);

	/** 已注册命中的字迹状态（运行时） */
	TArray<FCalliGlyphTouchState> GlyphTouchStates;

public:
	// ==================================================================
	// 15 字迹失重漂浮（按需开启）
	//
	// 字迹默认完全静止；只有指尖 hit 过它之后才开启「呼吸式悬浮」：
	//   整页共享一条缓慢气流，每个字错开一点相位和幅度，
	//   再用弹簧跟随做出惯性，姿态只做 1° 级慢摆。
	// 抓取期间不写变换；松手后回到静止，等下一次 hit。
	// ==================================================================

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮")
	bool bEnableGlyphFloat = true;

	/** 垂直漂浮幅度（厘米，沿纸面法线）：主运动，建议 0.5~0.8 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "0.0", ClampMax = "5.0", UIMin = "0.0", UIMax = "3.0"))
	float GlyphFloatVerticalAmplitudeCm = 0.6f;

	/** 画面内左右漂浮幅度（厘米），比垂直更小更慢 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "0.0", ClampMax = "5.0", UIMin = "0.0", UIMax = "2.0"))
	float GlyphFloatLateralAmplitudeCm = 0.35f;

	/** 沿纸面法线方向的前后漂浮幅度（厘米），制造视差 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "0.0", ClampMax = "5.0", UIMin = "0.0", UIMax = "2.0"))
	float GlyphFloatDepthAmplitudeCm = 0.35f;

	/** 垂直漂浮的周期（秒）；左右/前后会自动取 11/6、9/6 倍，避免合成短循环 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "1.0", ClampMax = "30.0", UIMin = "3.0", UIMax = "12.0"))
	float GlyphFloatPeriodSeconds = 6.0f;

	/** 姿态慢摆幅度（度）：只做 1° 级，保证字仍然可读 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "0.0", ClampMax = "10.0", UIMin = "0.0", UIMax = "3.0"))
	float GlyphFloatRotWobbleDeg = 1.2f;

	/** 姿态慢摆周期（秒） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "1.0", ClampMax = "30.0", UIMin = "4.0", UIMax = "20.0"))
	float GlyphFloatRotPeriodSeconds = 10.0f;

	/** 开启悬浮后幅度从 0 渐入所需秒数 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "0.0", ClampMax = "5.0"))
	float GlyphFloatRampSeconds = 2.0f;

	/** 漂浮位移的弹簧跟随时间常数（秒）：越大越软、越有惯性 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliMR|15 字迹漂浮",
		meta = (ClampMin = "0.05", ClampMax = "2.0"))
	float GlyphFloatFollowSeconds = 0.3f;
};
