// Fill out your copyright notice in the Description page of Project Settings.

#include "CalliCameraTestActor.h"

#include "Algo/Sort.h"
#include "Async/Async.h"
#include "CalliGlyphComponent.h"
#include "CalliMountSubsystem.h"
#include "CalliPicoGrabComponent.h"
#include "CalliScanActor.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/ActorComponent.h"
#include "Components/BoxComponent.h"
#include "Components/SceneComponent.h"
#include "Components/TextRenderComponent.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/FontFace.h"
#include "Fonts/CompositeFont.h"
#include "Engine/Font.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "EyeTrackerTypes.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "HAL/FileManager.h"
#include "IXRTrackingSystem.h"
#include "ImageUtils.h"
#include "Text3DActor.h"
#include "Text3DComponent.h"
#include "Extensions/Text3DDefaultMaterialExtension.h"
#include "Kismet/GameplayStatics.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "NiagaraComponent.h"
#include "PICO_MovementFunctionLibrary.h"
#include "ProceduralMeshComponent.h"
#include "TimerManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliCam, Log, All);

namespace
{
	/**
	 * 彩色像素不算墨：墨迹默认是黑/灰（R≈G≈B），朱丝栏红线、蓝色格线、印章、彩色笔迹都是"色"。
	 * 判据用色度（max-min），不受明暗影响：纸面阴影再暗，色度也只有几级；红线/蓝线色度 60~150。
	 *
	 * 为什么必须在这里排掉：指点头这条链路关掉了插件的"去格线"（它会把 10cm 长笔画当表格线删掉，
	 * 真机大字因此缺笔），于是红格线会原样进到 Sauvola 掩膜里 —— 红线跟纸的灰度差 80~100 级，
	 * 一定被判成墨，还会把整列字串成一个 17~19cm 的大连通块。
	 */
	bool IsColoredPixel(const FColor& C)
	{
		const int32 MaxC = FMath::Max3(static_cast<int32>(C.R), static_cast<int32>(C.G), static_cast<int32>(C.B));
		const int32 MinC = FMath::Min3(static_cast<int32>(C.R), static_cast<int32>(C.G), static_cast<int32>(C.B));
		// 阈值 30 而不是 45：红线抗锯齿的边缘像素色度正好在 45 上下（实测 (116,74,71) 色度 45），
		// 卡在 45 会留下一列的 1px 残条，而 1px 残条离指点最近就会被选成"种子"。
		// 纸面（147,141,135）色度只有 12，黑墨色度 <10，30 完全不会误伤。
		return (MaxC - MinC) > 30 && MaxC > 60;
	}

	/**
	 * 带亮度下限的版本（只给「单个字块预处理」用）：
	 * 暖光下纸本身偏黄（彩度 45~60），墨迹的抗锯齿软边也会带一点暖色偏（彩度 30 左右）。
	 * 只用彩度判断会把 luma 60~80 的笔画软边整段抹成纸色——实测吃掉 26%~43% 的墨像素，
	 * 笔画因此变细变硬。这里加一条「比纸明显暗的像素一律不算彩色」的相对门限。
	 * 格线/印章都比纸亮，仍然会被判成彩色。
	 */
	bool IsColoredPixelAbove(const FColor& C, int32 MinLum)
	{
		const int32 MaxC = FMath::Max3(static_cast<int32>(C.R), static_cast<int32>(C.G), static_cast<int32>(C.B));
		const int32 MinC = FMath::Min3(static_cast<int32>(C.R), static_cast<int32>(C.G), static_cast<int32>(C.B));
		const int32 Lum = (30 * static_cast<int32>(C.R) + 59 * static_cast<int32>(C.G)
			+ 11 * static_cast<int32>(C.B)) / 100;
		return (MaxC - MinC) > 30 && MaxC > 60 && Lum > MinLum;
	}

	/**
	 * 灰世界白平衡（Gray-World White Balance）：假设场景整体平均色是灰色（R/G/B 三通道
	 * 均值应该相等），分别统计三通道均值，把每个通道按 overall_mean / channel_mean
	 * 等比缩放，逐像素 clamp 0~255。
	 *
	 * 背景：PICO Space Pro 透视相机白平衡严重偏色（实测手和桌面在相机图里被渲染成
	 * 青蓝色，实际接近肤色）。识别链路里有多处依赖颜色的门限 —— IsColoredPixel
	 * 彩色屏蔽、纸色分割、CalliScanActor 的稳健墨色提取（字框内最暗 5% 像素的中位
	 * RGB）。色偏会让这些门限集体失效（黑墨被判成"青蓝=彩色"漏掉/纸色分割漂移），
	 * 表现为一次识别生成好几个 3D 字迹；Quest3 参考版无此问题，因为其相机白平衡正常。
	 *
	 * 调用位置约定：
	 * * 只对「进入识别的矫正图」生效：在纸面求解（双目/NCC/平面几何，灰度域，不
	 *   受颜色影响）完成之后、墨迹识别/掩膜/材质取色之前调用；
	 * * 落盘的原始 PNG 不经过这里：DumpStereoFrameToDisk 用的是求解前的深拷贝，
	 *   保持原始色偏方便对比；
	 * * CalliScanActor 的稳健墨色提取发生在白平衡之后，提取到的是「去色偏后」的
	 *   墨色 —— 这是期望行为，3D 字块用去偏后的颜色渲染，更接近真实墨色。
	 *
	 * 纯函数：只改传入数组，无副作用。通道均值趋近 0（极端黑场）时该通道不缩放，
	 * 避免除零后把噪声放大到爆表。
	 */
	void GrayWorldWhiteBalance(TArray<FColor>& Pixels)
	{
		if (Pixels.Num() <= 0)
		{
			return;
		}

		double SumR = 0.0;
		double SumG = 0.0;
		double SumB = 0.0;
		for (const FColor& C : Pixels)
		{
			SumR += C.R;
			SumG += C.G;
			SumB += C.B;
		}

		const double MeanR = SumR / Pixels.Num();
		const double MeanG = SumG / Pixels.Num();
		const double MeanB = SumB / Pixels.Num();
		const double OverallMean = (MeanR + MeanG + MeanB) / 3.0;

		// 均值 < 1（0~255 量级下几乎是纯黑）时视为不可信，按 1.0 跳过
		const double ScaleR = (MeanR > 1.0) ? OverallMean / MeanR : 1.0;
		const double ScaleG = (MeanG > 1.0) ? OverallMean / MeanG : 1.0;
		const double ScaleB = (MeanB > 1.0) ? OverallMean / MeanB : 1.0;

		for (FColor& C : Pixels)
		{
			C.R = static_cast<uint8>(FMath::Clamp(C.R * ScaleR + 0.5, 0.0, 255.0));
			C.G = static_cast<uint8>(FMath::Clamp(C.G * ScaleG + 0.5, 0.0, 255.0));
			C.B = static_cast<uint8>(FMath::Clamp(C.B * ScaleB + 0.5, 0.0, 255.0));
		}
	}

	/**
	 * 往程序化网格里追加一个轴对齐长方体（准星十字就是两根这样的细梁拼出来的）。
	 * 每个面正反两套绕序都写一遍：顶点色材质不一定是双面的，写一遍有一半的梁会看不见。
	 */
	void AppendBox(TArray<FVector>& Verts, TArray<int32>& Tris, TArray<FVector>& Normals,
		TArray<FLinearColor>& Colors, const FVector& Min, const FVector& Max, const FLinearColor& Color)
	{
		const FVector C[8] = {
			FVector(Min.X, Min.Y, Min.Z), FVector(Max.X, Min.Y, Min.Z),
			FVector(Min.X, Max.Y, Min.Z), FVector(Max.X, Max.Y, Min.Z),
			FVector(Min.X, Min.Y, Max.Z), FVector(Max.X, Min.Y, Max.Z),
			FVector(Min.X, Max.Y, Max.Z), FVector(Max.X, Max.Y, Max.Z) };

		static const int32 Faces[6][4] = {
			{ 0, 2, 3, 1 }, { 4, 5, 7, 6 }, { 0, 1, 5, 4 },
			{ 2, 6, 7, 3 }, { 0, 4, 6, 2 }, { 1, 3, 7, 5 } };

		const int32 Base = Verts.Num();
		for (int32 I = 0; I < 8; ++I)
		{
			Verts.Add(C[I]);
			Normals.Add(FVector::UpVector);
			Colors.Add(Color);
		}

		for (int32 F = 0; F < 6; ++F)
		{
			const int32* Q = Faces[F];
			Tris.Append({ Base + Q[0], Base + Q[1], Base + Q[2] });
			Tris.Append({ Base + Q[0], Base + Q[2], Base + Q[3] });
			Tris.Append({ Base + Q[0], Base + Q[2], Base + Q[1] });
			Tris.Append({ Base + Q[0], Base + Q[3], Base + Q[2] });
		}
	}

	/** 两个候选框的交并比：把「注视锁定框」映射到插件给出的某个候选序号用 */
	float GlyphBoxIoU(const FCalliGlyphBox& A, const FCalliGlyphBox& B)
	{
		const int32 InterW = FMath::Min(A.X1, B.X1) - FMath::Max(A.X0, B.X0);
		const int32 InterH = FMath::Min(A.Y1, B.Y1) - FMath::Max(A.Y0, B.Y0);
		if (InterW <= 0 || InterH <= 0)
		{
			return 0.0f;
		}
		const float Inter = static_cast<float>(InterW * InterH);
		const float Union = static_cast<float>(A.Area() + B.Area()) - Inter;
		return Union > KINDA_SMALL_NUMBER ? Inter / Union : 0.0f;
	}
}

ACalliCameraTestActor::ACalliCameraTestActor()
{
	PrimaryActorTick.bCanEverTick = true;
}

void ACalliCameraTestActor::BeginPlay()
{
	Super::BeginPlay();

	// 构建时间戳：用来确认头显上跑的 APK 是不是最新代码（真机排障第一步先对它）
	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 构建时间: %s %s"), ANSI_TO_TCHAR(__DATE__), ANSI_TO_TCHAR(__TIME__));

	if (!FMath::IsNearlyZero(PaperPlaneLiftCm, 0.01f))
	{
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] PaperPlaneLiftCm = %.2fcm：纸面/字块/准星统一沿法线抬升（贴纸过紧可调小）"),
			PaperPlaneLiftCm);
	}

	// 高度补偿的**运行时实际值**全部打一遍。
	// 关卡实例会把属性值序列化进 .umap，改 CDO 默认值对已放置的实例无效；
	// 现场如果看到「凭空多了 8cm」，多半是这里残留了旧标定值，而不是代码里加了常数。
	//   PaperPlaneLiftCm       → 纸面/字块整体沿法线抬（不影响准星）
	//   EffectSurfaceOffsetCm  → 只抬准星 + 识别圈（不影响纸面/字块）
	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 纸面高度补偿（运行时值）：PaperPlaneLiftCm=%.2fcm（纸面/字块），"
			"EffectSurfaceOffsetCm=%.2fcm（仅准星/识别圈，正=朝观者）"),
		PaperPlaneLiftCm, EffectSurfaceOffsetCm);
	if (!FMath::IsNearlyZero(EffectSurfaceOffsetCm, 0.5f))
	{
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] EffectSurfaceOffsetCm=%.2fcm 非 0：准星/识别圈会整体离开纸面这么多；"
				"先调回 0 再判断纸面贴合"),
			EffectSurfaceOffsetCm);
	}

	// 注视来源按细节面板里的枚举走（默认 HeadCenter）。两条链路分工固定：
	// 纸面求解/认纸一律用头部正前方（GetHeadRay），眼动只决定准星落在纸上哪个字。
	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 注视来源：%s"),
		GazeSource == ECalliGazeSource::EyeTracking
			? TEXT("眼动追踪（选字）+ 头动（求解）")
			: TEXT("头动（头显前方固定射线）"));

	// 眼动追踪：仅注视来源为 EyeTracking 时才启动（HeadCenter 下这里直接返回）。
	EnsurePicoEyeTracking(0.0f);

	// 应用生命周期（切后台/回前台）由蓝图接管：C++ 不监听 FCoreDelegates，不自动停/启相机。

	// 相机只允许 BP 显式调用 StartCamera 启动：C++ 内部不再有任何自动启动路径
	// （2026-12-11 起 bAutoStartCamera/StartDelaySeconds 已删除，首次安装授权弹窗的
	//  前后台抖动期间 C++ 抢跑建链正是 -10 撞车的源头，现在完全交给 BP 控制时序）
	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 待机中：等待 BP 调用 StartCamera 才会开相机"));
}

void ACalliCameraTestActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	StopCamera();
	ReleaseReadback();
	RestorePawnInput();

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(WarmupTimerHandle);
	}

	// 运行时建的提示文字不是默认子对象，要显式销毁
	if (IsValid(ScanHintTextActor))
	{
		ScanHintTextActor->Destroy();
	}
	ScanHintTextActor = nullptr;

	Super::EndPlay(EndPlayReason);
}

void ACalliCameraTestActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	// 异步建链在途计时：正常创建 0.3 秒内回调；超过 5 秒还没回来视为引擎侧操作卡死
	//（授权弹窗疯狂切换前后台等极端现场），强制复位让下一次 StartCameraInternal 重建
	if (bPicoAsyncPending)
	{
		PicoAsyncPendingSeconds += DeltaSeconds;
		if (PicoAsyncPendingSeconds > 5.0f)
		{
			UE_LOG(LogCalliCam, Warning,
				TEXT("[CalliCam] 相机异步建链 %.1f 秒无回调，引擎侧操作疑似卡死，强制复位重建"), PicoAsyncPendingSeconds);
			bPicoAsyncPending = false;
			PicoAsyncPendingSeconds = 0.0f;
			DestroyPicoEye(LeftPicoEye);
			DestroyPicoEye(RightPicoEye);
			PicoSetupStage = EPicoCameraSetupStage::None;
		}
	}
	else
	{
		PicoAsyncPendingSeconds = 0.0f;
	}

	// 后台自动解算纸面位姿：启动后就能用，不需要玩家先按任何键
	UpdateAutoCalibration(DeltaSeconds);

	// 生成后冻结识别 / 指尖 hit 抑制的倒计时
	ConfirmCooldownRemaining = FMath::Max(0.0f, ConfirmCooldownRemaining - DeltaSeconds);
	GlyphHitSuppressRemaining = FMath::Max(0.0f, GlyphHitSuppressRemaining - DeltaSeconds);

	// 眼动追踪：启动/重试 + 本帧数据采样（平滑、置信度、丢失宽限）
	EnsurePicoEyeTracking(DeltaSeconds);
	UpdateEyeGaze(DeltaSeconds);

	// 把眼动射线喂给虚拟纸和掌中菜单（这两个交互目标之前一直退回相机朝向）
	PushEyeGazeToPaperWorld();

	// 实时识别总开关：关闭瞬间取消进行中的识别会话/识别圈，相机不停
	const bool bRecognitionAllowed = IsRealtimeRecognitionAllowed();
	if (!bRecognitionAllowed && bRecognitionWasAllowed)
	{
		if (bPointerSessionActive)
		{
			EndPointerSession(TEXT("实时识别已关闭"), FLinearColor(1.0f, 0.8f, 0.15f));
		}
		else if (bConfirmActive)
		{
			CancelConfirmCountdown();
		}
	}
	bRecognitionWasAllowed = bRecognitionAllowed;

	// 注视停留：够了就自动发起扫描
	UpdateGazeDwell(DeltaSeconds);

	// 准星：把「现在正前方指向纸上哪一点」画出来（停留计时/扫描中会变色）
	UpdateGazeReticle(DeltaSeconds);

	// 识别成功脉冲：每帧把衰减值推给准星粒子（参数不存在时无害）
	UpdateGazeHitPulse(DeltaSeconds);

	BlockPawnLocomotionInput();

	// 状态机放在读回之后：这一帧刚解出来的纸面/识别结果，能在同一帧推进到下一步
	TickScanSession(DeltaSeconds);

	// 识别圈独立于识别会话：识别已经结束，只剩「注视停留倒计时」这件事
	if (!bPointerSessionActive)
	{
		UpdateConfirmCountdown(DeltaSeconds);
	}

	// 刚生成的字块从纸面往上浮（每个字各自计时）
	UpdateGlyphRise(DeltaSeconds);

	// 落定且没被抓的字迹失重漂浮（抓着的字绝不写变换）
	UpdateGlyphFloat(DeltaSeconds);

	// 指尖点触字迹（伸食指点，不是捏合抓取）
	UpdateGlyphTouch(DeltaSeconds);

	UpdateHintText(DeltaSeconds);

	UpdateStatusLog(DeltaSeconds);
}

// ======================================================================
// 启动与停止
// ======================================================================

void ACalliCameraTestActor::StartCamera()
{
	// 相机唯一入口：只有 BP 调这里才能开相机/开识别。
	// 相机权限由蓝图负责申请（BP_Passthrough 已在 StartCamera 之前申请），C++ 不再检查/请求。
	StartCameraInternal();
	bCameraRequested = true;

	// 提示词只在相机启动后才创建：没开相机时不该有「请看向纸面」之类的文字。
	if (bShowScanHint)
	{
		CreateHintTextComponent();
	}
}

void ACalliCameraTestActor::StopCamera()
{
	bCameraRequested = false;
	StopCameraInternal();
	bBusy = false;
	bReadbackPending = false;
	ReleaseReadback();

	// 停相机等于放弃这一发识别：状态机也一起归零，但已经生成的字迹保留。
	// 同时作废还在后台跑的求解，避免它回来之后又去摆 Actor / 发起识别
	bPointerSessionActive = false;
	bGazeSessionActive = false;
	bCalibrationOnly = false;
	GazeDwellAccum = 0.0f;
	HideConfirmRing();
	++SolveGeneration;
	ResetScanPhaseToIdle();

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(WarmupTimerHandle);
	}
}

namespace
{
	/** latent 调用需要一个自增 UUID，保证每次请求都生成新的 latent action */
	int32 GCalliPicoLatentUUID = 0;
}

bool ACalliCameraTestActor::BeginPicoCameraSetup()
{
	if (PicoSetupStage != EPicoCameraSetupStage::None
		&& PicoSetupStage != EPicoCameraSetupStage::Failed)
	{
		// 已经在建链或已就绪
		return true;
	}

	if (!UPICOCameraFunctionLibrary::IsCameraImageSupported())
	{
		UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 当前设备/PICO 运行时不支持相机图像扩展"));
		PicoSetupStage = EPicoCameraSetupStage::Failed;
		return false;
	}

	// 枚举世界朝向的彩色透视相机
	FPICOCameraPropertyFilter Filter;
	Filter.bFilterByFacing = true;
	Filter.Facing = EPICOCameraFacing::World;
	Filter.bFilterByCameraType = true;
	Filter.CameraType = EPICOCameraType::PassthroughColor;

	TArray<int64> CameraIds;
	if (!UPICOCameraFunctionLibrary::EnumerateAvailableCameras(Filter, CameraIds) || CameraIds.Num() == 0)
	{
		// 部分系统不实现属性过滤：退回不带过滤的枚举，再按属性分类
		FPICOCameraPropertyFilter Fallback;
		CameraIds.Reset();
		UPICOCameraFunctionLibrary::EnumerateAvailableCameras(Fallback, CameraIds);
	}

	if (CameraIds.Num() == 0)
	{
		UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 没有枚举到任何 PICO 相机"));
		PicoSetupStage = EPicoCameraSetupStage::Failed;
		return false;
	}

	LeftPicoEye = FCalliPicoEyeCamera();
	RightPicoEye = FCalliPicoEyeCamera();

	for (int64 CameraId : CameraIds)
	{
		EPICOCameraFacing Facing = EPICOCameraFacing::None;
		EPICOCameraPosition Position = EPICOCameraPosition::None;
		EPICOCameraType Type = EPICOCameraType::None;
		bool bSupportsFacing = false, bSupportsPosition = false, bSupportsType = false;
		UPICOCameraFunctionLibrary::GetCameraProperties(CameraId, Facing, Position, Type,
			bSupportsFacing, bSupportsPosition, bSupportsType);

		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 发现相机 %lld：位置=%d 类型=%d"),
			static_cast<long long>(CameraId), static_cast<int32>(Position), static_cast<int32>(Type));

		if (Position == EPICOCameraPosition::Left && LeftPicoEye.CameraId < 0)
		{
			LeftPicoEye.CameraId = CameraId;
		}
		else if (Position == EPICOCameraPosition::Right && RightPicoEye.CameraId < 0)
		{
			RightPicoEye.CameraId = CameraId;
		}
		else if (LeftPicoEye.CameraId < 0)
		{
			LeftPicoEye.CameraId = CameraId;
		}
		else if (RightPicoEye.CameraId < 0)
		{
			RightPicoEye.CameraId = CameraId;
		}
	}

	if (LeftPicoEye.CameraId < 0 && RightPicoEye.CameraId >= 0)
	{
		LeftPicoEye.CameraId = RightPicoEye.CameraId;
		RightPicoEye.CameraId = -1;
	}

	if (LeftPicoEye.CameraId < 0)
	{
		UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 没有可用的主相机"));
		PicoSetupStage = EPicoCameraSetupStage::Failed;
		return false;
	}

	if (bUseStereoCapture && RightPicoEye.CameraId >= 0)
	{
		bStereoCaptureActive = true;
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 双目 PICO 相机已找到，开始异步建链（左 %lld / 右 %lld）"),
			static_cast<long long>(LeftPicoEye.CameraId), static_cast<long long>(RightPicoEye.CameraId));
	}
	else
	{
		RightPicoEye.CameraId = -1;
		bStereoCaptureActive = false;
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 只有单目可用 → 无法求解纸面位姿，退回虚拟面板路径"));
	}

	PicoSetupStage = EPicoCameraSetupStage::CreatingLeftDevice;
	RequestPicoDevice(LeftPicoEye.CameraId, &LeftPicoEye);
	return true;
}

void ACalliCameraTestActor::RequestPicoDevice(int64 CameraId, FCalliPicoEyeCamera* Eye)
{
	if (!Eye)
	{
		return;
	}
	if (bPicoAsyncPending)
	{
		// 保险丝：上一个异步请求还没回调时绝不再叠加发起 —— 即使状态机被意外破坏，
		// 这里也能挡住「两次 CreateCameraDeviceAsync 撞车 → -10 → 孤儿句柄」（首次安装卡死的根因）。
		// 真在途的回调 5 秒内必到（Tick 超时兜底会强制复位），不会永久卡死
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 异步建链请求仍在途，拒绝叠加发起相机设备创建（等待回调或 5 秒超时复位）"));
		return;
	}
	Eye->CameraId = CameraId;
	bPicoAsyncSuccess = false;
	PicoAsyncDeviceOut = FPICOCameraDeviceHandle();
	bPicoAsyncPending = true;

	FLatentActionInfo LatentInfo;
	LatentInfo.CallbackTarget = this;
	LatentInfo.ExecutionFunction = FName(TEXT("OnPicoCameraAsyncStep"));
	LatentInfo.Linkage = 0;
	LatentInfo.UUID = ++GCalliPicoLatentUUID;
	UPICOCameraFunctionLibrary::CreateCameraDeviceAsync(this, CameraId, LatentInfo,
		bPicoAsyncSuccess, PicoAsyncDeviceOut);
}

void ACalliCameraTestActor::RequestPicoSession(FCalliPicoEyeCamera* Eye)
{
	if (!Eye || !Eye->bDeviceValid)
	{
		return;
	}
	if (bPicoAsyncPending)
	{
		// 同 RequestPicoDevice 的保险丝：会话创建也不允许与在途请求叠加
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 异步建链请求仍在途，拒绝叠加发起采集会话创建（等待回调或 5 秒超时复位）"));
		return;
	}

	int32 W = 0, H = 0;
	if (!PickPicoResolution(Eye->CameraId, RequestWidth, RequestHeight, W, H))
	{
		W = RequestWidth;
		H = RequestHeight;
	}

	FPICOCameraCaptureConfig Config;
	Config.Resolution = FIntPoint(W, H);
	Config.ImageFormat = EPICOCameraImageFormat::RGBA_8888;
	Config.TransferType = EPICOCameraDataTransferType::RawBuffer;
	Config.CameraModel = EPICOCameraModel::Pinhole;
	Config.FPS = (RequestMaxFramerate >= 60) ? EPICOCameraImageFPS::FPS_60 : EPICOCameraImageFPS::FPS_30;

	Eye->Width = W;
	Eye->Height = H;

	bPicoAsyncSuccess = false;
	PicoAsyncSessionOut = FPICOCameraCaptureSessionHandle();
	bPicoAsyncPending = true;

	FLatentActionInfo LatentInfo;
	LatentInfo.CallbackTarget = this;
	LatentInfo.ExecutionFunction = FName(TEXT("OnPicoCameraAsyncStep"));
	LatentInfo.Linkage = 0;
	LatentInfo.UUID = ++GCalliPicoLatentUUID;
	UPICOCameraFunctionLibrary::CreateCaptureSessionAsync(this, Eye->Device, Config, LatentInfo,
		bPicoAsyncSuccess, PicoAsyncSessionOut);
}

void ACalliCameraTestActor::OnPicoCameraAsyncStep()
{
	// 先摘掉在途标记再处理结果：之后所有「能不能销毁重建」的判断都依赖它
	bPicoAsyncPending = false;

	switch (PicoSetupStage)
	{
	case EPicoCameraSetupStage::CreatingLeftDevice:
		if (!bPicoAsyncSuccess || !PicoAsyncDeviceOut.IsValid())
		{
			UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 左目相机设备创建失败"));
			PicoSetupStage = EPicoCameraSetupStage::Failed;
			return;
		}
		LeftPicoEye.Device = PicoAsyncDeviceOut;
		LeftPicoEye.bDeviceValid = true;
		PicoSetupStage = EPicoCameraSetupStage::CreatingLeftSession;
		RequestPicoSession(&LeftPicoEye);
		break;

	case EPicoCameraSetupStage::CreatingLeftSession:
		if (!bPicoAsyncSuccess || !PicoAsyncSessionOut.IsValid())
		{
			UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 左目采集会话创建失败"));
			PicoSetupStage = EPicoCameraSetupStage::Failed;
			return;
		}
		LeftPicoEye.Session = PicoAsyncSessionOut;
		LeftPicoEye.bSessionValid = true;
		StartPicoCapture(LeftPicoEye);

		if (bStereoCaptureActive && RightPicoEye.CameraId >= 0)
		{
			PicoSetupStage = EPicoCameraSetupStage::CreatingRightDevice;
			RequestPicoDevice(RightPicoEye.CameraId, &RightPicoEye);
		}
		else
		{
			PicoSetupStage = EPicoCameraSetupStage::Ready;
			LogSupportedResolutions();
			UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] PICO 相机就绪（单目）"));
		}
		break;

	case EPicoCameraSetupStage::CreatingRightDevice:
		if (!bPicoAsyncSuccess || !PicoAsyncDeviceOut.IsValid())
		{
			UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 右目相机设备创建失败 → 退回单目"));
			RightPicoEye = FCalliPicoEyeCamera();
			bStereoCaptureActive = false;
			PicoSetupStage = EPicoCameraSetupStage::Ready;
			LogSupportedResolutions();
			break;
		}
		RightPicoEye.Device = PicoAsyncDeviceOut;
		RightPicoEye.bDeviceValid = true;
		PicoSetupStage = EPicoCameraSetupStage::CreatingRightSession;
		RequestPicoSession(&RightPicoEye);
		break;

	case EPicoCameraSetupStage::CreatingRightSession:
		if (!bPicoAsyncSuccess || !PicoAsyncSessionOut.IsValid())
		{
			UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 右目采集会话创建失败 → 退回单目"));
			DestroyPicoEye(RightPicoEye);
			bStereoCaptureActive = false;
			PicoSetupStage = EPicoCameraSetupStage::Ready;
			LogSupportedResolutions();
			break;
		}
		RightPicoEye.Session = PicoAsyncSessionOut;
		RightPicoEye.bSessionValid = true;
		StartPicoCapture(RightPicoEye);
		PicoSetupStage = EPicoCameraSetupStage::Ready;
		LogSupportedResolutions();
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] PICO 双目相机就绪"));
		break;

	default:
		break;
	}
}

void ACalliCameraTestActor::StartPicoCapture(FCalliPicoEyeCamera& Eye)
{
	if (!Eye.bSessionValid || Eye.bCapturing)
	{
		return;
	}
	Eye.bCapturing = UPICOCameraFunctionLibrary::BeginCameraCapture(Eye.Session);
	Eye.LastCaptureTime = FTimespan::Zero();
	if (!Eye.bCapturing)
	{
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] BeginCameraCapture 失败（相机 %lld）"),
			static_cast<long long>(Eye.CameraId));
	}
}

void ACalliCameraTestActor::StopPicoCapture(FCalliPicoEyeCamera& Eye)
{
	if (Eye.bSessionValid && Eye.bCapturing)
	{
		UPICOCameraFunctionLibrary::EndCameraCapture(Eye.Session);
	}
	Eye.bCapturing = false;
}

void ACalliCameraTestActor::DestroyPicoEye(FCalliPicoEyeCamera& Eye)
{
	StopPicoCapture(Eye);
	if (Eye.bSessionValid)
	{
		UPICOCameraFunctionLibrary::DestroyCaptureSession(Eye.Session);
	}
	if (Eye.bDeviceValid)
	{
		UPICOCameraFunctionLibrary::DestroyCameraDevice(Eye.Device);
	}
	Eye = FCalliPicoEyeCamera();
}

bool ACalliCameraTestActor::PickPicoResolution(int64 CameraId, int32 DesiredWidth, int32 DesiredHeight,
	int32& OutWidth, int32& OutHeight) const
{
	OutWidth = 0;
	OutHeight = 0;

	FPICOCameraSupportedResolutions Supported;
	if (!UPICOCameraFunctionLibrary::GetSupportedResolutions(CameraId, Supported) || Supported.Resolutions.Num() == 0)
	{
		return false;
	}

	const double DesiredAspect = (DesiredHeight > 0)
		? static_cast<double>(DesiredWidth) / static_cast<double>(DesiredHeight)
		: 4.0 / 3.0;
	const double DesiredPixels = static_cast<double>(FMath::Max(1, DesiredWidth)) * DesiredHeight;

	FIntPoint Best = Supported.Resolutions[0];
	double BestScore = TNumericLimits<double>::Max();
	for (const FIntPoint& Res : Supported.Resolutions)
	{
		if (Res.X <= 0 || Res.Y <= 0)
		{
			continue;
		}
		const double Aspect = static_cast<double>(Res.X) / static_cast<double>(Res.Y);
		const double AspectPenalty = FMath::Abs(Aspect - DesiredAspect);
		const double PixelPenalty = FMath::Abs(static_cast<double>(Res.X) * Res.Y - DesiredPixels)
			/ static_cast<double>(FMath::Max(1.0, DesiredPixels));
		const double Score = AspectPenalty * 4.0 + PixelPenalty;
		if (Score < BestScore)
		{
			BestScore = Score;
			Best = Res;
		}
	}

	OutWidth = Best.X;
	OutHeight = Best.Y;
	return true;
}

bool ACalliCameraTestActor::ConvertPicoImage(const FPICOCameraImageData& Image, TArray<FColor>& OutPixels,
	int32& OutWidth, int32& OutHeight) const
{
	OutPixels.Reset();
	OutWidth = 0;
	OutHeight = 0;

	const int32 W = Image.Width;
	const int32 H = Image.Height;
	if (W <= 0 || H <= 0 || Image.Buffer.Num() == 0)
	{
		return false;
	}

	const int32 Bpp = Image.BytesPerPixel > 0 ? Image.BytesPerPixel : 4;
	const int32 RowBytes = Image.Stride > 0 ? Image.Stride : W * Bpp;
	if (RowBytes < W * Bpp || Image.Buffer.Num() < RowBytes * H)
	{
		return false;
	}

	OutPixels.SetNumUninitialized(W * H);
	const uint8* Src = Image.Buffer.GetData();

	for (int32 Y = 0; Y < H; ++Y)
	{
		const int32 SrcY = bFlipImageVertically ? (H - 1 - Y) : Y;
		const uint8* SrcRow = Src + static_cast<int64>(SrcY) * RowBytes;
		FColor* DstRow = OutPixels.GetData() + static_cast<int64>(Y) * W;

		if (Bpp >= 4)
		{
			for (int32 X = 0; X < W; ++X)
			{
				const uint8* P = SrcRow + X * Bpp;
				// PICO 返回 RGBA，FColor 内存序是 BGRA：交换 R/B
				DstRow[X] = FColor(P[2], P[1], P[0], P[3]);
			}
		}
		else
		{
			for (int32 X = 0; X < W; ++X)
			{
				const uint8* P = SrcRow + X * Bpp;
				DstRow[X] = FColor(P[0], P[1], P[2], 255);
			}
		}
	}

	OutWidth = W;
	OutHeight = H;
	return true;
}

bool ACalliCameraTestActor::ComposePicoEyePose(const FPICOCameraExtrinsics& Extrinsics,
	FVector& OutLocation, FRotator& OutRotation, FCalliEyeCapture& OutDiag) const
{
	FVector HeadPos = FVector::ZeroVector;
	FQuat HeadRot = FQuat::Identity;
	if (!GetHeadPose(HeadPos, HeadRot))
	{
		return false;
	}
	OutDiag.HeadPosition = HeadPos;
	OutDiag.HeadRotation = HeadRot;
	OutDiag.RawLocalRot = Extrinsics.Pose.GetRotation();

	// 外参是「相对 HMD」的位置（cm）与朝向，直接叠加到 HMD 世界位姿上。
	// 注意：插件对旋转和平移用的是同一套「按 OpenXR 约定解释」的转换（ToFQuat/ToFVector），
	// 而 PICO 实际给的是相机系约定——于是旋转差一个绕局部 Y 的 180°（下面的 CameraAxisFix），
	// 位置同样差这 180°：前向分量符号被翻转（+4cm 变 -4cm）、左右分量不变、上下分量翻转。
	// 只修旋转不修位置的后果：左右目相机位置整体后移约 8cm（2×镜头前移量），
	// 解算出的纸面整体向玩家一侧浮起约 8cm——桌面纸上浮 8cm、墙纸向玩家偏 8cm，
	// 且偏移恒定不随距离变（基线/深度本身不受影响，因为左右分量恰好幸存）。
	// 所以位置向量必须先做同一个 180°Y 基变换再叠加。
	const FQuat CameraAxisFix(FVector(0.0f, 1.0f, 0.0f), PI);
	const FVector LocalPos = CameraAxisFix.RotateVector(Extrinsics.Pose.GetLocation());
	const FQuat LocalRot = Extrinsics.Pose.GetRotation();
	OutDiag.RawLocalPos = Extrinsics.Pose.GetLocation();
	OutDiag.FixedLocalPos = LocalPos;
	// 实机校准用的人工修正（头部本地系，默认 0 = 不修正）
	OutLocation = HeadPos + HeadRot.RotateVector(LocalPos + PicoCameraPosOffsetLocal);

	// PICO 相机外参的朝向用的是「相机系」约定（X 向右、Y 向下、Z 向前），
	// 而插件已经按 OpenXR（X 右、Y 上、Z 后）把它转成了 UE 旋转，两者正好差一个
	// 「绕相机局部 Y 轴 180°」的基变换。不补这一下，相机世界朝向会被整体翻到脑后
	// （实测 Q≈绕 -Y 165°，等于头部俯仰再叠 180°），于是：
	//   头动射线算出的注视点全在相机后面（日志「注视点不在左目视锥内」），
	//   纸面位姿被缓存到头后面，每帧「注视点已离开当前纸面」→ 反复重识别、准星永不出现。
	const FQuat WorldRot = (HeadRot * LocalRot * CameraAxisFix).GetNormalized();
	OutRotation = WorldRot.Rotator();
	return true;
}

bool ACalliCameraTestActor::StartCameraInternal()
{
	if (LeftPicoEye.bCapturing && (!bStereoCaptureActive || RightPicoEye.bCapturing))
	{
		return true;
	}

	// 正在异步建链：让调用方继续等，别重复发起
	if (PicoSetupStage != EPicoCameraSetupStage::None
		&& PicoSetupStage != EPicoCameraSetupStage::Ready
		&& PicoSetupStage != EPicoCameraSetupStage::Failed)
	{
		return true;
	}

	if (PicoSetupStage == EPicoCameraSetupStage::Ready)
	{
		// 已建好但采集被停了：直接重新开始采集
		StartPicoCapture(LeftPicoEye);
		if (bStereoCaptureActive)
		{
			StartPicoCapture(RightPicoEye);
		}
		if (LeftPicoEye.bCapturing && (!bStereoCaptureActive || RightPicoEye.bCapturing))
		{
			return true;
		}

		// Ready 但 BeginCameraCapture 起不来 = 会话/设备已被系统回收（旧句柄失效）。
		// 不能停留在这个分支空转（症状就是「一直正在搜索」）：销毁后整套重建。
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 相机会话失效（BeginCameraCapture 失败），销毁旧句柄后整套重建"));
		DestroyPicoEye(LeftPicoEye);
		DestroyPicoEye(RightPicoEye);
		PicoSetupStage = EPicoCameraSetupStage::None;
		return BeginPicoCameraSetup();
	}

	if (PicoSetupStage == EPicoCameraSetupStage::Failed)
	{
		PicoSetupStage = EPicoCameraSetupStage::None;
	}

	return BeginPicoCameraSetup();
}

void ACalliCameraTestActor::StopCameraInternal()
{
	StopPicoCapture(LeftPicoEye);
	StopPicoCapture(RightPicoEye);
}

void ACalliCameraTestActor::RequestScan(const FString& Reason)
{
	if (bBusy)
	{
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 正在处理上一帧，忽略本次触发（%s）"), *Reason);
		return;
	}

	const bool bReady = LeftPicoEye.bCapturing && (!bStereoCaptureActive || RightPicoEye.bCapturing);
	if (!bReady)
	{
		if (!StartCameraInternal())
		{
			return;
		}

		bBusy = true;
		ReadbackRetryCount = 0;
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] %s 触发：相机刚启动，等待建链并预热"), *Reason);
		GetWorldTimerManager().SetTimer(WarmupTimerHandle, this, &ACalliCameraTestActor::HandleWarmupTimer,
			FMath::Max(0.0f, CaptureWarmupSeconds), false);
		return;
	}

	bBusy = true;
	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] %s 触发：相机在播，立即取帧"), *Reason);
	BeginReadback();
}

void ACalliCameraTestActor::HandleWarmupTimer()
{
	const bool bReady = LeftPicoEye.bCapturing && (!bStereoCaptureActive || RightPicoEye.bCapturing);
	if (!bReady)
	{
		// 建链是异步的，latent 回调可能还没到：短间隔轮询，最多等约 10 秒
		if (++ReadbackRetryCount <= 50)
		{
			GetWorldTimerManager().SetTimer(WarmupTimerHandle, this, &ACalliCameraTestActor::HandleWarmupTimer, 0.2f, false);
			return;
		}
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 预热结束时相机仍未就绪，本次扫描放弃"));
		bBusy = false;
		ResetScanPhaseToIdle();
		return;
	}

	BeginReadback();
}

void ACalliCameraTestActor::CaptureEyeState(const FCalliPicoEyeCamera& Eye, FCalliEyeCapture& Out)
{
	Out = FCalliEyeCapture();
	if (!Eye.bSessionValid)
	{
		return;
	}

	FPICOCameraIntrinsics Intrinsics;
	if (UPICOCameraFunctionLibrary::GetCameraIntrinsics(Eye.Session, Intrinsics)
		&& Intrinsics.FocalLength.X > 0.0)
	{
		Out.FocalLength = Intrinsics.FocalLength;
		Out.PrincipalPoint = Intrinsics.PrincipalPoint;
		Out.CameraFOV = Intrinsics.FOV;
	}

	FPICOCameraExtrinsics Extrinsics;
	if (UPICOCameraFunctionLibrary::GetCameraExtrinsics(Eye.Session, Extrinsics))
	{
		FVector CamLoc = FVector::ZeroVector;
		FRotator CamRot = FRotator::ZeroRotator;
		FCalliEyeCapture Diag = Out;
		if (ComposePicoEyePose(Extrinsics, CamLoc, CamRot, Diag))
		{
			Out.Position = CamLoc;
			Out.Rotation = CamRot.Quaternion();
			Out.HeadPosition = Diag.HeadPosition;
			Out.HeadRotation = Diag.HeadRotation;
			Out.RawLocalPos = Diag.RawLocalPos;
			Out.FixedLocalPos = Diag.FixedLocalPos;
			Out.RawLocalRot = Diag.RawLocalRot;
		}
	}

	Out.TimestampSeconds = FPlatformTime::Seconds();
	Out.bValid = Out.FocalLength.X > 0.0;
}

void ACalliCameraTestActor::BeginReadback()
{
	if (!bBusy)
	{
		return;
	}

	// 相机还没就绪：短间隔重试（建链/预热完成后再取帧）
	const bool bReady = LeftPicoEye.bCapturing && (!bStereoCaptureActive || RightPicoEye.bCapturing);
	if (!bReady)
	{
		if (ReadbackRetryCount++ < 50)
		{
			GetWorldTimerManager().SetTimer(ReadbackRetryTimerHandle, this, &ACalliCameraTestActor::RetryReadback, 0.1f, false);
		}
		else
		{
			UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 等待相机就绪超时，本次扫描放弃"));
			bBusy = false;
			ResetScanPhaseToIdle();
		}
		return;
	}

	TArray<FColor> LeftPixels;
	TArray<FColor> RightPixels;
	int32 LeftWidth = 0, LeftHeight = 0;
	int32 RightWidth = 0, RightHeight = 0;
	bool bLeftOk = false;
	bool bRightOk = false;

	// 先抓左目（主目）
	if (LeftPicoEye.bSessionValid)
	{
		FPICOCameraImageData Image;
		if (UPICOCameraFunctionLibrary::AcquireCameraImage(LeftPicoEye.Session, LeftPicoEye.LastCaptureTime, Image))
		{
			LeftPicoEye.LastCaptureTime = Image.CaptureTime;
			bLeftOk = ConvertPicoImage(Image, LeftPixels, LeftWidth, LeftHeight);
		}
	}

	if (!bLeftOk)
	{
		// 还没有可用帧：调度一次短重试，避免第一次扫描时相机刚开还没出图
		if (ReadbackRetryCount++ < 30)
		{
			GetWorldTimerManager().SetTimer(ReadbackRetryTimerHandle, this, &ACalliCameraTestActor::RetryReadback, 0.1f, false);
			return;
		}
		UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 取不到左目图像，本次扫描放弃"));
		bBusy = false;
		ResetScanPhaseToIdle();
		return;
	}

	// 再抓右目（可选）
	if (bStereoCaptureActive && RightPicoEye.bSessionValid)
	{
		FPICOCameraImageData Image;
		if (UPICOCameraFunctionLibrary::AcquireCameraImage(RightPicoEye.Session, RightPicoEye.LastCaptureTime, Image))
		{
			RightPicoEye.LastCaptureTime = Image.CaptureTime;
			bRightOk = ConvertPicoImage(Image, RightPixels, RightWidth, RightHeight);
		}
	}

	CapturedWidth = LeftWidth;
	CapturedHeight = LeftHeight;
	LeftPicoEye.Width = LeftWidth;
	LeftPicoEye.Height = LeftHeight;

	CaptureEyeState(LeftPicoEye, LeftCapture);
	RightCapture = FCalliEyeCapture();
	if (bRightOk)
	{
		RightPicoEye.Width = RightWidth;
		RightPicoEye.Height = RightHeight;
		CaptureEyeState(RightPicoEye, RightCapture);
	}
	else
	{
		bStereoCaptureActive = false;
		RightWidth = 0;
		RightHeight = 0;
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 右目没取到图像 → 本次走单目兜底"));
	}

	ReadbackRetryCount = 0;

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] PICO 抓帧完成：左 %d×%d%s"),
		LeftWidth, LeftHeight, bRightOk ? TEXT("，右目已取") : TEXT(""));

	if (StatusLogIntervalSeconds > 0.0f)
	{
		LogEyeStatus(TEXT("左目"), LeftCapture);
		FPICOCameraIntrinsics Intrinsics;
		if (LeftPicoEye.bSessionValid
			&& UPICOCameraFunctionLibrary::GetCameraIntrinsics(LeftPicoEye.Session, Intrinsics))
		{
			LogIntrinsics(TEXT("左目"), Intrinsics);
		}
	}

	ProcessStereoFrame(LeftPixels, LeftWidth, LeftHeight, RightPixels, RightWidth, RightHeight);
}

void ACalliCameraTestActor::RetryReadback()
{
	if (!bBusy)
	{
		return;
	}
	BeginReadback();
}
void ACalliCameraTestActor::ProcessStereoFrame(const TArray<FColor>& LeftPixels, int32 LeftWidth, int32 LeftHeight,
	const TArray<FColor>& RightPixels, int32 RightWidth, int32 RightHeight)
{
	FCalliStereoEyeFrame Left;
	Left.Pixels = LeftPixels;
	Left.Width = LeftWidth;
	Left.Height = LeftHeight;
	Left.FocalLength = LeftCapture.FocalLength;
	Left.PrincipalPoint = LeftCapture.PrincipalPoint;
	Left.CameraPositionWorld = LeftCapture.Position;
	Left.CameraRotationWorld = LeftCapture.Rotation;
	Left.TimestampSeconds = LeftCapture.TimestampSeconds;
	// 诊断信息：只落盘，不参与求解
	Left.HeadPositionWorld = LeftCapture.HeadPosition;
	Left.HeadRotationWorld = LeftCapture.HeadRotation;
	Left.RawLocalPos = LeftCapture.RawLocalPos;
	Left.FixedLocalPos = LeftCapture.FixedLocalPos;
	Left.FinalLocalPos = LeftCapture.FixedLocalPos + PicoCameraPosOffsetLocal;
	Left.RawLocalRot = LeftCapture.RawLocalRot;
	Left.CameraFOV = LeftCapture.CameraFOV;

	FCalliStereoEyeFrame Right;
	Right.Pixels = RightPixels;
	Right.Width = RightWidth;
	Right.Height = RightHeight;
	Right.FocalLength = RightCapture.FocalLength;
	Right.PrincipalPoint = RightCapture.PrincipalPoint;
	Right.CameraPositionWorld = RightCapture.Position;
	Right.CameraRotationWorld = RightCapture.Rotation;
	Right.TimestampSeconds = RightCapture.TimestampSeconds;

	FCalliPaperSolveOptions SolveOptions;
	SolveOptions.bUseGravityPrior = bUseGravityPrior;
	SolveOptions.bUsePaperMask = bUsePaperMaskClip;
	SolveOptions.bPreferInnerComponent = bPreferInnerPaper;
	SolveOptions.bUseInkAnchoredRegion = bUseInkAnchoredPaper;
	SolveOptions.bInkRegionUseAllClusters = bUseAllInkRegion;
	SolveOptions.bEnableGlyphnessFilter = bEnableGlyphnessFilter;

	// 物理合理性范围全部来自细节面板（换纸张/换场景只改参数，不改代码）
	SolveOptions.bSnapPlaneNormalToGravity = bSnapPaperNormalToGravity;
	SolveOptions.FlatMaxTiltDeg = PaperFlatMaxTiltDeg;
	SolveOptions.VerticalMinTiltDeg = PaperVerticalMinTiltDeg;
	SolveOptions.VerticalMaxTiltDeg = PaperVerticalMaxTiltDeg;
	SolveOptions.MinPlaneDistanceCm = PaperMinPlaneDistanceCm;
	SolveOptions.MaxPlaneDistanceCm = PaperMaxPlaneDistanceCm;
	SolveOptions.DisparityMinDepthCm = PaperDisparityMinDepthCm;
	SolveOptions.DisparityMaxDepthCm = PaperDisparityMaxDepthCm;
	SolveOptions.MinRawDepthCm = PaperMinRawDepthCm;
	SolveOptions.MaxRawDepthCm = PaperMaxRawDepthCm;
	SolveOptions.MinPaperSizeCm = PaperMinSizeCm;
	SolveOptions.MaxPaperSizeCm = PaperMaxSizeCm;
	SolveOptions.MinPaperAspect = PaperMinAspect;
	SolveOptions.MaxPaperAspect = PaperMaxAspect;
	SolveOptions.MinInkRegionCm = PaperInkRegionMinSizeCm;
	SolveOptions.MinInkRegionAspect = PaperInkRegionMinAspect;
	SolveOptions.MaxInkRegionAspect = PaperInkRegionMaxAspect;
	SolveOptions.MinRectValidRatio = PaperMinRectValidRatio;
	SolveOptions.MinViewportRegionCm = PaperMinViewportRegionCm;
	SolveOptions.ViewportMarginRatio = PaperViewportMarginRatio;
	SolveOptions.MinViewCos = PaperMinViewCos;
	SolveOptions.MinMatchScore = PaperMinMatchScore;
	SolveOptions.MinInkSamples = PaperMinInkSamples;

	// 假成功闸门（真机「对准空白处也识别成功」「纸面高度整体偏近」的拦截面）
	SolveOptions.bRequireInkForDisparitySolve = bRequireInkForPaperSolve;
	SolveOptions.MinMatchNCC = PaperMinMatchNCC;
	SolveOptions.MinMatchCoverage = PaperMinMatchCoverage;
	SolveOptions.MinInkInlierRatio = PaperMinInkInlierRatio;
	SolveOptions.MaxDepthDisagreementRatio = PaperMaxDepthDisagreementRatio;

	// 纸掩膜外扩：原来 0.2cm 的边界压在纸边上，纸边上的字会被「纸外填充」抹掉一半，
	// 剩下的半截再被当成一个字 3D 化 → 真机录屏里那些「半个字」。
	SolveOptions.PaperMaskDilateCm = PaperMaskDilateCmNew;

	// 把同一页里相邻的墨簇并成一个识别区域：2.log 实录同一张纸解出来 5.8~60.7cm，
	// 因为「字迹块」只选中了一列/一块；列间距只有 1~2cm，2.5cm 合并间距正好并成一整页。
	SolveOptions.bMergeInkClusters = InkClusterMergeGapCm > 0.0f;
	SolveOptions.InkClusterMergeGapCm = InkClusterMergeGapCm;
	SolveOptions.InkClusterMergeMaxAreaRatio = InkClusterMergeMaxAreaRatio;

	// 求解搜索窗口：以当前注视点（落在纸上的那一点）为中心，半边长按其到相机的距离
	// 换算成像素。整幅画面会把键盘/桌角/地板都当成墨迹（真机 meta：识别区域被撑到
	// 141×118cm，求解直接判失败）。
	FVector2D RoiCenter(0.5f, 0.5f);
	float GazeDistanceCm = 0.0f;
	const FVector GazeLocal = LeftCapture.Rotation.UnrotateVector(PointerShotWorldLocation - LeftCapture.Position);
	if (GazeLocal.X > 1.0f)
	{
		const float Fx = FMath::Max(1.0f, LeftCapture.FocalLength.X);
		const float Fy = FMath::Max(1.0f, LeftCapture.FocalLength.Y);
		const float Px = LeftCapture.PrincipalPoint.X
			+ Fx * GazeLocal.Y / GazeLocal.X;
		const float Py = LeftCapture.PrincipalPoint.Y
			- Fy * GazeLocal.Z / GazeLocal.X;
		RoiCenter.X = Px / static_cast<float>(FMath::Max(1, LeftWidth));
		RoiCenter.Y = Py / static_cast<float>(FMath::Max(1, LeftHeight));
		// 注视点距离（UE 单位就是厘米），只用来把 10cm 求解窗口换算成像素
		GazeDistanceCm = GazeLocal.Size();
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 注视点：画面像素 (%.0f, %.0f)，离相机 %.1f cm"),
			Px, Py, GazeDistanceCm);
	}
	else
	{
		// 注视点不在镜头前方（跑到身后/没拿到）：退回画面中心窗口
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 注视点不在左目视锥内，求解窗口退回画面中心"));
	}

	// 8cm 半边长在像素上随距离缩小/放大：近处大窗口、远处小窗口，窗口覆盖的物理范围恒定
	FVector2D RoiHalf(0.28f, 0.28f);
	if (GazeDistanceCm > 1.0f)
	{
		RoiHalf.X = PointerRoiHalfCm * LeftCapture.FocalLength.X
			/ (GazeDistanceCm * static_cast<float>(FMath::Max(1, LeftWidth)));
		RoiHalf.Y = PointerRoiHalfCm * LeftCapture.FocalLength.Y
			/ (GazeDistanceCm * static_cast<float>(FMath::Max(1, LeftHeight)));
	}
	RoiHalf.X = FMath::Clamp(RoiHalf.X, 0.08f, 0.45f);
	RoiHalf.Y = FMath::Clamp(RoiHalf.Y, 0.08f, 0.45f);

	const FVector2D SolveRoiMin(
		FMath::Clamp(RoiCenter.X - RoiHalf.X, 0.0f, 1.0f),
		FMath::Clamp(RoiCenter.Y - RoiHalf.Y, 0.0f, 1.0f));
	const FVector2D SolveRoiMax(
		FMath::Clamp(RoiCenter.X + RoiHalf.X, 0.0f, 1.0f),
		FMath::Clamp(RoiCenter.Y + RoiHalf.Y, 0.0f, 1.0f));

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 求解窗口 u %.2f~%.2f / v %.2f~%.2f（指点头两侧各 %.1f cm）"),
		SolveRoiMin.X, SolveRoiMax.X, SolveRoiMin.Y, SolveRoiMax.Y, PointerRoiHalfCm);

	// ---- 求解放后台 ----
	// 单次求解实测 107~268ms，留在游戏线程就是每次抓帧都卡一下。
	// 每目图像的实际像素数由设备支持分辨率决定，用 shared_ptr 传引用，不额外拷一份。
	const int32 InGeneration = ++SolveGeneration;
	TSharedPtr<FCalliStereoEyeFrame> LeftPtr = MakeShared<FCalliStereoEyeFrame>(MoveTemp(Left));
	TSharedPtr<FCalliStereoEyeFrame> RightPtr = MakeShared<FCalliStereoEyeFrame>(MoveTemp(Right));
	TWeakObjectPtr<ACalliCameraTestActor> WeakThis(this);

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 双目帧已提交后台求解（%d × %d）"), LeftWidth, LeftHeight);

	AsyncTask(ENamedThreads::AnyBackgroundHiPriTask,
		[WeakThis, InGeneration, LeftPtr, RightPtr, SolveOptions, SolveRoiMin, SolveRoiMax,
			PlaneLiftCm = PaperPlaneLiftCm, bInDump = bDumpStereoFrame && !bCalibrationOnly]()
		{
			const double SolveStart = FPlatformTime::Seconds();
			FCalliPaperSolution Solution;
			CalliStereoPaper::Solve(*LeftPtr, *RightPtr, SolveRoiMin, SolveRoiMax, Solution, SolveOptions);
			const float SolveMs = static_cast<float>((FPlatformTime::Seconds() - SolveStart) * 1000.0);

			if (bInDump)
			{
				// 落盘另开一个普通优先级任务：PNG 编码要 400~500ms，
				// 既不挡回调游戏线程，也不霸占正在算下一帧的 HiPri 线程。
				// 这里必须深拷贝一份 Solution —— 回调那边会把原件 MoveTemp 走。
				FCalliPaperSolution DumpSolution = Solution;
				AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask,
					[LeftPtr, RightPtr, DumpSolution = MoveTemp(DumpSolution), SolveRoiMin, SolveRoiMax,
						PlaneLiftCm]()
					{
						DumpStereoFrameToDisk(*LeftPtr, *RightPtr, DumpSolution, SolveRoiMin, SolveRoiMax, PlaneLiftCm);
					});
			}

			AsyncTask(ENamedThreads::GameThread,
				[WeakThis, InGeneration, LeftPtr, RightPtr, Solution = MoveTemp(Solution), SolveMs]() mutable
				{
					if (ACalliCameraTestActor* Actor = WeakThis.Get())
					{
						Actor->HandleStereoSolution(InGeneration, *LeftPtr, *RightPtr, MoveTemp(Solution), SolveMs);
					}
				});
		});
}

void ACalliCameraTestActor::HandleStereoSolution(int32 InGeneration,
	const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
	FCalliPaperSolution&& Solution, float SolveMs)
{
	if (InGeneration != SolveGeneration)
	{
		// 玩家已经结束并重开了一轮：这一帧的纸面位姿/识别结果全部作废
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 丢弃过期的纸面求解结果（代数 %d / 当前 %d）"),
			InGeneration, SolveGeneration);
		bCalibrationOnly = false;
		bBusy = false;
		return;
	}

	// ---- 统一纸面抬升（2026-12-09 实机校准）----
	// PICO 实测解出的纸面恒定沉到真纸下方约 2cm。在唯一的出口处沿「指向观者」的法线
	// 整体抬起 Solution.PaperWorld：纸面缓存（准星所在平面）、扫描 Actor、识别圈、字块
	// 全部使用同一个抬升后的位姿。之前 PaperPlaneLiftCm 只在 ApplyAlignedScan 抬字块、
	// 纸面缓存不抬，导致「字块对了、准星还沉在纸下」的分叉表现。
	// 注意连续性校验（纸心距离）用的是抬升后的纸心：抬升量恒定，不影响校验语义。
	if (Solution.bSuccess)
	{
		const FVector LiftNormal = Solution.PlaneNormalWorld.GetSafeNormal();
		if (!LiftNormal.IsZero() && !FMath::IsNearlyZero(PaperPlaneLiftCm, 0.01f))
		{
			Solution.PaperWorld.SetLocation(
				Solution.PaperWorld.GetLocation() + -LiftNormal * PaperPlaneLiftCm);
		}
	}

	// 落盘已经在求解的后台任务里另起了（见 ProcessStereoFrame），这里不再做任何写盘

	if (Solution.bSuccess)
	{
		// ---- 灰世界白平衡：识别链路的唯一矫正图入口 ----
		// 在这里一次性做完，之后所有消费者拿到的都是去色偏后的像素：
		// PushMrScanFrame（融合缓冲）、BuildSingleGlyphImage（单字裁剪）、
		// ApplyAlignedScan → ScanFromColorImage（识别）、PendingSolution（掩膜/反差量测）。
		// 求解（双目/NCC/平面）已经在后台完成，几何不受影响；落盘 PNG 用的是求解前
		// 深拷贝（见 ProcessStereoFrame 后台任务），仍是原始色偏，方便对比。
		if (bAutoWhiteBalance)
		{
			GrayWorldWhiteBalance(Solution.RectifiedPixels);
			UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 矫正图已做灰世界白平衡（PICO 色偏修正）"));
		}

		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] %s（求解 %.1f ms）"), *Solution.Diagnostic, SolveMs);

		// ---- 纸面位置连续性 ----
		// 纸放着不动时，解出来的纸面在世界里也不该突然平移几厘米。平移了多半是这一帧把桌面/
		// 背景/旁边的物体当成了纸：内点率和残差都还合格，但整张平面偏了几厘米 ——
		// 表现出来就是「准星和矩形框一会儿贴纸、一会儿浮在纸上方几厘米」。
		//
		// 判据改成「纸心世界位置的距离 + 法线夹角」：
		//   * 旧判据 N·原点 在纸面内随锚点位置变化（墨心/纸心/角点质心不同），同一个位姿也会差几厘米；
		//   * 纸贴在墙上时 N 水平，这个量实际是「到世界原点的水平距离」，与纸放哪无关，意义不直观；
		//   * 纸心距离是真正的平移量，法线夹角是真正的朝向变化，两个都能直接和「几厘米、几度」对上。
		const FVector PaperPlaneNormal = Solution.PlaneNormalWorld.GetSafeNormal();
		const FVector NewPaperCenter = Solution.PaperWorld.GetLocation();
		const FVector RefPaperCenter = bCachedPaperValid ? CachedPaper.PaperWorld.GetLocation() : NewPaperCenter;

		// 桌面 ↔ 墙面：纸面法线方向几乎垂直变化，这是换了一张纸，不是同一张纸漂移。
		// 这种必须一帧就采信 —— 换到墙纸后画面常常马上变暗/反光，第二帧可能直接失败，
		// 旧逻辑会把唯一一次成功的墙纸解当成「位置突变」丢掉（真机日志 12:14:03 就是这种情况）。
		// （两帧确认+分数门限的版本实测反而影响正常识别，已回退，2026-12-11）
		bool bSwitchedPaperPlane = false;
		if (bCachedPaperValid)
		{
			const FVector OldPaperNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
			if (!OldPaperNormal.IsNearlyZero() && !PaperPlaneNormal.IsNearlyZero())
			{
				const float NormalCos = FMath::Clamp(
					static_cast<float>(FVector::DotProduct(OldPaperNormal, PaperPlaneNormal)), -1.0f, 1.0f);
				const float NormalAngleDeg = static_cast<float>(
					FMath::RadiansToDegrees(FMath::Acos(NormalCos)));
				bSwitchedPaperPlane = NormalAngleDeg > PaperNormalJumpDegrees;
				if (bSwitchedPaperPlane)
				{
					UE_LOG(LogCalliCam, Log,
						TEXT("[CalliCam] 纸面法线变化 %.1f°（门限 %.1f°）"), NormalAngleDeg, PaperNormalJumpDegrees);
				}
			}
		}

		if (bHasPaperHeightRef && !bSwitchedPaperPlane)
		{
			const float CenterDeltaCm = static_cast<float>(FVector::Dist(NewPaperCenter, PaperCenterRef));
			if (CenterDeltaCm > PaperHeightJumpToleranceCm)
			{
				// 只有「这一帧和上一次跳变落在同一个新位置、朝向也接近」才算一致；
				// 每次跳到不同位置/不同朝向都从 1 重新计数，避免连着两帧乱跳就被采信。
				float PendingNormalDeg = 0.0f;
				const bool bSameAsPending = PaperHeightJumpStreak > 0
					&& FVector::Dist(NewPaperCenter, PaperCenterPending) <= PaperHeightJumpToleranceCm
					&& [&]()
					{
						if (PaperNormalPending.IsNearlyZero() || PaperPlaneNormal.IsNearlyZero())
						{
							return true;
						}
						PendingNormalDeg = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(
							static_cast<float>(FVector::DotProduct(
								PaperNormalPending.GetSafeNormal(), PaperPlaneNormal)), -1.0f, 1.0f)));
						return PendingNormalDeg <= PaperNormalConfirmDegrees;
					}();
				PaperHeightJumpStreak = bSameAsPending ? PaperHeightJumpStreak + 1 : 1;
				PaperCenterPending = NewPaperCenter;
				PaperNormalPending = PaperPlaneNormal;
				UE_LOG(LogCalliCam, Warning,
					TEXT("[CalliCam] 纸心突变 %.1fcm（%.1f,%.1f,%.1f → %.1f,%.1f,%.1f，容差 %.1f），与待确认帧法线差 %.1f°（容差 %.1f°），连续第 %d/%d 帧"),
					CenterDeltaCm,
					PaperCenterRef.X, PaperCenterRef.Y, PaperCenterRef.Z,
					NewPaperCenter.X, NewPaperCenter.Y, NewPaperCenter.Z,
					PaperHeightJumpToleranceCm, PendingNormalDeg, PaperNormalConfirmDegrees,
					PaperHeightJumpStreak, PaperJumpConfirmFrames);
				if (PaperHeightJumpStreak < PaperJumpConfirmFrames)
				{
					// 保留旧位姿：这一帧的纸面/像素全部作废，状态机退回空闲后自动重抓
					if (bPointerSessionActive)
					{
						FlashPointerHint(TEXT("纸面不稳，请重新看向纸面"),
							FLinearColor(1.0f, 0.8f, 0.15f), 3.0f);
					}
					PendingSolution.RectifiedPixels.Reset();
					bCalibrationOnly = false;
					bBusy = false;
					ResetScanPhaseToIdle();
					return;
				}
				// 连续确认通过：采信新纸面，计数归零
				PaperHeightJumpStreak = 0;
				UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 纸心突变已连续 %d 帧一致，采信新纸面"), PaperJumpConfirmFrames);
			}
			else
			{
				PaperHeightJumpStreak = 0;
			}
		}
		else if (bSwitchedPaperPlane)
		{
			PaperHeightJumpStreak = 0;
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 纸面朝向大幅变化（桌面↔墙面），判定为换纸，直接采信"));
		}
		bHasPaperHeightRef = true;
		PaperCenterRef = NewPaperCenter;

		// 缓存纸面：注视流程需要「随时都知道纸在哪」才能把视线投到纸上，
		// 而真正的双目解算只在扫描时才有。这里只留标量（像素数组不拷，省掉每帧 2MB 的拷贝），
		// 眼睛看到的纸面位姿会和最近一次扫描对齐，够用。
		CachedPaper.bSuccess = true;
		CachedPaper.PaperWorld = Solution.PaperWorld;
		CachedPaper.PlaneNormalWorld = Solution.PlaneNormalWorld;
		CachedPaper.MmPerPixel = Solution.MmPerPixel;
		CachedPaper.RectifiedWidth = Solution.RectifiedWidth;
		CachedPaper.RectifiedHeight = Solution.RectifiedHeight;
		CachedPaper.PaperWidthCm = Solution.PaperWidthCm;
		CachedPaper.PaperHeightCm = Solution.PaperHeightCm;
		bCachedPaperValid = Solution.RectifiedWidth > 0 && Solution.RectifiedHeight > 0
			&& Solution.MmPerPixel > KINDA_SMALL_NUMBER;
		// 记下「这张纸是在哪个方向解出来的」：之后转头超过 PaperViewChangeDegrees
		// 就当作换了个视角，需要重新识别纸面（否则玩家看到另一块区域时还拿着旧图）。
		// 用头部正前方而不是眼动：眼动微跳会让这张纸一直被判成「换了视角」。
		{
			FVector GazeOriginNow = FVector::ZeroVector;
			FVector GazeDirNow = FVector::ZeroVector;
			PaperSolvedGazeDir = GetHeadRay(GazeOriginNow, GazeDirNow)
				? GazeDirNow : FVector::ZeroVector;
		}

		// 刚解过一次纸面：后台刷新的计时从零开始，别紧接着又抓一帧
		AutoCalibrateElapsedSeconds = 0.0f;
		// 纸面重识别同样归零：一旦解成功就不该继续退避
		PaperSearchFailStreak = 0;
		PaperSearchOutElapsedSeconds = 0.0f;
		PaperSearchStableSeconds = 0.0f;
		PaperSearchBackoffSeconds = FMath::Max(0.2f, PaperSearchIntervalSeconds);
		PaperSearchCooldownSeconds = 0.0f;
		bPaperLeftSinceSolve = false;
		PaperSearchFailDir = FVector::ZeroVector;

		// 后台自动标定：只要纸面位姿，不解字、不摆面板 —— 这是「启动就能用」的关键
		if (bCalibrationOnly)
		{
			bCalibrationOnly = false;
			bBusy = false;
			ResetScanPhaseToIdle();
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 纸面自动标定完成（纸面位姿已缓存，%s）"), *Solution.Diagnostic);
			return;
		}

		// 诊断：采集时的相机世界位姿 + 跟踪原点。用来一次性核对「纸到底在眼前还是在身后」
		// （面板跑到身后时，这一行里纸面位置和相机位置会明显不在同一个方向）
		FTransform TrackingToWorld = FTransform::Identity;
		if (GEngine && GEngine->XRSystem.IsValid())
		{
			TrackingToWorld = GEngine->XRSystem->GetTrackingToWorldTransform();
		}
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 诊断：左目相机世界 %s / 旋转 %s，TrackingToWorld 平移 %s；纸面法线 %s，距离 %.1f cm，法线/世界上夹角 %.1f°"),
			*Left.CameraPositionWorld.ToCompactString(), *Left.CameraRotationWorld.Rotator().ToCompactString(),
			*TrackingToWorld.GetTranslation().ToCompactString(),
			*Solution.PlaneNormalWorld.ToCompactString(), Solution.PlaneDistanceCm, Solution.NormalVsUpDegrees);

		// ---------- 调试：纸面明细（纸在哪 / 和上一帧差多少 / 视线打在纸的哪一点） ----------
		// 这两行是现场排查「准星和框离纸几厘米」「认错字」的直接依据：
		//   * 纸心世界坐标 + 平面偏移：纸到底在哪、和上一帧差多少厘米；
		//   * 注视命中点相对纸心的「右 / 上」偏移：落点有没有整体滑到隔壁的字。
		{
			const FVector PaperCenterNow = Solution.PaperWorld.GetLocation();
			const FVector PaperNormalNow = Solution.PaperWorld.GetUnitAxis(EAxis::X).GetSafeNormal();
			const float PlaneOffsetNow = static_cast<float>(FVector::DotProduct(PaperNormalNow, PaperCenterNow));

			float PrevNormalDeg = 0.0f;
			float PrevOffsetCm = 0.0f;
			float PrevCenterCm = 0.0f;
			if (CachedPaper.bSuccess)
			{
				const FVector PrevNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
				if (!PrevNormal.IsNearlyZero())
				{
					PrevNormalDeg = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(
						static_cast<float>(FVector::DotProduct(PrevNormal, PaperNormalNow)), -1.0f, 1.0f)));
					PrevOffsetCm = PlaneOffsetNow - static_cast<float>(
						FVector::DotProduct(PrevNormal, CachedPaper.PaperWorld.GetLocation()));
				}
				PrevCenterCm = static_cast<float>((PaperCenterNow - CachedPaper.PaperWorld.GetLocation()).Size());
			}

			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 纸面明细：纸心 %s / 平面偏移 %+.2f cm / 纸 %.1f×%.1f cm，%.2f mm/px（轮廓 %s，重采样有效 %.0f%%，匹配 %.2f）"),
				*PaperCenterNow.ToCompactString(), PlaneOffsetNow,
				Solution.PaperWidthCm, Solution.PaperHeightCm, Solution.MmPerPixel,
				Solution.bPaperOutlineFound ? TEXT("有") : TEXT("无"),
				Solution.RectValidRatio * 100.0f, Solution.MatchScore);
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 纸面帧间差：法线 %.1f° / 平面偏移 %+.2f cm / 纸心 %.2f cm（平面偏移是沿法线的位移，平放时负值=更高）"),
				PrevNormalDeg, PrevOffsetCm, PrevCenterCm);

			FVector GazeOriginDbg = FVector::ZeroVector;
			FVector GazeDirDbg = FVector::ZeroVector;
			if (GetHeadRay(GazeOriginDbg, GazeDirDbg))
			{
				const float DenomDbg = static_cast<float>(FVector::DotProduct(GazeDirDbg, PaperNormalNow));
				if (FMath::Abs(DenomDbg) > 0.05f)
				{
					const float RayTDbg = static_cast<float>(
						FVector::DotProduct(PaperCenterNow - GazeOriginDbg, PaperNormalNow)) / DenomDbg;
					if (RayTDbg > 0.0f)
					{
						const FVector HitDbg = GazeOriginDbg + GazeDirDbg * RayTDbg;
						const FVector RelDbg = HitDbg - PaperCenterNow;
						UE_LOG(LogCalliCam, Log,
							TEXT("[CalliCam] 注视命中本帧纸面：%s（距眼 %.1f cm），相对纸心 右 %+.1f / 上 %+.1f cm"),
							*HitDbg.ToCompactString(), RayTDbg,
							FVector::DotProduct(RelDbg, Solution.PaperWorld.GetUnitAxis(EAxis::Y)),
							FVector::DotProduct(RelDbg, Solution.PaperWorld.GetUnitAxis(EAxis::Z)));
					}
				}
			}
		}

		// ---------- 注视落点必须和本帧纸面图用同一个平面 ----------
		// 触发那一刻的落点是用「上一帧缓存的纸面」算的；本帧解出的平面可能平移几厘米、偏几度
		// （兜底路径尤其明显）。直接拿旧点投影到本帧纸面图上，落点会整体滑到隔壁的字。
		// 触发时存下了那条视线，这里用当帧平面重新求交，落点和纸面图就严格同一个平面。
		if (bPointerSessionActive && bGazeSessionActive && bPointerGazeRayValid)
		{
			const FVector PlaneNormal = Solution.PaperWorld.GetUnitAxis(EAxis::X);
			const FVector PlaneOrigin = Solution.PaperWorld.GetLocation();
			const double Denom = FVector::DotProduct(PlaneNormal, PointerGazeRayDir);
			if (FMath::Abs(Denom) > 0.05)
			{
				const double RayT = FVector::DotProduct(PlaneNormal, PlaneOrigin - PointerGazeRayOrigin) / Denom;
				if (RayT > 5.0 && RayT < 300.0)
				{
					const FVector Corrected = PointerGazeRayOrigin + PointerGazeRayDir * RayT;
					// 重投影用的是原始射线，必须补上视野下方偏移，否则第一次解算后
					// 目标点会跳回偏上方 5cm，准星和识别区域跟着错位
					const FVector AimCorrected = ApplyGazeAimOffsetDown(Corrected, PlaneNormal);
					const float ShiftCm = static_cast<float>((AimCorrected - PointerShotWorldLocation).Size());
					PointerShotWorldLocation = AimCorrected;
					GazeDwellWorld = AimCorrected;
					// 每次都打：这个值就是「旧平面落点 vs 本帧平面落点」的滑动量。
					// 一个字大约 3~5 cm，滑到 3 cm 以上基本就会认成隔壁的字。
					UE_LOG(LogCalliCam, Log,
						TEXT("[CalliCam] 注视落点按本帧纸面重新求交：滑动 %.2f cm → %s"),
						ShiftCm, *PointerShotWorldLocation.ToCompactString());
				}
			}
		}

		// 指点会话：先把画面裁成「只剩指点右边那一个字」，其余区域填纸色。
		// 否则插件的整页估计会把黑色手柄算进笔画宽/字高，把好几块字聚成一个 20cm 的大框。
		if (bPointerSessionActive)
		{
			// V1.5：先把「未裁切」的整幅 rect 帧压进融合缓冲，再做单字锁定。
			// 一次会话里每次纸面求解成功都会走到这里，所以即使这次锁定失败，
			// 下次成功时缓冲里也已经有多帧可以融合（裁切在融合之后再做一次）。
			if (ACalliScanActor* FuseScan = EnsureScanActor())
			{
				FuseScan->PushMrScanFrame(Solution.RectifiedPixels, Solution.RectifiedWidth,
					Solution.RectifiedHeight, Solution.MmPerPixel, Solution.PaperWorld);
			}

			FString LockReason;
			if (!BuildSingleGlyphImage(Solution, LockReason))
			{
				// 锁不到单字就不识别：宁可这一帧不出字，也不要生成「几块字粘在一起」，
				// 状态机退回空闲后会自动重抓（没有超时，玩家换角度继续就行）
				// 指点模式（非注视）：立刻把「这一帧为什么锁不到」打出来
				if (!bGazeSessionActive)
				{
					FlashPointerHint(LockReason.IsEmpty() ? TEXT("没锁定字迹，请再试一次") : LockReason,
						FLinearColor(1.0f, 0.8f, 0.15f), 3.5f);
				}
				// 注视模式：同样把原因打出来（对准字迹 / 靠近 / 换角度 / 墨太多），
				// 让玩家知道该往哪调；刚开始 0.8 秒不提示，避免刚触发时闪一下干扰瞄准。
				else if (PointerSessionElapsedSeconds >= 0.8f)
				{
					FlashPointerHint(LockReason.IsEmpty() ? TEXT("请靠近一点，保持不动") : LockReason,
						FLinearColor(1.0f, 0.8f, 0.15f), 3.0f);
				}
				PendingSolution.RectifiedPixels.Reset();
				bBusy = false;
				ResetScanPhaseToIdle();
				return;
			}
		}

		// 没能进入识别（比如认不出纸轮廓）：状态机退回空闲，会话里会自动重抓，
		// 千万不能把上一发的识别结果当成这一帧的（候选和重采样图会对不上）
		if (!ApplyAlignedScan(Solution))
		{
			FlashPointerHint(TEXT("请靠近一点，把整张纸放进画面"),
				FLinearColor(1.0f, 0.25f, 0.2f), 3.5f);
			bBusy = false;
			ResetScanPhaseToIdle();
			return;
		}

		// 识别是异步的：把纸面解算结果留一份（M3 要拿重采样图量反差），
		// 然后进入「等识别结果」阶段；逐字判定/生成由 TickScanSession 推进。
		bBusy = false;
		PendingSolution = MoveTemp(Solution);
		ScanPhase = ECalliScanPhase::Analyzing;
		ScanPhaseElapsedSeconds = 0.0f;
		return;
	}

	// 失败时**不再**把面板摆到眼前：那样面板位置/角度看起来「对齐了」，其实只是错觉，
	// 反而让人分不清是识别失败还是真对齐（真机视频 0:16 就是这个现象）。
	// 现在保持上一次成功时的纸面位姿不动，只把原因打进日志；下一次抓帧会再试。
	UE_LOG(LogCalliCam, Warning,
		TEXT("[CalliCam] 纸面对齐失败：%s。面板保持上一次的纸面位姿不动，本轮会自动重抓（调整角度或靠近一点）"),
		*Solution.Error);

	// 记下这次是在哪个方向失败的：视线换到别处（换一张纸/桌面↔墙面）时要立刻重试。
	// 同样用头部方向：眼动在失败时往往是「瞟了一眼」，不能代表视角真的换了。
	{
		FVector FailGazeOrigin = FVector::ZeroVector;
		FVector FailGazeDir = FVector::ZeroVector;
		if (GetHeadRay(FailGazeOrigin, FailGazeDir))
		{
			PaperSearchFailDir = FailGazeDir;
		}
	}

	// 失败退避：看墙/看地板时不要每 0.5 秒就抓一帧（逐级翻倍，封顶 PaperSearchMaxBackoffSeconds）
	// 连续失败计数：纸可能已被拿走/移走。连败多次就把 CachedPaper 作废——
	// 准星隐藏、提示词切到「正在搜索」，不再钉在已经不存在的旧纸位置。
	++PaperSearchFailStreak;
	if (bCachedPaperValid && PaperSearchFailStreak >= PaperSearchFailStreakToInvalidate)
	{
		bCachedPaperValid = false;
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 连续 %d 次没解出纸面：作废旧纸面缓存，准星隐藏、进入搜索态"),
			PaperSearchFailStreak);
	}
	PaperSearchBackoffSeconds = FMath::Min(PaperSearchBackoffSeconds * 2.0f,
		FMath::Max(PaperSearchIntervalSeconds, PaperSearchMaxBackoffSeconds));
	PaperSearchCooldownSeconds = PaperSearchBackoffSeconds;
	PaperSearchOutElapsedSeconds = 0.0f;
	PaperSearchStableSeconds = 0.0f;
	// 自动标定失败不打扰玩家：只在日志里留记录，下一次周期到了再试
	if (bCalibrationOnly)
	{
		bCalibrationOnly = false;
		bBusy = false;
		ResetScanPhaseToIdle();
		return;
	}

	// 这一帧没解出纸面：提示玩家靠近、保持静止
	FlashPointerHint(TEXT("没找到纸面，请靠近并保持不动"),
		FLinearColor(1.0f, 0.25f, 0.2f), 3.5f);

	// C++ 不再自动重启相机（2026-12-11 起）：相机停了就等 BP 再调 StartCamera
	bBusy = false;
	ResetScanPhaseToIdle();
}

bool ACalliCameraTestActor::ApplyAlignedScan(const FCalliPaperSolution& Solution, bool bRequirePaperOutline)
{
	ACalliScanActor* Scan = EnsureScanActor();
	if (!Scan)
	{
		UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 找不到/生成不了 CalliScanActor，本帧放弃"));
		bBusy = false;
		return false;
	}

	// 纸面宽度每帧都更新：新字块按「当前这一帧」的物理比例落到纸面上
	Scan->SetActorScale3D(FVector::OneVector);
	Scan->PaperWidthCm = Solution.PaperWidthCm;
	// 真实毫米/像素：字块的位置和尺寸都该按它换算，而不是按「整幅图宽铺满纸宽」
	Scan->SourceMmPerPixel = Solution.MmPerPixel;
	Scan->PaperOffsetCm = 0.0f;
	Scan->bShowSourceImage = bShowScanImage;
	// 几何去格线会把手写长笔画当成表格线擦掉（真机 13:44 的「空」左下整笔消失），
	// 实时路径保持关闭；彩色分隔线/彩色标记改由 ScanActor 的墨色先验按颜色屏蔽，
	// 不会误删黑墨长笔画。
	Scan->bRemoveRulingLines = false;
	// 新一轮扫描不要拆掉之前已经 3D 化的字：每次识别都是独立的一次操作
	Scan->bKeepGeneratedGlyphsOnRescan = true;

	// 注意：这里**不要**把字块抬升归零。
	// 逐字扫描会话里已经有字浮在纸面上，重新求解纸面只是让纸面跟上当前帧，
	// 不能把已经 3D 化的字拽回纸面上（那看起来像「字掉回纸里」）。

	// 纸面位姿每帧跟随当帧解算结果。
	// 纸面矩形/尺度每帧都在变（2.log 实录：同一张纸 6.5~15cm 来回跳），
	// 若把位姿冻结在第一帧，后续帧的字块按新矩形换算，就会整体偏移到纸外十几厘米
	// —— 录屏里「3D 字堆在纸左下角、还飞出纸外」就是这个。
	// 已经生成的字块在生成时就 Detach 成了普通世界对象（不挂在纸面 Actor 下），
	// 不会跟着解算误差抖动；开启 PTW + 字迹材质用 Masked（写深度）后，画面重投影稳定。
	{
		// 纸面就摆在真实纸面上：Origin 在纸面中心，纸面在本地 X=0
		// （纸面高度已在 HandleStereoSolution 出口按 PaperPlaneLiftCm 统一抬过，这里不再重复抬）
		Scan->SetActorLocationAndRotation(
			Solution.PaperWorld.GetLocation(), Solution.PaperWorld.Rotator(),
			false, nullptr, ETeleportType::TeleportPhysics);

		if (!bPaperPoseLocked)
		{
			bPaperPoseLocked = true;
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 纸面位姿首次摆好（之后每帧跟随解算结果；已生成的字块是普通世界对象，不会跟着动）"));
		}
	}

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 纸面位姿：世界 %s / 旋转 pitch %.1f° yaw %.1f° roll %.1f°，纸 %.1f×%.1f cm，法线 %s"),
		*Solution.PaperWorld.GetLocation().ToCompactString(),
		Solution.PaperWorld.Rotator().Pitch, Solution.PaperWorld.Rotator().Yaw, Solution.PaperWorld.Rotator().Roll,
		Solution.PaperWidthCm, Solution.PaperHeightCm,
		*Solution.PlaneNormalWorld.ToCompactString());

	// 诊断：纸面在「头顶坐标系」里的方位。要判断「3D 字迹是不是跑到身后」，
	// 只看世界坐标没有意义（世界原点在哪取决于启动时 TrackingToWorld 的重定心），
	// 这一行直接给出 前/右/上 —— 前为负就是身后，不用再换算。
	FVector HeadLocation = FVector::ZeroVector;
	FRotator HeadRotation = FRotator::ZeroRotator;
	if (GetViewCameraPose(HeadLocation, HeadRotation))
	{
		const FVector ActorLocation = Scan->GetActorLocation();
		const FVector ToPaper = ActorLocation - HeadLocation;
		const FVector Local = HeadRotation.UnrotateVector(ToPaper);
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 摆放核对：头 %s（yaw %.1f°）→ 纸面在世界 %s；头坐标里 前 %.1f / 右 %.1f / 上 %.1f cm，直线 %.1f cm%s"),
			*HeadLocation.ToCompactString(), HeadRotation.Yaw, *ActorLocation.ToCompactString(),
			Local.X, Local.Y, Local.Z, ToPaper.Size(),
			Local.X < 0.0f ? TEXT("（在身后！）") : TEXT(""));
	}

	// 认不出纸轮廓时不要生成字块：这时重采样范围会退化成「整幅画面」，
	// 画面里的桌面/键盘/地板都会被当成纸，墨迹识别会把它们认成 3D 字迹。只摆面板，等下一帧再试。
	// 画圈路径例外：用户已经用圈指定了范围，重采样图里只会裁圈内那一个框。
	if (bRequirePaperOutline && !Solution.bPaperOutlineFound)
	{
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 认不出纸的外轮廓：这一帧不生成字块（具体数字见上一条「纸面求解成功」里的「认不出纸轮廓（…）」）。让纸和桌面有明暗反差、文字都落在画面里再试"));
		bBusy = false;
		return false;
	}

	// 1:1 快照就该按物理真实的墨厚来：3 倍夸张会让小字的细笔画变成一堵厚墙、彼此糊在一起
	//（真机实测：41 秒那段录屏里的字迹像 1cm 高的灰色砖块）。
	// 关卡里保存的旧值可能是 3.0，所以这里运行时强制按 1.0 生成；想再夸张可以改这一行。
	Scan->GlyphReliefScale = 1.0f;

	// V1.5：融合在未裁切的整幅 rect 图上做，完成后按这个框裁切（框外填纸色）
	if (bPointerLockedBoxValid)
	{
		Scan->SetMrScanCropBox(PointerLockedBox);
	}
	else
	{
		Scan->ClearMrScanCropBox();
	}

	const double HandoffStart = FPlatformTime::Seconds();
	if (!Scan->ScanFromColorImage(Solution.RectifiedPixels, Solution.RectifiedWidth, Solution.RectifiedHeight))
	{
		bBusy = false;
		return false;
	}

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 已贴到真实纸面：%.1f×%.1f cm，图 %d×%d（%.2f mm/px），交接 %.1f ms"),
		Solution.PaperWidthCm, Solution.PaperHeightCm,
		Solution.RectifiedWidth, Solution.RectifiedHeight, Solution.MmPerPixel,
		static_cast<float>((FPlatformTime::Seconds() - HandoffStart) * 1000.0));

	return true;
}

void ACalliCameraTestActor::DumpStereoFrameToDisk(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
	const FCalliPaperSolution& Solution, const FVector2D& RoiMin, const FVector2D& RoiMax,
	float PlaneLiftCm)
{
	const double DumpStart = FPlatformTime::Seconds();

	const FString Directory = FPaths::ProjectSavedDir() / TEXT("CalliStereo");
	IFileManager::Get().MakeDirectory(*Directory, true);

	// 毫秒也带上：扫描时每 0.7 秒一组，只到秒会互相覆盖
	const FDateTime NowStamp = FDateTime::Now();
	const FString Stamp = FString::Printf(TEXT("%s_%03d"),
		*NowStamp.ToString(TEXT("%Y%m%d_%H%M%S")), NowStamp.GetMillisecond());
	const FString BasePath = Directory / Stamp;

	auto SavePng = [](const TArray<FColor>& Pixels, int32 Width, int32 Height, const FString& Path) -> bool
	{
		if (Width <= 0 || Height <= 0 || Pixels.Num() < Width * Height)
		{
			return false;
		}
		TArray64<uint8> Png;
		FImageUtils::PNGCompressImageArray(Width, Height,
			TArrayView64<const FColor>(Pixels.GetData(), Pixels.Num()), Png);
		return FFileHelper::SaveArrayToFile(Png, *Path);
	};

	const bool bLeftSaved = SavePng(Left.Pixels, Left.Width, Left.Height, BasePath + TEXT("_L.png"));
	const bool bRightSaved = SavePng(Right.Pixels, Right.Width, Right.Height, BasePath + TEXT("_R.png"));
	const bool bRectSaved = Solution.bSuccess
		? SavePng(Solution.RectifiedPixels, Solution.RectifiedWidth, Solution.RectifiedHeight,
			BasePath + TEXT("_rect.png"))
		: false;

	FString Meta;
	Meta += FString::Printf(TEXT("success=%d\n"), Solution.bSuccess ? 1 : 0);
	Meta += FString::Printf(TEXT("error=%s\n"), *Solution.Error);
	Meta += TEXT("\n# 左目\n");
	Meta += FString::Printf(TEXT("L_size=%d,%d\n"), Left.Width, Left.Height);
	Meta += FString::Printf(TEXT("L_focal=%.4f,%.4f\n"), Left.FocalLength.X, Left.FocalLength.Y);
	Meta += FString::Printf(TEXT("L_principal=%.4f,%.4f\n"), Left.PrincipalPoint.X, Left.PrincipalPoint.Y);
	Meta += FString::Printf(TEXT("L_pos=%.4f,%.4f,%.4f\n"),
		Left.CameraPositionWorld.X, Left.CameraPositionWorld.Y, Left.CameraPositionWorld.Z);
	Meta += FString::Printf(TEXT("L_quat=%.6f,%.6f,%.6f,%.6f\n"),
		Left.CameraRotationWorld.X, Left.CameraRotationWorld.Y, Left.CameraRotationWorld.Z, Left.CameraRotationWorld.W);
	Meta += FString::Printf(TEXT("L_timestamp=%.4f\n"), Left.TimestampSeconds);
	Meta += TEXT("\n# 右目\n");
	Meta += FString::Printf(TEXT("R_size=%d,%d\n"), Right.Width, Right.Height);
	Meta += FString::Printf(TEXT("R_focal=%.4f,%.4f\n"), Right.FocalLength.X, Right.FocalLength.Y);
	Meta += FString::Printf(TEXT("R_principal=%.4f,%.4f\n"), Right.PrincipalPoint.X, Right.PrincipalPoint.Y);
	Meta += FString::Printf(TEXT("R_pos=%.4f,%.4f,%.4f\n"),
		Right.CameraPositionWorld.X, Right.CameraPositionWorld.Y, Right.CameraPositionWorld.Z);
	Meta += FString::Printf(TEXT("R_quat=%.6f,%.6f,%.6f,%.6f\n"),
		Right.CameraRotationWorld.X, Right.CameraRotationWorld.Y, Right.CameraRotationWorld.Z, Right.CameraRotationWorld.W);
	Meta += FString::Printf(TEXT("R_timestamp=%.4f\n"), Right.TimestampSeconds);
	Meta += TEXT("\n# 相机相对头部的偏移诊断（头部本地系 cm：X 前 / Y 右 / Z 上）\n");
	Meta += FString::Printf(TEXT("head_pos=%.4f,%.4f,%.4f\n"),
		Left.HeadPositionWorld.X, Left.HeadPositionWorld.Y, Left.HeadPositionWorld.Z);
	Meta += FString::Printf(TEXT("head_quat=%.6f,%.6f,%.6f,%.6f\n"),
		Left.HeadRotationWorld.X, Left.HeadRotationWorld.Y, Left.HeadRotationWorld.Z, Left.HeadRotationWorld.W);
	Meta += FString::Printf(TEXT("cam_local_raw=%.4f,%.4f,%.4f\n"),
		Left.RawLocalPos.X, Left.RawLocalPos.Y, Left.RawLocalPos.Z);
	Meta += FString::Printf(TEXT("cam_local_fixed=%.4f,%.4f,%.4f\n"),
		Left.FixedLocalPos.X, Left.FixedLocalPos.Y, Left.FixedLocalPos.Z);
	Meta += FString::Printf(TEXT("cam_local_final=%.4f,%.4f,%.4f\n"),
		Left.FinalLocalPos.X, Left.FinalLocalPos.Y, Left.FinalLocalPos.Z);
	Meta += FString::Printf(TEXT("cam_localrot_raw=%.6f,%.6f,%.6f,%.6f\n"),
		Left.RawLocalRot.X, Left.RawLocalRot.Y, Left.RawLocalRot.Z, Left.RawLocalRot.W);
	Meta += FString::Printf(TEXT("camera_fov_deg=%.4f,%.4f\n"), Left.CameraFOV.X, Left.CameraFOV.Y);
	Meta += TEXT("\n# 求解\n");
	Meta += FString::Printf(TEXT("roi=%.4f,%.4f,%.4f,%.4f\n"), RoiMin.X, RoiMin.Y, RoiMax.X, RoiMax.Y);
	Meta += FString::Printf(TEXT("baseline_cm=%.3f\n"), Solution.BaselineCm);
	Meta += FString::Printf(TEXT("timestamp_delta_ms=%.3f\n"), Solution.TimestampDeltaMs);
	Meta += FString::Printf(TEXT("plane_distance_cm=%.3f\n"), Solution.PlaneDistanceCm);
	Meta += FString::Printf(TEXT("plane_normal_world=%.4f,%.4f,%.4f\n"),
		Solution.PlaneNormalWorld.X, Solution.PlaneNormalWorld.Y, Solution.PlaneNormalWorld.Z);
	Meta += FString::Printf(TEXT("normal_vs_up_deg=%.3f\n"), Solution.NormalVsUpDegrees);
	Meta += FString::Printf(TEXT("gravity_tilt_pre_snap_deg=%.3f\n"), Solution.PreSnapGravityTiltDeg);
	Meta += FString::Printf(TEXT("gravity_snap_applied=%d\n"), Solution.bGravitySnapped ? 1 : 0);
	Meta += FString::Printf(TEXT("plane_lift_cm=%.3f\n"), PlaneLiftCm);
	Meta += FString::Printf(TEXT("match_score=%.4f\n"), Solution.MatchScore);
	Meta += FString::Printf(TEXT("match_ncc=%.4f\n"), Solution.MatchNCC);
	Meta += FString::Printf(TEXT("match_coverage=%.4f\n"), Solution.MatchCoverage);
	Meta += FString::Printf(TEXT("ink_left=%d\n"), Solution.InkPixelsLeft);
	Meta += FString::Printf(TEXT("ink_right=%d\n"), Solution.InkPixelsRight);
	Meta += FString::Printf(TEXT("ink_inlier_ratio=%.4f\n"), Solution.InkInlierRatio);
	Meta += FString::Printf(TEXT("dense_solved=%d\n"), Solution.bDenseDisparitySolved ? 1 : 0);
	Meta += FString::Printf(TEXT("dense_error=%s\n"), *Solution.DenseDisparityError);
	Meta += FString::Printf(TEXT("depth_check_ratio=%.4f\n"), Solution.DepthDisagreementRatio);
	Meta += FString::Printf(TEXT("depth_check_passed=%d\n"), Solution.bDepthSelfCheckPassed ? 1 : 0);
	Meta += FString::Printf(TEXT("diagnostic=%s\n"),
		Solution.Diagnostic.IsEmpty() ? *Solution.Error : *Solution.Diagnostic);
	Meta += FString::Printf(TEXT("roi_gray_mean=%.2f\n"), Solution.RoiGrayMean);
	Meta += FString::Printf(TEXT("ink_paper_level=%.2f\n"), Solution.InkPaperLevel);
	Meta += FString::Printf(TEXT("rect_valid_ratio=%.4f\n"), Solution.RectValidRatio);
	Meta += FString::Printf(TEXT("solve_seconds=%.4f\n"), Solution.SolveSeconds);
	Meta += FString::Printf(TEXT("paper_pos=%.4f,%.4f,%.4f\n"),
		Solution.PaperWorld.GetLocation().X, Solution.PaperWorld.GetLocation().Y, Solution.PaperWorld.GetLocation().Z);
	Meta += FString::Printf(TEXT("paper_rot=%.4f,%.4f,%.4f\n"),
		Solution.PaperWorld.Rotator().Pitch, Solution.PaperWorld.Rotator().Yaw, Solution.PaperWorld.Rotator().Roll);
	Meta += FString::Printf(TEXT("paper_size_cm=%.3f,%.3f\n"), Solution.PaperWidthCm, Solution.PaperHeightCm);
	Meta += FString::Printf(TEXT("mm_per_px=%.4f\n"), Solution.MmPerPixel);
	Meta += FString::Printf(TEXT("rect_size=%d,%d\n"), Solution.RectifiedWidth, Solution.RectifiedHeight);

	FFileHelper::SaveStringToFile(Meta, *(BasePath + TEXT("_meta.txt")));

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 双目数据已落盘：%s（左图=%d 右图=%d 重采样=%d，后台耗时 %.0f ms）"),
		*Directory, bLeftSaved ? 1 : 0, bRightSaved ? 1 : 0, bRectSaved ? 1 : 0,
		static_cast<float>((FPlatformTime::Seconds() - DumpStart) * 1000.0));
}

void ACalliCameraTestActor::ApplyPixelsToScanActor(const TArray<FColor>& Pixels, int32 Width, int32 Height)
{
	ACalliScanActor* Scan = EnsureScanActor();
	if (!Scan)
	{
		UE_LOG(LogCalliCam, Error, TEXT("[CalliCam] 找不到/生成不了 CalliScanActor，本帧放弃"));
		bBusy = false;
		return;
	}

	PlaceScanActorAtView();

	// 单目兜底没有纸面位姿，也就没有可对齐的多帧：清掉融合缓冲，避免把上一轮的帧混进来
	Scan->ClearMrScanFrames();
	Scan->ClearMrScanCropBox();

	// 单目兜底：没有双目纸面解算，就用「扫描纸宽 / 图宽」估物理比例，
	// 反差直接在裁剪图上量（逐字达标判定仍然能跑，只是尺度精度差一截）。
	// 白平衡：这里的 Pixels 是原始相机帧（没经过纸面重采样），是识别的第二个
	// 矫正图入口，同样要做灰世界白平衡；参数是 const 引用，所以在本地拷贝上改。
	TArray<FColor> BalancedPixels = Pixels;
	if (bAutoWhiteBalance)
	{
		GrayWorldWhiteBalance(BalancedPixels);
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 单目兜底图已做灰世界白平衡（PICO 色偏修正）"));
	}

	PendingSolution = FCalliPaperSolution();
	PendingSolution.RectifiedPixels = BalancedPixels;
	PendingSolution.RectifiedWidth = Width;
	PendingSolution.RectifiedHeight = Height;
	PendingSolution.MmPerPixel = (Width > 0) ? (ScanPaperWidthCm * 10.0f / float(Width)) : 0.0f;

	const double HandoffStart = FPlatformTime::Seconds();
	if (!Scan->ScanFromColorImage(BalancedPixels, Width, Height))
	{
		bBusy = false;
		return;
	}

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 已交给识别（单目兜底，物理比例按 %.2f mm/px 估）：%d×%d（交接 %.1f ms）"),
		PendingSolution.MmPerPixel, Width, Height,
		static_cast<float>((FPlatformTime::Seconds() - HandoffStart) * 1000.0));

	bBusy = false;
	ScanPhase = ECalliScanPhase::Analyzing;
	ScanPhaseElapsedSeconds = 0.0f;
}

void ACalliCameraTestActor::ReleaseReadback()
{
	// 停采集并销毁 PICO 设备/会话（XR 原生句柄，必须显式释放）
	DestroyPicoEye(LeftPicoEye);
	DestroyPicoEye(RightPicoEye);
	bStereoCaptureActive = false;
	PicoSetupStage = EPicoCameraSetupStage::None;
	bPicoAsyncSuccess = false;
}

// ======================================================================
// 扫描 Actor
// ======================================================================

ACalliScanActor* ACalliCameraTestActor::EnsureScanActor()
{
	if (ScanActor && IsValid(ScanActor))
	{
		return ScanActor;
	}

	ScanActor = ScanActorOverride;
	if (ScanActor && IsValid(ScanActor))
	{
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 使用指定的扫描 Actor：%s"), *ScanActor->GetName());
	}
	else
	{
		ScanActor = nullptr;
		TActorIterator<ACalliScanActor> It(GetWorld());
		if (It)
		{
			ScanActor = *It;
		}
		if (ScanActor)
		{
			UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 使用关卡里的扫描 Actor：%s"), *ScanActor->GetName());
		}
	}

	if (!ScanActor && bSpawnScanActorIfMissing)
	{
		FActorSpawnParameters SpawnParams;
		SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		ScanActor = GetWorld()->SpawnActor<ACalliScanActor>(
			ACalliScanActor::StaticClass(), FTransform::Identity, SpawnParams);
		if (ScanActor)
		{
			UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 运行时生成扫描 Actor：%s"), *ScanActor->GetName());
		}
	}

	if (!ScanActor)
	{
		return nullptr;
	}

	// 本阶段不调框：关掉指针交互和编辑器鼠标，只保留识别与生成
	ScanActor->bAutoPointerFromViewport = false;
	ScanActor->bEnableCandidateInteraction = false;
	ScanActor->bShowSourceImage = bShowScanImage;
	ScanActor->PaperWidthCm = ScanPaperWidthCm;

	// 墨色先验：只保留黑 / 深灰墨迹，彩色分隔线、彩色标记按纸色屏蔽。
	// 图片识别链路默认关闭该开关，所以不会影响插件原有行为。
	ScanActor->bUseInkColorPrior = bUseInkColorPrior;

	// MR 实时路径的颜色统计：纸是暖白、墨是暖黑（彩度 11~20），
	// 朱丝栏红线彩度约 30~44、木桌 50~70。默认 0.12 的容差会把红线漏过去，收紧到 0.035；
	// 同时预处理只抹「luma > 0.55×纸」的彩色像素，暗墨和笔画边缘不受影响。
	if (bUseInkColorPrior)
	{
		ScanActor->InkColorChromaTolerance = FMath::Clamp(MrInkChromaTolerance, 0.015f, 0.15f);
	}

	// 实时字块走混合浮雕（方案 B）；图片扫描仍用原 Build。
	ScanActor->bUseMrRelief = true;
	// 纸边阴影/折痕：旧版存着 0.03 或关掉细线时，这里按新默认强制打开（5% / 细线开）。
	ScanActor->MrPaperBorderMarginRatio = FMath::Max(ScanActor->MrPaperBorderMarginRatio, 0.05f);
	ScanActor->bMrRemoveThinLines = true;

	// 逐字扫描会话的两条约定：
	// 1) 不显示候选框 —— 达标的字直接 3D 化，不达标的字不能有任何视觉提示；
	// 2) 重新扫描时保留已经生成的字块 —— 每帧只是「补上这一帧里达标的字」。
	ScanActor->bShowCandidateBoxes = false;
	ScanActor->bKeepGeneratedGlyphsOnRescan = true;
	// 浮起高度由本 Actor 的上升动画负责（每个字随机 2~3cm），插件只把字放在纸面
	ScanActor->SetGlyphLiftCm(0.0f);

	// 实时字块用混合浮雕（BuildMrRelief），厚度倍数从本 Actor 透传；图片路径不受影响
	ScanActor->GlyphReliefScale = GlyphReliefScale;

	return ScanActor;
}

void ACalliCameraTestActor::PlaceScanActorAtView()
{
	FVector CameraLocation = FVector::ZeroVector;
	FRotator CameraRotation = FRotator::ZeroRotator;
	if (!GetViewCameraPose(CameraLocation, CameraRotation))
	{
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 拿不到玩家相机位姿，扫描面板保持在原地"));
		return;
	}

	ScanActor->SetActorScale3D(FVector::OneVector);

	const FVector TargetLocation = CameraLocation + CameraRotation.Vector() * PlaneDistanceCm;

	// 扫描 Actor 的纸面法线是本地 -X（朝向观者），所以让它本地 +X 与视线同向，面板就正对自己
	ScanActor->SetActorLocationAndRotation(
		TargetLocation, CameraRotation, false, nullptr, ETeleportType::TeleportPhysics);

	// 只有这里打日志，才能区分「面板没摆对」和「渲染没出来」
	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 面板就位：相机=%s 朝向=%s → 面板=%s（正前 %.1f cm，纸宽 %.1f cm）"),
		*CameraLocation.ToCompactString(), *CameraRotation.ToCompactString(),
		*TargetLocation.ToCompactString(), PlaneDistanceCm, ScanPaperWidthCm);
}

// ======================================================================
// 单字识别状态机（抓帧 → 选右边一个字 → 判质量 → 3D 化）
// ======================================================================

void ACalliCameraTestActor::ResetScanPhaseToIdle()
{
	ScanPhase = ECalliScanPhase::Idle;
	ScanPhaseElapsedSeconds = 0.0f;
}

void ACalliCameraTestActor::TickScanSession(float DeltaSeconds)
{
	ScanPhaseElapsedSeconds += DeltaSeconds;
	if (bPointerSessionActive)
	{
		PointerSessionElapsedSeconds += DeltaSeconds;
	}

	// ---- 注视会话：头一动就取消（玩家用「动头」表达「不要这个」）----
	// 识别圈倒计时阶段不判：这时目标已经圈好了，头动不会改变目标
	if (bGazeSessionActive && bPointerSessionActive && bCancelOnHeadMove)
	{
		if (GazeCancelGraceRemaining > 0.0f)
		{
			GazeCancelGraceRemaining = FMath::Max(0.0f, GazeCancelGraceRemaining - DeltaSeconds);
		}
		else if (HeadMovedBeyondThreshold())
		{
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 头动了（超过 %.0f cm / %.0f°），取消本次注视扫描"),
				GazeCancelMoveCm, GazeCancelTurnDeg);
			EndPointerSession(TEXT("已取消，头动了"),
				FLinearColor(1.0f, 0.8f, 0.15f));
			return;
		}
	}

	// 会话没有超时：一直重抓重识别，直到识别成功，或头动取消
	switch (ScanPhase)
	{
	case ECalliScanPhase::Analyzing:
		// 会话被取消 / 停相机后，这一帧再回来也不再出字
		if (!bPointerSessionActive)
		{
			PendingSolution.RectifiedPixels.Reset();
			ResetScanPhaseToIdle();
			break;
		}
		if (ScanActor && IsValid(ScanActor) && ScanActor->IsScanReady())
		{
			// 成功时 EvaluatePointerTarget 内部会结束会话并浮出识别圈倒计时
			EvaluatePointerTarget();
			if (PendingGenerateIndices.Num() > 0)
			{
				ScanPhase = ECalliScanPhase::Generating;
			}
			else if (bPointerSessionActive && ScanPhase == ECalliScanPhase::Analyzing)
			{
				// 这一帧没达标：会话还在跑，过一会儿自动重抓（提示已经给了怎么调视角）
				ResetScanPhaseToIdle();
			}
		}
		else if (ScanPhaseElapsedSeconds > 6.0f)
		{
			UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 识别 6 秒没有结果，这一帧放弃"));
			// 注视模式不许给「抬头/低头/换个地方看」这类会改变目标的提示，
			// 连续 6 秒还不行只提示一句 Move closer（这个动作不改变目标）
			FlashPointerHint(TEXT("请靠近一点，保持不动"),
				FLinearColor(1.0f, 0.8f, 0.15f), 3.0f);
			PendingSolution.RectifiedPixels.Reset();
			ResetScanPhaseToIdle();
		}
		break;

	case ECalliScanPhase::Generating:
		ProcessPendingGeneration();
		break;

	case ECalliScanPhase::Capturing:
	case ECalliScanPhase::Idle:
	default:
		break;
	}

	// ---- 会话内自动重抓：上一帧没成，隔 PointerRetryIntervalSeconds 再来一帧 ----
	if (bPointerSessionActive && ScanPhase == ECalliScanPhase::Idle && !bBusy
		&& ScanPhaseElapsedSeconds >= FMath::Max(0.2f, PointerRetryIntervalSeconds))
	{
		StartPointerCapture();
	}
}

void ACalliCameraTestActor::BuildCandidateCoverMask()
{
	const int32 MaskW = PendingSolution.RectifiedWidth;
	const int32 MaskH = PendingSolution.RectifiedHeight;
	CandidateCoverMask.Reset();
	if (MaskW <= 0 || MaskH <= 0 || !ScanActor || !IsValid(ScanActor))
	{
		return;
	}

	CandidateCoverMask.SetNumZeroed(MaskW * MaskH);
	for (int32 Index = 0; Index < ScanActor->GetCandidateCount(); ++Index)
	{
		const FCalliGlyphBox& Other = ScanActor->GetCandidateBox(Index);
		const int32 X0 = FMath::Clamp(Other.X0 - 1, 0, MaskW);
		const int32 X1 = FMath::Clamp(Other.X1 + 1, 0, MaskW);
		const int32 Y0 = FMath::Clamp(Other.Y0 - 1, 0, MaskH);
		const int32 Y1 = FMath::Clamp(Other.Y1 + 1, 0, MaskH);
		for (int32 Y = Y0; Y < Y1; ++Y)
		{
			FMemory::Memset(&CandidateCoverMask[Y * MaskW + X0], 1, X1 - X0);
		}
	}
}


bool ACalliCameraTestActor::EvaluateCandidateQuality(int32 Index, float& OutCos, float& OutContrast,
	float& OutSizeCm, float& OutRingInk, float& OutAspect, FVector& OutWorld) const
{
	if (!ScanActor || !IsValid(ScanActor))
	{
		OutCos = 0.0f;
		OutContrast = 0.0f;
		OutSizeCm = 0.0f;
		OutRingInk = 0.0f;
		OutAspect = 1.0f;
		OutWorld = FVector::ZeroVector;
		return false;
	}

	return EvaluateBoxQuality(ScanActor->GetCandidateBox(Index),
		ScanActor->GetCandidateWorldLocation(Index), OutCos, OutContrast, OutSizeCm, OutRingInk,
		OutAspect, true);
}

bool ACalliCameraTestActor::EvaluateBoxQuality(const FCalliGlyphBox& Box, const FVector& World,
	float& OutCos, float& OutContrast, float& OutSizeCm, float& OutRingInk, float& OutAspect,
	bool bCheckInsideImage) const
{
	OutCos = 0.0f;
	OutContrast = 0.0f;
	OutSizeCm = 0.0f;
	OutRingInk = 0.0f;
	OutAspect = 1.0f;

	if (PendingSolution.MmPerPixel <= 0.0f || PendingSolution.RectifiedWidth <= 0)
	{
		return false;
	}

	if (Box.Width() <= 0 || Box.Height() <= 0)
	{
		return false;
	}

	const float MmPerPixel = PendingSolution.MmPerPixel;
	const float WidthCm = Box.Width() * MmPerPixel * 0.1f;
	const float HeightCm = Box.Height() * MmPerPixel * 0.1f;
	OutSizeCm = FMath::Max(WidthCm, HeightCm);
	OutAspect = FMath::Max(WidthCm, HeightCm) / FMath::Max(0.01f, FMath::Min(WidthCm, HeightCm));

	// ① 视线角度：逐字用「眼睛 → 这个字」的方向和纸面法线比较，
	//    纸面上不同位置的字角度略有差别，所以这是一个「逐字」而不是「整幅图」的判据
	FVector HeadLocation = FVector::ZeroVector;
	FRotator HeadRotation = FRotator::ZeroRotator;
	const FVector Normal = PendingSolution.PlaneNormalWorld.GetSafeNormal();
	if (!Normal.IsNearlyZero() && GetViewCameraPose(HeadLocation, HeadRotation))
	{
		const FVector ToGlyph = (World - HeadLocation).GetSafeNormal();
		// 纸面法线背离观者（指向纸背面），点乘取绝对值就是「越正对越接近 1」
		OutCos = ToGlyph.IsNearlyZero() ? 0.0f : FMath::Abs(FVector::DotProduct(ToGlyph, Normal));
	}
	else
	{
		// 拿不到头位姿时不该把整页字都判死：这一项按「正对」放行
		OutCos = 1.0f;
	}

	// ② 墨迹反差：同一幅重采样图里的纯局部比值，和曝光/环境光无关
	OutContrast = MeasureBoxInkContrast(PendingSolution.RectifiedPixels,
		PendingSolution.RectifiedWidth, PendingSolution.RectifiedHeight, Box);

	// ③ 是不是一个「完整独立的字」：框外紧邻一圈还有大量墨 → 这是从更大一团墨里切出来的碎片
	OutRingInk = MeasureBoxRingInk(PendingSolution.RectifiedPixels,
		PendingSolution.RectifiedWidth, PendingSolution.RectifiedHeight, Box, 0.12f,
		CandidateCoverMask.Num() > 0 ? &CandidateCoverMask : nullptr);

	const int32 LongSidePx = FMath::Max(Box.Width(), Box.Height());

	// 尺寸判据 = max(绝对下限, 比例 × 纸宽) 到 比例 × 纸宽：
	// 写死厘米只服务小字，换大纸写大字（一个字 8~10cm）会被绝对上限整片挡掉。
	const float MinSizeCm = GetEffectiveMinGlyphSizeCm();
	const float MaxSizeCm = GetEffectiveMaxGlyphSizeCm();

	// ④ 贴边：重采样图的边界就是纸掩膜边界 + 纸外填充的位置。
	//    贴边的候选十有八九被「纸外填充」抹掉了一半（= 半个字的直接来源），宁可这帧不做。
	const int32 BorderMargin = FMath::Max(0, GlyphAcceptBorderMarginPx);
	const bool bInsideOk = !bCheckInsideImage
		|| (Box.X0 >= BorderMargin && Box.Y0 >= BorderMargin
			&& Box.X1 <= PendingSolution.RectifiedWidth - BorderMargin
			&& Box.Y1 <= PendingSolution.RectifiedHeight - BorderMargin);

	const bool bSizeOk = OutSizeCm >= MinSizeCm && OutSizeCm <= MaxSizeCm;
	const bool bCosOk = OutCos >= GlyphAcceptMinCos;
	const bool bScaleOk = MmPerPixel <= GlyphAcceptMaxMmPerPixel;
	const bool bContrastOk = OutContrast >= GlyphAcceptMinContrast;
	const bool bPixelsOk = LongSidePx >= GlyphAcceptMinLongSidePx;
	const bool bAspectOk = OutAspect <= GlyphAcceptMaxAspect;
	const bool bWholeGlyphOk = OutRingInk <= GlyphAcceptMaxRingInk;

	return bSizeOk && bCosOk && bScaleOk && bContrastOk && bPixelsOk && bAspectOk && bWholeGlyphOk
		&& bInsideOk;
}

float ACalliCameraTestActor::GetEffectiveMinGlyphSizeCm() const
{
	const float RatioCm = FrameMedianGlyphCm * FMath::Max(0.0f, GlyphSizeRatioMinOfMedian);
	// 中位数可能被「几个字连成的大块」抬高（真机实录 10.68/7.48cm），
	// 所以比例下限再夹一个 2.5cm 的天花板：不能让下限涨到「正常字都算太小」。
	return FMath::Max(GlyphAcceptMinSizeCm, FMath::Min(RatioCm, 2.5f));
}

float ACalliCameraTestActor::GetEffectiveMaxGlyphSizeCm() const
{
	const float RatioCm = FrameMedianGlyphCm * FMath::Max(0.5f, GlyphSizeRatioMaxOfMedian);
	// 本帧候选太少（中位数=0）时用绝对上限兜底
	return (RatioCm > 0.0f) ? FMath::Min(GlyphAcceptMaxSizeCm, RatioCm) : GlyphAcceptMaxSizeCm;
}

float ACalliCameraTestActor::ComputeFrameMedianGlyphCm() const
{
	if (!ScanActor || !IsValid(ScanActor) || PendingSolution.MmPerPixel <= 0.0f)
	{
		return 0.0f;
	}

	const float CmPerPx = PendingSolution.MmPerPixel * 0.1f;
	TArray<float> Sizes;
	Sizes.Reserve(ScanActor->GetCandidateCount());
	for (int32 Index = 0; Index < ScanActor->GetCandidateCount(); ++Index)
	{
		const FCalliGlyphBox& Box = ScanActor->GetCandidateBox(Index);
		const float LongSidePx = FMath::Max(Box.Width(), Box.Height());
		if (LongSidePx >= 6.0f)
		{
			Sizes.Add(LongSidePx * CmPerPx);
		}
	}

	// 少于 8 个时样本不够，宁可退回绝对阈值：真机实录首帧 6 个候选算出 10.68cm，
	// 直接把整页的尺寸下限抬到 4.8cm，字全被挡
	if (Sizes.Num() < 8)
	{
		return 0.0f;
	}

	Sizes.Sort();
	return Sizes[Sizes.Num() / 2];
}

int32 ACalliCameraTestActor::ComputeGlyphTriangleBudget(int32 LongSidePx) const
{
	// 小字省面、大字多给：字块越大，同样的步长下细节越多，不该统一压到最低
	const int32 LargePx = FMath::Max(16, GlyphMeshLargeLongSidePx);
	const int32 Budget = (LongSidePx >= LargePx) ? GlyphMeshTriangleBudgetLarge : GlyphMeshTriangleBudget;
	return FMath::Max(64, Budget);
}



void ACalliCameraTestActor::ProcessPendingGeneration()
{
	if (!ScanActor || !IsValid(ScanActor) || PendingGenerateIndices.Num() == 0)
	{
		PendingGenerateIndices.Reset();
		ResetScanPhaseToIdle();
		return;
	}

	const int32 BatchSize = FMath::Max(1, GlyphsPerFrame);
	int32 GeneratedThisFrame = 0;
	bool bAnyGeneratedOk = false;

	while (PendingGenerateIndices.Num() > 0 && GeneratedThisFrame < BatchSize)
	{
		const int32 Index = PendingGenerateIndices[0];
		PendingGenerateIndices.RemoveAt(0);
		++GeneratedThisFrame;

		const double GenerateStart = FPlatformTime::Seconds();

		// 面数按「这个字有多大」分档，而不是全页统一：小楷 800 面就够、大纸大字给 1200。
		// 插件默认 20000/字，几十个字就是二三十万面 + 几十次 DrawCall，头显上直接掉帧。
		if (ScanActor->GetCandidateBox(Index).Width() > 0)
		{
			const FCalliGlyphBox& GenBox = ScanActor->GetCandidateBox(Index);
			ScanActor->TriangleBudgetPerGlyph = ComputeGlyphTriangleBudget(
				FMath::Max(GenBox.Width(), GenBox.Height()));
		}

		const bool bOk = ScanActor->GenerateCandidate(Index);
		const float GenerateMs = static_cast<float>((FPlatformTime::Seconds() - GenerateStart) * 1000.0);

		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 逐字生成：候选 #%d %s（%.1f ms）"),
			Index, bOk ? TEXT("已 3D 化") : TEXT("生成失败（框内墨迹不够？）"), GenerateMs);
		bAnyGeneratedOk |= bOk;

		// 生成时字块摆在「当帧纸面坐标系」里，位置是对的。
		// 立刻把它挪出纸面 Actor：Detach 成普通世界对象（保持世界位姿）——
		// 之后纸面每帧跟随解算结果时不会拽动它；PTW + Masked 材质已保证画面稳定。
		UCalliGlyphComponent* Glyph = bOk ? ScanActor->GetGeneratedGlyph(Index) : nullptr;
		if (Glyph)
		{
			const FVector FinalWorld = Glyph->GetComponentLocation();

			// 识别成功：本字 3D 化完成的当下播放一次提示音（就在字块位置）。
			// 每个字只在这一处播一次——批量生成时后续帧各自进到这里，
			// 不在队列清空/回合收尾处再补播，避免一轮识别响个不停。
			if (GlyphSuccessSound)
			{
				UGameplayStatics::PlaySoundAtLocation(this, GlyphSuccessSound, FinalWorld);
			}

			// 「浮起」= 沿纸面法线朝观者方向走。
			// 纸面法线 N 背对相机，所以 -N 就是朝观者：纸平放在桌面时 -N 恰好是世界竖直向上；
			// 纸贴在墙上时 -N 是「从墙面向外」，字往外浮，不会往墙里钻。
			// （旧版按「与世界上方向同侧」取号，墙纸上 N 几乎水平、点积≈0，取号随机，
			//  一半概率会把字往墙里推。）
			FVector LiftDir = FVector::UpVector;
			{
				const FVector PaperNormal = PendingSolution.PlaneNormalWorld.GetSafeNormal();
				if (!PaperNormal.IsNearlyZero())
				{
					LiftDir = -PaperNormal;
				}
			}

			Glyph->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
			Glyph->SetWorldLocation(FinalWorld);

			// 每个字在 [GlyphLiftMinCm, GlyphLiftMaxCm] 里随机取一个浮起高度：
			// 同一个字重复识别时不会每次都停在同一高度、完全重叠
			const float LiftMin = FMath::Max(0.0f, FMath::Min(GlyphLiftMinCm, GlyphLiftMaxCm));
			const float LiftMax = FMath::Max(LiftMin, FMath::Max(GlyphLiftMinCm, GlyphLiftMaxCm));
			const float LiftCm = (LiftMax - LiftMin > KINDA_SMALL_NUMBER)
				? FMath::FRandRange(LiftMin, LiftMax) : LiftMin;

			if ((bEnableGlyphPop || GlyphRiseSeconds > 0.0f) && LiftCm > KINDA_SMALL_NUMBER)
			{
				FCalliRisingGlyph Rise;
				Rise.Glyph = Glyph;
				// 起点就在纸面（插件落点），终点是朝观者方向 LiftCm：
				// 先出现在原来的字上，再弹到空中，方向永远不会反。
				Rise.StartWorld = FinalWorld;
				Rise.TargetWorld = FinalWorld + LiftDir * LiftCm;
				Rise.LiftDirection = LiftDir;
				Rise.LiftCm = LiftCm;
				Rise.BaseRotation = Glyph->GetComponentQuat();
				Rise.BaseScale = Glyph->GetComponentScale();
				Rise.Duration = bEnableGlyphPop
					? FMath::Max(0.05f, GlyphPopSeconds) : GlyphRiseSeconds;
				Rise.Elapsed = 0.0f;
				RisingGlyphs.Add(Rise);

				UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 字块浮起高度 %.2f cm（范围 %.2f~%.2f）"), LiftCm, LiftMin, LiftMax);
			}
			else
			{
				// 不动效：字块已经停在最终位置，直接开放手势抓取（默认静止，不悬浮）
				ScanActor->EnableGlyphGrab(Glyph);
				RegisterGlyphTouch(Glyph);
				RegisterFloatingGlyph(Glyph, Glyph->GetComponentLocation());
			}
		}
	}

	if (PendingGenerateIndices.Num() > 0)
	{
		return;   // 还有剩下的，下一帧继续
	}

	// 队列清空：回空闲，等下一个抓帧间隔
	ResetScanPhaseToIdle();

	if (bAnyGeneratedOk)
	{
		// 出字 = 本轮识别成功，直接收工；先移开视线才允许下一次自动触发
		bGazeAwaitingRearm = true;
		EndPointerSession(TEXT("字迹已生成，可以看下一个字"),
			FLinearColor(0.3f, 1.0f, 0.4f));
	}
	else
	{
		// 生成失败（框内墨迹不够等）：会话继续，过一会儿自动重抓
		FlashPointerHint(TEXT("生成失败，正在重试"), FLinearColor(1.0f, 0.8f, 0.15f), 3.0f);
	}

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 本次识别结束：%s（面预算 %d/字）；%s"),
		bAnyGeneratedOk ? TEXT("已生成 1 个字") : TEXT("生成失败"),
		FMath::Max(GlyphMeshTriangleBudget, GlyphMeshTriangleBudgetLarge),
		bAnyGeneratedOk ? TEXT("会话结束，等下一次注视停留") : TEXT("会话继续重抓"));
}

void ACalliCameraTestActor::UpdateGlyphRise(float DeltaSeconds)
{
	if (RisingGlyphs.Num() == 0)
	{
		return;
	}

	for (int32 i = RisingGlyphs.Num() - 1; i >= 0; --i)
	{
		FCalliRisingGlyph& Rise = RisingGlyphs[i];
		UCalliGlyphComponent* Glyph = Rise.Glyph.Get();
		if (!Glyph)
		{
			RisingGlyphs.RemoveAtSwap(i);
			continue;
		}

		Rise.Elapsed += DeltaSeconds;
		const float Duration = FMath::Max(0.01f, Rise.Duration);
		const float Alpha = FMath::Clamp(Rise.Elapsed / Duration, 0.0f, 1.0f);

		// 位置：easeOutBack（起步冲、越过目标约 10% 再回落），像从纸面「跳」出来
		// 厚度：字块局部 X 轴就是网格厚度方向（背面在 0，正面朝观者），
		//       从薄到厚长出来，视觉上就是 2D 墨迹变成立体字。
		// 姿态：起始带一点倾斜，随弹出回正。
		const float Back = 1.0f + 2.70158f * FMath::Pow(Alpha - 1.0f, 3.0f)
			+ 1.70158f * FMath::Pow(Alpha - 1.0f, 2.0f);
		float HeightCm = Rise.LiftCm;
		float Thickness = 1.0f;
		float TiltDeg = 0.0f;

		if (bEnableGlyphPop)
		{
			HeightCm = Rise.LiftCm * Back;
			const float StartThickness = FMath::Clamp(GlyphPopStartThickness, 0.05f, 1.0f);
			Thickness = StartThickness + (1.0f - StartThickness) * Back;
			TiltDeg = FMath::Max(0.0f, GlyphPopTiltDeg) * FMath::Square(1.0f - Alpha);
		}
		else
		{
			// 旧行为：直线上升 + 缓出
			const float Eased = 1.0f - FMath::Square(1.0f - Alpha);
			HeightCm = Rise.LiftCm * Eased;
		}

		const FVector WorldPos = Rise.StartWorld + Rise.LiftDirection * HeightCm;
		const FQuat TiltAxisRot(Rise.BaseRotation.GetAxisY(), FMath::DegreesToRadians(TiltDeg));
		Glyph->SetWorldLocationAndRotation(WorldPos, TiltAxisRot * Rise.BaseRotation);
		Glyph->SetWorldScale3D(FVector(Rise.BaseScale.X * Thickness, Rise.BaseScale.Y, Rise.BaseScale.Z));

		if (Alpha >= 1.0f)
		{
			// 动效结束：精确还原姿态与缩放（抓取盒按这个包围盒创建）
			Glyph->SetWorldLocationAndRotation(Rise.TargetWorld, Rise.BaseRotation);
			Glyph->SetWorldScale3D(Rise.BaseScale);

			// 落定 = 静态（不悬浮），开放手势抓取；要悬浮必须等指尖 hit
			if (ScanActor)
			{
				ScanActor->EnableGlyphGrab(Glyph);
			}
			RegisterGlyphTouch(Glyph);
			RegisterFloatingGlyph(Glyph, Rise.TargetWorld);
			RisingGlyphs.RemoveAtSwap(i);
		}
	}
}

void ACalliCameraTestActor::RegisterFloatingGlyph(UCalliGlyphComponent* Glyph, const FVector& AnchorWorld)
{
	if (!IsValid(Glyph))
	{
		return;
	}

	const FQuat Rot = Glyph->GetComponentQuat();

	if (FCalliFloatingGlyph* Existing = FindFloatingGlyph(Glyph))
	{
		// 重复登记：只刷新基准，相位保持不变（漂浮不会重新开始）
		Existing->AnchorWorld = AnchorWorld;
		Existing->BaseRotation = Rot;
		Existing->AxisX = Rot.GetAxisX();
		Existing->AxisY = Rot.GetAxisY();
		Existing->AxisZ = Rot.GetAxisZ();
		return;
	}

	FCalliFloatingGlyph Entry;
	Entry.Glyph = Glyph;
	Entry.AnchorWorld = AnchorWorld;
	Entry.BaseRotation = Rot;
	Entry.AxisX = Rot.GetAxisX();
	Entry.AxisY = Rot.GetAxisY();
	Entry.AxisZ = Rot.GetAxisZ();
	// 整页共享一条气流：每个字只错开一点相位/时间/幅度，避免整体同步、也不至于各晃各的
	Entry.PhaseOffsetSeconds = FMath::FRandRange(0.0f, 3.0f);
	Entry.TimeScale = FMath::FRandRange(0.9f, 1.1f);
	Entry.AmplitudeScale = FMath::FRandRange(0.88f, 1.16f);
	Entry.bFloatEnabled = false;   // 默认静止，等 hit
	FloatingGlyphs.Add(Entry);
}

void ACalliCameraTestActor::EnableGlyphFloat(UCalliGlyphComponent* Glyph)
{
	if (!IsValid(Glyph))
	{
		return;
	}
	FCalliFloatingGlyph* Entry = FindFloatingGlyph(Glyph);
	if (!Entry)
	{
		// 还在弹出动画里：等落定登记后，下一次 hit 再生效
		return;
	}
	if (Entry->bFloatEnabled)
	{
		return;
	}

	Entry->bFloatEnabled = true;
	// 比对等流程可能刚把字迹强行摘下来；不清这个标记，下一帧会被当成「刚松手」重新冻结
	Entry->bWasGrabbed = false;
	Entry->Elapsed = 0.0f;
	Entry->SmoothedOffset = FVector::ZeroVector;
	// 从「现在这个位置」开始漂：hit 之前可能被移动过
	Entry->AnchorWorld = Glyph->GetComponentLocation();
	Entry->BaseRotation = Glyph->GetComponentQuat();
	Entry->AxisX = Entry->BaseRotation.GetAxisX();
	Entry->AxisY = Entry->BaseRotation.GetAxisY();
	Entry->AxisZ = Entry->BaseRotation.GetAxisZ();
}

void ACalliCameraTestActor::RemoveFloatingGlyph(const UCalliGlyphComponent* Glyph)
{
	for (int32 i = FloatingGlyphs.Num() - 1; i >= 0; --i)
	{
		if (FloatingGlyphs[i].Glyph.Get() == Glyph)
		{
			FloatingGlyphs.RemoveAtSwap(i);
		}
	}
}

FCalliFloatingGlyph* ACalliCameraTestActor::FindFloatingGlyph(const UCalliGlyphComponent* Glyph)
{
	for (FCalliFloatingGlyph& Entry : FloatingGlyphs)
	{
		if (Entry.Glyph.Get() == Glyph)
		{
			return &Entry;
		}
	}
	return nullptr;
}

void ACalliCameraTestActor::UpdateGlyphFloat(float DeltaSeconds)
{
	if (FloatingGlyphs.Num() == 0 || DeltaSeconds <= 0.0f)
	{
		return;
	}

	// 整页共享的时间轴：所有字用同一条气流，只错开各自的相位
	GlyphFloatFieldTime += DeltaSeconds;

	const float VertAmp = FMath::Max(0.0f, GlyphFloatVerticalAmplitudeCm);
	const float LatAmp = FMath::Max(0.0f, GlyphFloatLateralAmplitudeCm);
	const float DepthAmp = FMath::Max(0.0f, GlyphFloatDepthAmplitudeCm);
	const float BasePeriod = FMath::Max(1.0f, GlyphFloatPeriodSeconds);
	const float RotDeg = FMath::Max(0.0f, GlyphFloatRotWobbleDeg);
	const float RotPeriod = FMath::Max(1.0f, GlyphFloatRotPeriodSeconds);
	const float RampSeconds = FMath::Max(0.0f, GlyphFloatRampSeconds);
	const float FollowSpeed = 1.0f / FMath::Max(0.05f, GlyphFloatFollowSeconds);
	const float TwoPi = 2.0f * PI;

	for (int32 i = FloatingGlyphs.Num() - 1; i >= 0; --i)
	{
		FCalliFloatingGlyph& Entry = FloatingGlyphs[i];
		UCalliGlyphComponent* Glyph = Entry.Glyph.Get();
		if (!IsValid(Glyph))
		{
			FloatingGlyphs.RemoveAtSwap(i);
			continue;
		}

		// 被抓着：绝不写变换（PICO 抓取组件每帧都在写）。
		if (ScanActor && ScanActor->IsGlyphBeingGrabbed(Glyph))
		{
			Entry.bWasGrabbed = true;
			continue;
		}

		// 刚松手：默认回到静止（等下一次 hit），冻结在松手位置
		if (Entry.bWasGrabbed)
		{
			Entry.bWasGrabbed = false;
			Entry.bFloatEnabled = false;
			Entry.Elapsed = 0.0f;
			Entry.SmoothedOffset = FVector::ZeroVector;
			continue;
		}

		if (!bEnableGlyphFloat || !Entry.bFloatEnabled)
		{
			continue;
		}

		Entry.Elapsed += DeltaSeconds;
		const float T = GlyphFloatFieldTime * Entry.TimeScale + Entry.PhaseOffsetSeconds;

		// 三轴分层：垂直为主；左右 / 前后用互质倍周期，避免合成出短循环
		const FVector TargetOffset =
			Entry.AxisZ * (VertAmp * Entry.AmplitudeScale * FMath::Sin(TwoPi * T / BasePeriod))
			+ Entry.AxisY * (LatAmp * Entry.AmplitudeScale
				* FMath::Sin(TwoPi * T / (BasePeriod * 11.0f / 6.0f) + 1.3f))
			+ Entry.AxisX * (DepthAmp * Entry.AmplitudeScale
				* FMath::Sin(TwoPi * T / (BasePeriod * 9.0f / 6.0f) + 2.7f));

		// 幅度渐入：hit 开启后从 0 平滑长到满幅
		float Ramp = 1.0f;
		if (RampSeconds > KINDA_SMALL_NUMBER)
		{
			const float R = FMath::Clamp(Entry.Elapsed / RampSeconds, 0.0f, 1.0f);
			Ramp = R * R * (3.0f - 2.0f * R);
		}

		// 弹簧跟随：目标乘渐入后，再让当前位置指数逼近，动作才有惯性、不像机械正弦
		Entry.SmoothedOffset = FMath::VInterpTo(
			Entry.SmoothedOffset, TargetOffset * Ramp, DeltaSeconds, FollowSpeed);
		const FVector Offset = Entry.SmoothedOffset;

		// 姿态：只做 1° 级慢摆（绕字块局部竖直轴偏航 + 少量俯仰），保证字仍然可读
		const float YawDeg = RotDeg * Ramp * FMath::Sin(TwoPi * T / RotPeriod);
		const float PitchDeg = RotDeg * 0.4f * Ramp * FMath::Sin(TwoPi * T / (RotPeriod * 1.3f) + 1.9f);
		const FQuat Wobble =
			FQuat(Entry.AxisZ, FMath::DegreesToRadians(YawDeg)) *
			FQuat(Entry.AxisY, FMath::DegreesToRadians(PitchDeg));

		Glyph->SetWorldLocationAndRotation(
			Entry.AnchorWorld + Offset, (Wobble * Entry.BaseRotation).GetNormalized());
	}
}

float ACalliCameraTestActor::MeasureBoxInkContrast(const TArray<FColor>& Pixels, int32 Width, int32 Height,
	const FCalliGlyphBox& Box)
{
	if (Width <= 0 || Height <= 0 || Pixels.Num() < Width * Height)
	{
		return 0.0f;
	}

	const int32 X0 = FMath::Clamp(Box.X0, 0, Width - 1);
	const int32 X1 = FMath::Clamp(Box.X1, X0 + 1, Width);
	const int32 Y0 = FMath::Clamp(Box.Y0, 0, Height - 1);
	const int32 Y1 = FMath::Clamp(Box.Y1, Y0 + 1, Height);

	// 抽样步长：框再大也只统计约 3000 个点，判定开销可以忽略
	const int32 BoxW = X1 - X0;
	const int32 BoxH = Y1 - Y0;
	const int32 Step = FMath::Max(1, FMath::RoundToInt(FMath::Sqrt(float(BoxW) * float(BoxH) / 3000.0f)));

	TArray<uint8> Luma;
	Luma.Reserve(BoxW * BoxH / (Step * Step) + 1);

	double Sum = 0.0;
	for (int32 Y = Y0; Y < Y1; Y += Step)
	{
		for (int32 X = X0; X < X1; X += Step)
		{
			const FColor& Color = Pixels[Y * Width + X];
			const uint8 Value = static_cast<uint8>(0.299f * Color.R + 0.587f * Color.G + 0.114f * Color.B);
			Luma.Add(Value);
			Sum += Value;
		}
	}

	if (Luma.Num() < 16)
	{
		return 0.0f;
	}

	const float Mean = static_cast<float>(Sum / Luma.Num());
	if (Mean <= 1.0f)
	{
		return 0.0f;
	}

	// 最暗 10% 的均值当「墨」，整体均值当「纸」：同一幅图内的比值，和曝光/环境光无关
	Luma.Sort();
	const int32 DarkCount = FMath::Max(1, Luma.Num() / 10);
	double DarkSum = 0.0;
	for (int32 Index = 0; Index < DarkCount; ++Index)
	{
		DarkSum += Luma[Index];
	}
	const float DarkMean = static_cast<float>(DarkSum / DarkCount);

	return FMath::Max(0.0f, (Mean - DarkMean) / Mean);
}

float ACalliCameraTestActor::MeasureBoxRingInk(const TArray<FColor>& Pixels, int32 Width, int32 Height,
	const FCalliGlyphBox& Box, float MarginRatio, const TArray<uint8>* CoverMask)
{
	if (Width <= 0 || Height <= 0 || Pixels.Num() < Width * Height)
	{
		return 0.0f;
	}

	// 内框（原字块框）在外扩区域里的位置：只用来区分「框内 / 框外紧邻的一圈」
	const int32 InnerX0 = FMath::Clamp(Box.X0, 0, Width - 1);
	const int32 InnerX1 = FMath::Clamp(Box.X1, InnerX0 + 1, Width);
	const int32 InnerY0 = FMath::Clamp(Box.Y0, 0, Height - 1);
	const int32 InnerY1 = FMath::Clamp(Box.Y1, InnerY0 + 1, Height);

	// 外扩：按长边的一个比例，至少 2 像素（太薄的一圈统计不出东西）
	const int32 Margin = FMath::Max(2,
		FMath::RoundToInt(FMath::Max(InnerX1 - InnerX0, InnerY1 - InnerY0) * MarginRatio));
	const int32 OuterX0 = FMath::Max(0, InnerX0 - Margin);
	const int32 OuterX1 = FMath::Min(Width, InnerX1 + Margin);
	const int32 OuterY0 = FMath::Max(0, InnerY0 - Margin);
	const int32 OuterY1 = FMath::Min(Height, InnerY1 + Margin);

	const int32 OuterW = OuterX1 - OuterX0;
	const int32 OuterH = OuterY1 - OuterY0;
	if (OuterW <= 0 || OuterH <= 0)
	{
		return 0.0f;
	}

	// 抽样步长：外扩区域再大也只统计约 6000 个点
	const int32 Step = FMath::Max(1,
		FMath::RoundToInt(FMath::Sqrt(float(OuterW) * float(OuterH) / 6000.0f)));

	TArray<uint8> AllLuma;
	TArray<uint8> RingLuma;
	const int32 SampleBudget = OuterW * OuterH / (Step * Step) + 1;
	AllLuma.Reserve(SampleBudget);
	RingLuma.Reserve(SampleBudget);

	for (int32 Y = OuterY0; Y < OuterY1; Y += Step)
	{
		for (int32 X = OuterX0; X < OuterX1; X += Step)
		{
			const FColor& Color = Pixels[Y * Width + X];
			const uint8 Value = static_cast<uint8>(0.299f * Color.R + 0.587f * Color.G + 0.114f * Color.B);
			AllLuma.Add(Value);

			const bool bInsideBox = X >= InnerX0 && X < InnerX1 && Y >= InnerY0 && Y < InnerY1;
			if (!bInsideBox)
			{
				// 邻列的候选框不算「我这个字的框外墨」：竖排字距只有 1~1.5cm，
				// 不剔除会把正常字误判成半个字（真机实录：框外墨 0.47/0.30 的其实都是完整字）
				const bool bCoveredByNeighbor = CoverMask
					&& CoverMask->IsValidIndex(Y * Width + X) && (*CoverMask)[Y * Width + X] != 0;
				if (!bCoveredByNeighbor)
				{
					RingLuma.Add(Value);
				}
			}
		}
	}

	if (AllLuma.Num() < 32 || RingLuma.Num() < 16)
	{
		return 0.0f;
	}

	double Sum = 0.0;
	for (const uint8 Value : AllLuma)
	{
		Sum += Value;
	}
	const float Mean = static_cast<float>(Sum / AllLuma.Num());
	if (Mean <= 1.0f)
	{
		return 0.0f;
	}

	// 墨/纸分界取「整体均值」和「最暗 10% 均值」的中点：同一区域内的相对关系，
	// 环境光整体变亮变暗时间点会一起移动，不会因为曝光变化误判。
	TArray<uint8> SortedLuma = AllLuma;
	SortedLuma.Sort();
	const int32 DarkCount = FMath::Max(1, SortedLuma.Num() / 10);
	double DarkSum = 0.0;
	for (int32 Index = 0; Index < DarkCount; ++Index)
	{
		DarkSum += SortedLuma[Index];
	}
	const float DarkMean = static_cast<float>(DarkSum / DarkCount);
	const float InkThreshold = 0.5f * (Mean + DarkMean);

	int32 InkCount = 0;
	for (const uint8 Value : RingLuma)
	{
		if (static_cast<float>(Value) < InkThreshold)
		{
			++InkCount;
		}
	}

	return static_cast<float>(InkCount) / static_cast<float>(RingLuma.Num());
}

// ======================================================================
// 输入
// ======================================================================

void ACalliCameraTestActor::BlockPawnLocomotionInput()
{
	if (!bBlockPawnLocomotionInput || bPawnInputBlocked)
	{
		return;
	}

	APlayerController* PC = UGameplayStatics::GetPlayerController(this, 0);
	APawn* Pawn = PC ? PC->GetPawn() : nullptr;
	if (!PC || !Pawn || !Pawn->InputComponent)
	{
		// 角色还没 possess 完，下一帧再试
		return;
	}

	// 增强输入的动作事件最终派发在角色的 InputComponent 上：把它从 PC 的输入栈里摘掉，
	// IA_Move（蓝图里 TeleportTo）就不会再触发。传统输入的轴/键状态仍然照常更新，
	// 所以下面那些 PC->IsInputKeyDown / GetInputAnalogKeyState 的直接读取不受影响。
	Pawn->DisableInput(PC);

	// 传统输入栈也一起关，双保险（对 Enhanced Input 无效，但对老轴映射有效）
	PC->SetIgnoreMoveInput(true);

	BlockedPawn = Pawn;
	bPawnInputBlocked = true;
	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 已阻断角色移动输入（%s）：左摇杆不再传送；虚拟空间不会再相对真实房间漂移"),
		*Pawn->GetName());
}

void ACalliCameraTestActor::RestorePawnInput()
{
	if (!bPawnInputBlocked)
	{
		return;
	}

	if (APawn* Pawn = BlockedPawn.Get())
	{
		if (APlayerController* PC = UGameplayStatics::GetPlayerController(this, 0))
		{
			Pawn->EnableInput(PC);
			PC->SetIgnoreMoveInput(false);
		}
	}
	BlockedPawn = nullptr;
	bPawnInputBlocked = false;
}

void ACalliCameraTestActor::BeginPointerShotAt(const FVector& TargetWorld, bool bGazeSession)
{
	// 同一个注视点不会重复触发（停留判定每次触发后都会清零），
	// 这里只防连续触发（蓝图或注视停留重复发起）
	if (bPointerSessionActive)
	{
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 已经在扫描中，忽略本次触发（已抓 %d 帧）"), PointerShotCount);
		return;
	}

	// 实时识别总开关关闭：任何入口都不发起识别
	if (!IsRealtimeRecognitionAllowed())
	{
		return;
	}

	// 目标点在这一刻冻结：之后头稍微动一下、重新解算，也仍然落在同一个字上。
	bGazeSessionActive = bGazeSession;
	bGazeAwaitingRearm = false;
	GazeDwellWorld = TargetWorld;
	GazeShotTargetWorld = TargetWorld;
	GazeDwellAccum = 0.0f;

	// 记下触发瞬间的视线：每解出一帧纸面都用当帧平面重新求交，
	// 避免「落点用旧平面、纸面图用新平面」把注视点搬到隔壁的字上
	PointerGazeRayOrigin = FVector::ZeroVector;
	PointerGazeRayDir = FVector::ZeroVector;
	bPointerGazeRayValid = GetGazeRay(PointerGazeRayOrigin, PointerGazeRayDir);
	// 记下触发时的头姿，用来判「头动了 → 取消」
	bGazeShotHeadValid = GetHeadPose(GazeShotHeadPos, GazeShotHeadRot);
	if (!bGazeShotHeadValid)
	{
		GazeShotHeadPos = FVector::ZeroVector;
		GazeShotHeadRot = FQuat::Identity;
	}
	GazeCancelGraceRemaining = GazeCancelGraceSeconds;
	PointerSessionElapsedSeconds = 0.0f;

	// 开始一轮新会话：清掉旧提示，按次计数，然后立刻抓第一帧
	PointerHintRemaining = 0.0f;
	bPointerSessionActive = true;
	PointerShotCount = 0;

	// 新会话 = 新目标字：多帧融合缓冲必须从零开始，不能把上一次注视的帧混进来
	if (ScanActor && IsValid(ScanActor))
	{
		ScanActor->ClearMrScanFrames();
	}

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 开始一轮扫描（目标世界 %s；不成功就一直重抓，每 %.1f 秒一帧；头一动就取消）"),
		*TargetWorld.ToCompactString(), PointerRetryIntervalSeconds);

	StartPointerCapture();
}

void ACalliCameraTestActor::StartPointerCapture()
{
	// 抓帧到求解要 1~3 秒：锁定发起时的目标点（触发瞬间冻结的纸上那一点）
	PointerShotWorldLocation = GazeDwellWorld;
	// 上一帧锁定的字块框作废：这一帧锁不到就必须重抓，不能拿旧框去生成
	bPointerLockedBoxValid = false;
	++PointerShotCount;
	ScanPhaseElapsedSeconds = 0.0f;

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 第 %d 帧：目标世界 %s"),
		PointerShotCount, *PointerShotWorldLocation.ToCompactString());


	// 相机必须已经在出图（BP 调过 StartCamera）才允许抓帧；C++ 不再自动启动相机
	if (!LeftPicoEye.bCapturing && !RightPicoEye.bCapturing)
	{
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 相机未出图（需先在蓝图调用 StartCamera），本次注视抓帧放弃"));
		FlashPointerHint(TEXT("相机未启动"), FLinearColor(1.0f, 0.25f, 0.2f), 2.5f);
		return;
	}

	RequestScan(FString::Printf(TEXT("注视第 %d 帧"), PointerShotCount));
	if (bBusy)
	{
		ScanPhase = ECalliScanPhase::Capturing;
	}
}

void ACalliCameraTestActor::EndPointerSession(const FString& Hint, const FLinearColor& HintColor)
{
	bPointerSessionActive = false;
	PendingGenerateIndices.Reset();
	// 注视会话结束：把停留计时清零，否则下一帧会立刻又触发一次
	bGazeSessionActive = false;
	GazeDwellAccum = 0.0f;
	bGazeShotHeadValid = false;
	PointerSessionElapsedSeconds = 0.0f;
	HideConfirmRing();
	ResetScanPhaseToIdle();

	// 会话结束：下一次注视是另一个字，融合缓冲不能跨会话保留
	if (ScanActor && IsValid(ScanActor))
	{
		ScanActor->ClearMrScanFrames();
	}

	FlashPointerHint(Hint, HintColor, 4.0f);
}

bool ACalliCameraTestActor::ProjectPointToRectified(const FCalliPaperSolution& Solution,
	const FVector& WorldPoint, FVector2D& OutPixel) const
{
	if (!Solution.bSuccess || Solution.RectifiedWidth <= 0 || Solution.RectifiedHeight <= 0
		|| Solution.MmPerPixel <= KINDA_SMALL_NUMBER)
	{
		return false;
	}

	const float CmPerPixel = Solution.MmPerPixel * 0.1f;
	const FVector Local = Solution.PaperWorld.InverseTransformPosition(WorldPoint);

	// 纸面局部 +Y = 重采样图的右方向，+Z = 图的上方向；图中心就是 PaperWorld 原点。
	// 世界点悬在纸面上方时，沿法线（局部 X）的偏差在这里被丢掉，等于把它垂直压到纸上。
	OutPixel.X = Solution.RectifiedWidth * 0.5f + Local.Y / CmPerPixel;
	OutPixel.Y = Solution.RectifiedHeight * 0.5f - Local.Z / CmPerPixel;
	return true;
}

FVector ACalliCameraTestActor::RectifiedPixelToWorld(const FCalliPaperSolution& Solution,
	const FVector2D& Pixel) const
{
	if (!Solution.bSuccess || Solution.MmPerPixel <= KINDA_SMALL_NUMBER)
	{
		return Solution.PaperWorld.GetLocation();
	}

	// ProjectPointToRectified 的逆：u = W/2 + Y/cm、v = H/2 - Z/cm
	const float CmPerPixel = Solution.MmPerPixel * 0.1f;
	const FVector Local(
		0.0f,
		(Pixel.X - Solution.RectifiedWidth * 0.5f) * CmPerPixel,
		(Solution.RectifiedHeight * 0.5f - Pixel.Y) * CmPerPixel);
	return Solution.PaperWorld.TransformPosition(Local);
}


void ACalliCameraTestActor::LabelInkComponents(const TArray<uint8>& Ink, int32 Width, int32 Height,
	TArray<int32>& OutLabels, TArray<FCalliGlyphBox>& OutBoxes, TArray<int32>& OutCounts) const
{
	OutLabels.SetNumZeroed(Width * Height);
	OutBoxes.Reset();
	OutCounts.Reset();
	// 下标 0 是背景占位，墨块从 1 开始
	OutBoxes.Add(FCalliGlyphBox());
	OutCounts.Add(0);

	TArray<int32> Stack;
	Stack.Reserve(4096);
	for (int32 SeedY = 0; SeedY < Height; ++SeedY)
	{
		for (int32 SeedX = 0; SeedX < Width; ++SeedX)
		{
			const int32 SeedIndex = SeedY * Width + SeedX;
			if (Ink[SeedIndex] == 0 || OutLabels[SeedIndex] != 0)
			{
				continue;
			}

			const int32 Label = OutBoxes.Num();
			FCalliGlyphBox Box;
			Box.X0 = SeedX;
			Box.Y0 = SeedY;
			Box.X1 = SeedX + 1;
			Box.Y1 = SeedY + 1;

			int32 Count = 0;
			Stack.Reset();
			Stack.Add(SeedIndex);
			OutLabels[SeedIndex] = Label;

			while (Stack.Num() > 0)
			{
				const int32 Index = Stack.Pop();
				const int32 X = Index % Width;
				const int32 Y = Index / Width;
				++Count;
				Box.X0 = FMath::Min(Box.X0, X);
				Box.Y0 = FMath::Min(Box.Y0, Y);
				Box.X1 = FMath::Max(Box.X1, X + 1);
				Box.Y1 = FMath::Max(Box.Y1, Y + 1);

				for (int32 DY = -1; DY <= 1; ++DY)
				{
					const int32 NY = Y + DY;
					if (NY < 0 || NY >= Height)
					{
						continue;
					}
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						const int32 NX = X + DX;
						if (NX < 0 || NX >= Width)
						{
							continue;
						}
						const int32 Neighbor = NY * Width + NX;
						if (Ink[Neighbor] != 0 && OutLabels[Neighbor] == 0)
						{
							OutLabels[Neighbor] = Label;
							Stack.Add(Neighbor);
						}
					}
				}
			}

			OutBoxes.Add(Box);
			OutCounts.Add(Count);
		}
	}
}

bool ACalliCameraTestActor::GrowGlyphBoxFromSeed(const TArray<FCalliGlyphBox>& ComponentBoxes,
	const TArray<int32>& ComponentCounts, int32 SeedLabel, int32 Width, int32 Height,
	float CmPerPx, float MoatFactor, FCalliGlyphBox& OutBox, FString& OutReason,
	int32* OutLocalScalePx) const
{
	if (!ComponentBoxes.IsValidIndex(SeedLabel) || ComponentCounts.Num() != ComponentBoxes.Num())
	{
		OutReason = TEXT("视线下没有墨迹，请看向字迹");
		return false;
	}

	// ---- 自适应尺度：先估「这个字大概多大」 ----
	// 种子只是一个墨块（可能是一根笔画），不能拿它当字号。
	// 取种子中心附近最近的 8 个墨块，用它们长边的中位数当局部尺度：
	//   大字（湘/延，笔画 100~200px）→ 尺度大，空隙放宽到 ~30%，能把偏旁并回来；
	//   小字（云南省，笔画 20~30px）→ 尺度小，不会把旁边的小字串进来。
	// 空隙阈值 ≈ 局部尺度 × 0.30；字内笔画间距一般 <15% 字高，字与字间距一般 >30%。
	constexpr float LocalScaleRadiusRatio = 0.40f;
	constexpr float MaxPageLongRatio = 0.85f;      // 单字最多占纸图短边 85%（20cm 纸上放得下 15cm 大字）
	constexpr float MaxComponentLongRatio = 2.5f;  // 单个墨块最多是局部尺度的 2.5 倍（允许整字连笔的大块）
	constexpr int32 LocalScaleSampleCount = 8;
	constexpr int32 MaxMergedComponents = 24;
	constexpr int32 MaxGrowSteps = 6;
	constexpr int32 MinComponentPixels = 8;   // 小于这个的斑点当噪声（像素下限，不是厘米）

	const FCalliGlyphBox& SeedBox = ComponentBoxes[SeedLabel];
	const int32 SeedLongPx = FMath::Max(SeedBox.Width(), SeedBox.Height());
	const int32 SeedCx = (SeedBox.X0 + SeedBox.X1) / 2;
	const int32 SeedCy = (SeedBox.Y0 + SeedBox.Y1) / 2;
	const int32 ShortSidePx = FMath::Max(1, FMath::Min(Width, Height));
	const int32 LocalRadiusPx = FMath::RoundToInt(LocalScaleRadiusRatio * ShortSidePx);

	TArray<TPair<int32, int32>> NearestBlocks; // <中心距离平方, 长边>
	NearestBlocks.Reserve(ComponentBoxes.Num());
	for (int32 I = 1; I < ComponentBoxes.Num(); ++I)
	{
		if (ComponentCounts[I] < MinComponentPixels)
		{
			continue;
		}
		const FCalliGlyphBox& C = ComponentBoxes[I];
		const int32 CX = (C.X0 + C.X1) / 2;
		const int32 CY = (C.Y0 + C.Y1) / 2;
		const int32 DX = CX - SeedCx;
		const int32 DY = CY - SeedCy;
		const int32 Dist2 = DX * DX + DY * DY;
		if (Dist2 > LocalRadiusPx * LocalRadiusPx)
		{
			continue;
		}
		NearestBlocks.Emplace(Dist2, FMath::Max(C.Width(), C.Height()));
	}
	NearestBlocks.Sort([](const TPair<int32, int32>& A, const TPair<int32, int32>& B)
	{
		return A.Key < B.Key;
	});

	TArray<int32> LocalLongs;
	const int32 LocalTake = FMath::Min(LocalScaleSampleCount, NearestBlocks.Num());
	for (int32 I = 0; I < LocalTake; ++I)
	{
		LocalLongs.Add(NearestBlocks[I].Value);
	}
	LocalLongs.Sort();
	const int32 LocalScalePx = LocalLongs.Num() >= 3
		? LocalLongs[LocalLongs.Num() / 2]
		: FMath::Max(SeedLongPx, 12);

	int32 MoatPx = FMath::Clamp(
		FMath::RoundToInt(FMath::Clamp(MoatFactor, 0.05f, 0.80f) * LocalScalePx), 3,
		FMath::Max(3, FMath::RoundToInt(0.12f * ShortSidePx)));
	// 绝对上限（厘米）：再大的缝就一定是跨字了，不让它跟着局部尺度无限放大
	const int32 MoatCapPx = FMath::RoundToInt(
		FMath::Max(0.5f, GazeMaxMergeGapCm) / FMath::Max(0.01f, CmPerPx));
	MoatPx = FMath::Min(MoatPx, FMath::Max(3, MoatCapPx));
	if (OutLocalScalePx)
	{
		*OutLocalScalePx = LocalScalePx;
	}

	// 上限只做兜底：
	// 1) 需求上限 GazeGlyphMaxSizeCm（默认 15cm）；
	// 2) 不超过纸图短边 85%；
	// 3) 至少放得下种子，且不小于局部尺度的 1.6 倍。
	const int32 MaxByCmPx = FMath::RoundToInt(
		FMath::Max(1.0f, GazeGlyphMaxSizeCm) / FMath::Max(0.01f, CmPerPx));
	const int32 MaxMergedLongPx = FMath::Max(
		FMath::Max(SeedLongPx + 2, FMath::RoundToInt(1.6f * LocalScalePx)),
		FMath::Min(MaxByCmPx, FMath::RoundToInt(MaxPageLongRatio * ShortSidePx)));
	const int32 MaxCompLongPx = FMath::Min(MaxMergedLongPx,
		FMath::Max(FMath::RoundToInt(MaxComponentLongRatio * LocalScalePx),
			FMath::RoundToInt(0.08f * ShortSidePx)));

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 自适应并块尺度：局部尺度 %d px × %.2f → 空隙阈值 %d px，单块上限 %d px，总框上限 %d px"),
		LocalScalePx, MoatFactor, MoatPx, MaxCompLongPx, MaxMergedLongPx);

	TArray<uint8> Merged;
	Merged.SetNumZeroed(ComponentBoxes.Num());
	Merged[SeedLabel] = 1;
	int32 MergedCount = 1;
	int32 CappedCount = 0;

	FCalliGlyphBox Box = ComponentBoxes[SeedLabel];

	// 两个外接框之间的空隙（切比雪夫距离，0 = 有重叠）
	auto BoxGap = [](const FCalliGlyphBox& A, const FCalliGlyphBox& B) -> int32
	{
		const int32 DX = FMath::Max(0, FMath::Max(A.X0 - B.X1, B.X0 - A.X1));
		const int32 DY = FMath::Max(0, FMath::Max(A.Y0 - B.Y1, B.Y0 - A.Y1));
		return FMath::Max(DX, DY);
	};

	for (int32 Step = 0; Step < MaxGrowSteps; ++Step)
	{
		int32 MergedThisStep = 0;

		bool bMergedSomething = true;
		while (bMergedSomething)
		{
			bMergedSomething = false;
			for (int32 I = 1; I < ComponentBoxes.Num(); ++I)
			{
				if (Merged[I] != 0 || ComponentCounts[I] < MinComponentPixels)
				{
					continue;
				}

				const FCalliGlyphBox& Comp = ComponentBoxes[I];
				const int32 CompLong = FMath::Max(Comp.Width(), Comp.Height());
				// 比种子大太多的墨块多半是另一片字/整列，不并
				if (CompLong > MaxCompLongPx)
				{
					continue;
				}

				// 只并「种子周围这一圈」：距离按**种子**算，绝不按当前框算。
				// 旧版用当前框算，框一大就把邻居的邻居也吸进来——日志里一次并 158 块、
				// 框从 37×87 涨到 376×561（10 倍），就是这么来的。
				const int32 SeedGap = BoxGap(SeedBox, Comp);
				if (SeedGap > MoatPx)
				{
					continue;
				}

				// 与当前框之间的缝也要小（框重叠时 Gap=0，直接允许）
				const int32 Gap = BoxGap(Box, Comp);
				if (Gap > MoatPx)
				{
					continue;
				}

				// 合并后的尺寸上限（兜底，防止极端两笔连成一片）
				FCalliGlyphBox Union = Box;
				Union.X0 = FMath::Min(Box.X0, Comp.X0);
				Union.Y0 = FMath::Min(Box.Y0, Comp.Y0);
				Union.X1 = FMath::Max(Box.X1, Comp.X1);
				Union.Y1 = FMath::Max(Box.Y1, Comp.Y1);
				if (Union.Width() > MaxMergedLongPx || Union.Height() > MaxMergedLongPx
					|| MergedCount >= MaxMergedComponents)
				{
					++CappedCount;
					continue;
				}

				Box = Union;
				Merged[I] = 1;
				++MergedCount;
				++MergedThisStep;
				bMergedSomething = true;
			}
		}

		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 比例并块：第 %d 步并入 %d 块（空隙阈值 %d px），当前框 %d×%d px"),
			Step, MergedThisStep, MoatPx, Box.Width(), Box.Height());

		if (MergedThisStep == 0)
		{
			break;
		}

		// 失控保护：几乎整页墨都被并进来，说明这不是一个字（或纸面/阴影被当成墨）。
		// 这里不再直接判失败，而是把「涨过大」的框交给 FindGazeGlyphBox 用投影切回一个字
		// （大字/密集手写时字距 < 字高的 15%，并块天然会跨字，只能靠切分收回来）。
		if (Box.Width() >= FMath::RoundToInt(0.9f * Width)
			&& Box.Height() >= FMath::RoundToInt(0.9f * Height))
		{
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 比例并块失控：框 %d×%d px 几乎铺满纸图 %d×%d px，改用投影切分"),
				Box.Width(), Box.Height(), Width, Height);
			break;
		}
	}

	if (CappedCount > 0)
	{
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 比例并块：%d 块因超出上限被拒（种子 %d px，上限 %d px，已并 %d 块），框 %d×%d px"),
			CappedCount, SeedLongPx, MaxMergedLongPx, MergedCount, Box.Width(), Box.Height());
	}

	if (Box.Width() < 3 || Box.Height() < 3)
	{
		OutReason = TEXT("视线下没有字迹，请看向字迹");
		return false;
	}

	OutBox = Box;
	return true;
}

bool ACalliCameraTestActor::SplitOversizeBoxByProjection(const TArray<uint8>& Ink,
	int32 ImageW, int32 ImageH, int32 GazeX, int32 GazeY, int32 SeedLongPx,
	const FCalliGlyphBox& MergedBox, FCalliGlyphBox& OutBox) const
{
	if (SeedLongPx < 6 || MergedBox.Width() < 8 || MergedBox.Height() < 8
		|| Ink.Num() < ImageW * ImageH)
	{
		return false;
	}

	// 合并框内的列/行墨量投影：字与字之间是「空白带」，带中心的间距就是本帧的字距。
	TArray<int32> ColProfile;
	ColProfile.SetNumZeroed(MergedBox.Width());
	TArray<int32> RowProfile;
	RowProfile.SetNumZeroed(MergedBox.Height());
	for (int32 Y = MergedBox.Y0; Y < MergedBox.Y1; ++Y)
	{
		const uint8* Row = Ink.GetData() + Y * ImageW;
		int32 RowCount = 0;
		for (int32 X = MergedBox.X0; X < MergedBox.X1; ++X)
		{
			if (Row[X] != 0)
			{
				++ColProfile[X - MergedBox.X0];
				++RowCount;
			}
		}
		RowProfile[Y - MergedBox.Y0] = RowCount;
	}

	// 空白带 = 连续若干列/行墨量都不超过峰值的 8%；取「带中心」相邻间距的中位数当字距。
	// 只在带宽足够时才算一档（否则笔画之间的小空档会被当成字距）。
	auto MedianPitch = [](const TArray<int32>& Profile) -> int32
	{
		int32 MaxCount = 0;
		for (const int32 Value : Profile)
		{
			MaxCount = FMath::Max(MaxCount, Value);
		}
		if (MaxCount <= 0)
		{
			return 0;
		}

		const int32 BlankLimit = FMath::Max(1, FMath::RoundToInt(0.08f * MaxCount));
		const int32 MinBandWidth = FMath::Max(2, Profile.Num() / 120);
		TArray<int32> Centers;
		int32 RunStart = INDEX_NONE;
		for (int32 I = 0; I <= Profile.Num(); ++I)
		{
			const bool bBlank = (I < Profile.Num()) && (Profile[I] <= BlankLimit);
			if (bBlank)
			{
				if (RunStart == INDEX_NONE)
				{
					RunStart = I;
				}
			}
			else if (RunStart != INDEX_NONE)
			{
				if (I - RunStart >= MinBandWidth)
				{
					Centers.Add((RunStart + I - 1) / 2);
				}
				RunStart = INDEX_NONE;
			}
		}
		if (Centers.Num() < 3)
		{
			return 0;
		}

		TArray<int32> Gaps;
		Gaps.Reserve(Centers.Num() - 1);
		for (int32 I = 1; I < Centers.Num(); ++I)
		{
			Gaps.Add(Centers[I] - Centers[I - 1]);
		}
		Algo::Sort(Gaps);
		return Gaps[Gaps.Num() / 2];
	};

	const int32 PitchW = MedianPitch(ColProfile);
	const int32 PitchH = MedianPitch(RowProfile);

	// 一格的大小：优先用投影测出的字距（随字号自适应）；测不出来（连笔/不规则）时退回
	// 「种子块长边 ×1.4」——种子块就是注视点脚下这一坨墨，仍然是本帧相对量，不含固定厘米。
	int32 CellW = FMath::Max(PitchW, FMath::RoundToInt(1.4f * SeedLongPx));
	int32 CellH = FMath::Max(PitchH, FMath::RoundToInt(1.4f * SeedLongPx));
	CellW = FMath::Clamp(CellW, 12, MergedBox.Width());
	CellH = FMath::Clamp(CellH, 12, MergedBox.Height());

	const int32 RelGazeX = GazeX - MergedBox.X0;
	const int32 RelGazeY = GazeY - MergedBox.Y0;
	if (RelGazeX <= 0 || RelGazeX >= MergedBox.Width() - 1
		|| RelGazeY <= 0 || RelGazeY >= MergedBox.Height() - 1)
	{
		return false;
	}

	// 在名义边界附近找墨最少的一条线（＝字间空白），并加「离名义边界越远越不可信」的惩罚，
	// 避免钻到字内部笔画之间的窄空档里。
	auto SnapEdge = [](const TArray<int32>& Profile, int32 Nominal, int32 Radius) -> int32
	{
		const int32 From = FMath::Clamp(Nominal - Radius, 0, Profile.Num() - 1);
		const int32 To = FMath::Clamp(Nominal + Radius, 0, Profile.Num() - 1);
		int32 BestIdx = FMath::Clamp(Nominal, 0, Profile.Num() - 1);
		int32 BestScore = MAX_int32;
		for (int32 I = From; I <= To; ++I)
		{
			const int32 Score = Profile[I] + FMath::Abs(I - Nominal) / 2;
			if (Score < BestScore)
			{
				BestScore = Score;
				BestIdx = I;
			}
		}
		return BestIdx;
	};

	const int32 SearchX = FMath::Max(2, CellW / 4);
	const int32 SearchY = FMath::Max(2, CellH / 4);
	const int32 CutX0 = SnapEdge(ColProfile, FMath::Clamp(RelGazeX - CellW / 2, 1, MergedBox.Width() - 2), SearchX);
	const int32 CutX1 = SnapEdge(ColProfile, FMath::Clamp(RelGazeX + CellW / 2, 1, MergedBox.Width() - 1), SearchX);
	const int32 CutY0 = SnapEdge(RowProfile, FMath::Clamp(RelGazeY - CellH / 2, 1, MergedBox.Height() - 2), SearchY);
	const int32 CutY1 = SnapEdge(RowProfile, FMath::Clamp(RelGazeY + CellH / 2, 1, MergedBox.Height() - 1), SearchY);

	if (CutX1 - CutX0 < 12 || CutY1 - CutY0 < 12)
	{
		return false;
	}
	if (RelGazeX <= CutX0 || RelGazeX >= CutX1 || RelGazeY <= CutY0 || RelGazeY >= CutY1)
	{
		return false;
	}

	OutBox.X0 = FMath::Clamp(MergedBox.X0 + CutX0, 0, ImageW);
	OutBox.X1 = FMath::Clamp(MergedBox.X0 + CutX1, 0, ImageW);
	OutBox.Y0 = FMath::Clamp(MergedBox.Y0 + CutY0, 0, ImageH);
	OutBox.Y1 = FMath::Clamp(MergedBox.Y0 + CutY1, 0, ImageH);

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 投影切分：合并框 %d×%d px（种子 %d px）→ 字距 %d×%d px，格 %d×%d px，切出 (%d,%d)-(%d,%d)"),
		MergedBox.Width(), MergedBox.Height(), SeedLongPx, PitchW, PitchH, CellW, CellH,
		OutBox.X0, OutBox.Y0, OutBox.X1, OutBox.Y1);

	return OutBox.Width() > 0 && OutBox.Height() > 0;
}

bool ACalliCameraTestActor::GrowGlyphBoxFromSeedLegacy(
	const TArray<FCalliGlyphBox>& ComponentBoxes, const TArray<int32>& ComponentCounts,
	int32 SeedLabel, int32 Width, int32 Height,
	FCalliGlyphBox& OutBox, FString& OutReason) const
{
	if (!ComponentBoxes.IsValidIndex(SeedLabel) || ComponentCounts.Num() != ComponentBoxes.Num())
	{
		OutReason = TEXT("视线下没有墨迹，请看向字迹");
		return false;
	}

	// Stable_20261115_1852 的原始规则（可在蓝图里调）
	const float MoatWidthRatio = FMath::Clamp(GazeLegacyMoatWidthRatio, 0.03f, 0.60f);
	const float MoatMergeRatio = FMath::Clamp(GazeLegacyMoatMergeRatio, 0.05f, 1.0f);
	const int32 MaxGrowSteps = FMath::Clamp(GazeLegacyMaxGrowSteps, 1, 32);
	const int32 MinComponentPixels = FMath::Clamp(GazeLegacyMinComponentPixels, 1, 200);
	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 旧版识别参数：空隙 %.2f×框 / %.2f×块，最多 %d 步，最小块 %d px"),
		MoatWidthRatio, MoatMergeRatio, MaxGrowSteps, MinComponentPixels);

	TArray<uint8> Merged;
	Merged.SetNumZeroed(ComponentBoxes.Num());
	Merged[SeedLabel] = 1;

	FCalliGlyphBox Box = ComponentBoxes[SeedLabel];

	// 两个外接框之间的空隙（切比雪夫距离，0 = 有重叠）
	auto BoxGap = [](const FCalliGlyphBox& A, const FCalliGlyphBox& B) -> int32
	{
		const int32 DX = FMath::Max(0, FMath::Max(A.X0 - B.X1, B.X0 - A.X1));
		const int32 DY = FMath::Max(0, FMath::Max(A.Y0 - B.Y1, B.Y0 - A.Y1));
		return FMath::Max(DX, DY);
	};

	for (int32 Step = 0; Step < MaxGrowSteps; ++Step)
	{
		const int32 LongPx = FMath::Max(Box.Width(), Box.Height());
		const int32 MoatPx = FMath::Max(3, FMath::RoundToInt(MoatWidthRatio * LongPx));
		int32 MergedThisStep = 0;

		bool bMergedSomething = true;
		while (bMergedSomething)
		{
			bMergedSomething = false;
			for (int32 I = 1; I < ComponentBoxes.Num(); ++I)
			{
				if (Merged[I] != 0 || ComponentCounts[I] < MinComponentPixels)
				{
					continue;
				}

				const FCalliGlyphBox& Comp = ComponentBoxes[I];
				const int32 Gap = BoxGap(Box, Comp);
				const int32 CompLong = FMath::Max(Comp.Width(), Comp.Height());
				// 贴在一起（框重叠）→ 同一笔/同一偏旁；有缝时要求「缝相对这个墨块自己也很小」
				const bool bTouching = (Gap == 0);
				const bool bSameGlyphGap = (Gap <= MoatPx)
					&& (Gap <= FMath::RoundToInt(MoatMergeRatio * CompLong));
				if (!bTouching && !bSameGlyphGap)
				{
					continue;
				}

				Box.X0 = FMath::Min(Box.X0, Comp.X0);
				Box.Y0 = FMath::Min(Box.Y0, Comp.Y0);
				Box.X1 = FMath::Max(Box.X1, Comp.X1);
				Box.Y1 = FMath::Max(Box.Y1, Comp.Y1);
				Merged[I] = 1;
				++MergedThisStep;
				bMergedSomething = true;
			}
		}

		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 旧版并块：第 %d 步并入 %d 块（空隙阈值 %d px），当前框 %d×%d px"),
			Step, MergedThisStep, MoatPx, Box.Width(), Box.Height());

		if (MergedThisStep == 0)
		{
			break;
		}

		// 失控保护：几乎整页墨都被并进来，说明这不是一个字（或纸面/阴影被当成墨）
		if (Box.Width() >= FMath::RoundToInt(0.9f * Width)
			&& Box.Height() >= FMath::RoundToInt(0.9f * Height))
		{
			OutReason = TEXT("墨太多，请退后一点只看一个字");
			return false;
		}
	}

	if (Box.Width() < 3 || Box.Height() < 3)
	{
		OutReason = TEXT("视线下没有字迹，请看向字迹");
		return false;
	}

	OutBox = Box;
	return true;
}

float ACalliCameraTestActor::EstimateRegularRowPitch(const TArray<uint8>& Ink, int32 Width, int32 Height,
	const FCalliGlyphBox& Box) const
{
	const int32 X0 = FMath::Clamp(Box.X0, 0, Width);
	const int32 X1 = FMath::Clamp(Box.X1, 0, Width);
	if (X1 - X0 < 3)
	{
		return 0.0f;
	}

	// 框内行投影
	TArray<int32> Profile;
	Profile.SetNumZeroed(Height);
	for (int32 Y = 0; Y < Height; ++Y)
	{
		const uint8* Row = Ink.GetData() + Y * Width;
		int32 Count = 0;
		for (int32 X = X0; X < X1; ++X)
		{
			Count += Row[X] != 0 ? 1 : 0;
		}
		Profile[Y] = Count;
	}

	const int32 Threshold = FMath::Max(2, (X1 - X0) / 30);
	TArray<int32> RunStarts;
	TArray<int32> RunEnds;
	int32 Start = INDEX_NONE;
	for (int32 Y = 0; Y < Height; ++Y)
	{
		const bool bOn = Profile[Y] > Threshold;
		if (bOn && Start == INDEX_NONE)
		{
			Start = Y;
		}
		else if (!bOn && Start != INDEX_NONE)
		{
			RunStarts.Add(Start);
			RunEnds.Add(Y - 1);
			Start = INDEX_NONE;
		}
	}
	if (Start != INDEX_NONE)
	{
		RunStarts.Add(Start);
		RunEnds.Add(Height - 1);
	}

	// 1~2px 的抗锯齿断口算同一行
	for (int32 I = 1; I < RunStarts.Num();)
	{
		if (RunStarts[I] - RunEnds[I - 1] - 1 <= 2)
		{
			RunEnds[I - 1] = RunEnds[I];
			RunStarts.RemoveAt(I);
			RunEnds.RemoveAt(I);
		}
		else
		{
			++I;
		}
	}

	if (RunStarts.Num() < 5)
	{
		return 0.0f;
	}

	// 只看框中心附近的 5~7 行：同一页可能有大小不同的字，全局中位数会失真
	int32 CenterRun = 0;
	int32 BestDist = MAX_int32;
	const float CenterY = Box.CenterY();
	for (int32 I = 0; I < RunStarts.Num(); ++I)
	{
		int32 Dist = 0;
		if (CenterY < static_cast<float>(RunStarts[I]))
		{
			Dist = FMath::RoundToInt(static_cast<float>(RunStarts[I]) - CenterY);
		}
		else if (CenterY > static_cast<float>(RunEnds[I]))
		{
			Dist = FMath::RoundToInt(CenterY - static_cast<float>(RunEnds[I]));
		}
		if (Dist < BestDist)
		{
			BestDist = Dist;
			CenterRun = I;
		}
	}
	const int32 First = FMath::Max(0, CenterRun - 3);
	const int32 Last = FMath::Min(RunStarts.Num() - 1, CenterRun + 3);
	const int32 Count = Last - First + 1;
	if (Count < 5)
	{
		return 0.0f;
	}

	TArray<float> Heights;
	TArray<float> Gaps;
	TArray<float> Centers;
	Heights.Reserve(Count);
	Centers.Reserve(Count);
	Gaps.Reserve(Count);
	for (int32 I = First; I <= Last; ++I)
	{
		Heights.Add(static_cast<float>(RunEnds[I] - RunStarts[I] + 1));
		Centers.Add(0.5f * static_cast<float>(RunStarts[I] + RunEnds[I]));
		if (I > First)
		{
			Gaps.Add(static_cast<float>(RunStarts[I] - RunEnds[I - 1] - 1));
		}
	}

	auto MeanAndCv = [](const TArray<float>& Values, float& OutCv) -> float
	{
		OutCv = 0.0f;
		if (Values.Num() == 0)
		{
			return 0.0f;
		}
		float Sum = 0.0f;
		for (const float V : Values)
		{
			Sum += V;
		}
		const float Mean = Sum / static_cast<float>(Values.Num());
		float VarSum = 0.0f;
		for (const float V : Values)
		{
			VarSum += (V - Mean) * (V - Mean);
		}
		const float Std = FMath::Sqrt(VarSum / static_cast<float>(Values.Num()));
		OutCv = Mean > KINDA_SMALL_NUMBER ? Std / Mean : 0.0f;
		return Mean;
	};

	float HeightCv = 0.0f;
	float GapCv = 0.0f;
	MeanAndCv(Heights, HeightCv);
	MeanAndCv(Gaps, GapCv);

	// 不整齐（整块手写大字、连笔、大小混排）就不用节距约束
	if (HeightCv > 0.35f || GapCv > 0.7f)
	{
		return 0.0f;
	}

	TArray<float> Pitches;
	Pitches.Reserve(Centers.Num() - 1);
	for (int32 I = 1; I < Centers.Num(); ++I)
	{
		Pitches.Add(Centers[I] - Centers[I - 1]);
	}
	Pitches.Sort();
	const float Pitch = Pitches.Num() > 0 ? Pitches[Pitches.Num() / 2] : 0.0f;

	// 像素下限：小于 16px 的"字"在相机分辨率下本来就不该识别
	if (Pitch < 16.0f)
	{
		return 0.0f;
	}
	return Pitch;
}

bool ACalliCameraTestActor::FindGazeGlyphBox(const FCalliPaperSolution& Solution,
	const FVector2D& TargetPixel, FCalliGlyphBox& OutBox, FString& OutReason) const
{
	OutReason.Reset();
	if (!Solution.bSuccess || Solution.RectifiedWidth <= 0 || Solution.RectifiedHeight <= 0
		|| Solution.RectifiedPixels.Num() < Solution.RectifiedWidth * Solution.RectifiedHeight
		|| Solution.MmPerPixel <= KINDA_SMALL_NUMBER)
	{
		OutReason = TEXT("纸面图像不清晰，请保持不动");
		return false;
	}

	const int32 ImageW = Solution.RectifiedWidth;
	const int32 ImageH = Solution.RectifiedHeight;
	const float CmPerPx = FMath::Max(0.01f, Solution.MmPerPixel * 0.1f);
	const int32 Total = ImageW * ImageH;

	// ---- 1) Sauvola 局部阈值 → 墨迹掩膜 ----
	// 阈值只看「本像素 vs 邻域」，纸面明暗不均也成立；彩色像素（红线/印章）不算墨。
	const int32 SauvolaRadius = FMath::Clamp(
		FMath::RoundToInt(FMath::Clamp(GazeSauvolaRadiusCm, 0.3f, 3.0f) / CmPerPx), 6, 120);
	const float SauvolaK = FMath::Clamp(GazeSauvolaK, 0.05f, 0.5f);

	TArray<uint8> Gray;
	Gray.SetNumUninitialized(Total);
	TArray<uint8> Ink;
	Ink.SetNumZeroed(Total);

	const int32 SatStride = ImageW + 1;
	TArray<double> SatSum;
	TArray<double> SatSumSq;
	SatSum.SetNumZeroed(SatStride * (ImageH + 1));
	SatSumSq.SetNumZeroed(SatStride * (ImageH + 1));
	for (int32 Y = 0; Y < ImageH; ++Y)
	{
		double RowSum = 0.0;
		double RowSumSq = 0.0;
		for (int32 X = 0; X < ImageW; ++X)
		{
			const FColor& C = Solution.RectifiedPixels[Y * ImageW + X];
			const uint8 G = static_cast<uint8>(
				FMath::Clamp((30 * C.R + 59 * C.G + 11 * C.B) / 100, 0, 255));
			Gray[Y * ImageW + X] = G;
			RowSum += G;
			RowSumSq += static_cast<double>(G) * G;
			SatSum[(Y + 1) * SatStride + X + 1] = SatSum[Y * SatStride + X + 1] + RowSum;
			SatSumSq[(Y + 1) * SatStride + X + 1] = SatSumSq[Y * SatStride + X + 1] + RowSumSq;
		}
	}

	for (int32 Y = 0; Y < ImageH; ++Y)
	{
		const int32 RY0 = FMath::Max(0, Y - SauvolaRadius);
		const int32 RY1 = FMath::Min(ImageH, Y + SauvolaRadius + 1);
		for (int32 X = 0; X < ImageW; ++X)
		{
			const int32 RX0 = FMath::Max(0, X - SauvolaRadius);
			const int32 RX1 = FMath::Min(ImageW, X + SauvolaRadius + 1);
			const double Count = static_cast<double>((RX1 - RX0) * (RY1 - RY0));
			const double SumV = SatSum[RY1 * SatStride + RX1] - SatSum[RY0 * SatStride + RX1]
				- SatSum[RY1 * SatStride + RX0] + SatSum[RY0 * SatStride + RX0];
			const double SumSqV = SatSumSq[RY1 * SatStride + RX1] - SatSumSq[RY0 * SatStride + RX1]
				- SatSumSq[RY1 * SatStride + RX0] + SatSumSq[RY0 * SatStride + RX0];
			const double Mean = SumV / Count;
			const double Std = FMath::Sqrt(FMath::Max(0.0, SumSqV / Count - Mean * Mean));
			const double Threshold = Mean * (1.0 + SauvolaK * (Std / 128.0 - 1.0));

			const int32 P = Y * ImageW + X;
			const FColor& C = Solution.RectifiedPixels[P];
			Ink[P] = (!IsColoredPixel(C) && static_cast<double>(Gray[P]) < Threshold) ? 1 : 0;
		}
	}

	// ---- 2) 去掉画面最外一圈（纸外桌面/阴影）----
	// GazeBorderRatio（默认 3% 纸短边），不写死厘米：纸大就多切一点，纸小就少切一点。
	const float PaperShortCm = static_cast<float>(FMath::Min(ImageW, ImageH)) * CmPerPx;
	const int32 BorderPx = FMath::Max(2, FMath::RoundToInt(
		FMath::Clamp(GazeBorderRatio, 0.0f, 0.10f) * PaperShortCm / CmPerPx));
	for (int32 Y = 0; Y < ImageH; ++Y)
	{
		for (int32 X = 0; X < ImageW; ++X)
		{
			if (X < BorderPx || Y < BorderPx || X >= ImageW - BorderPx || Y >= ImageH - BorderPx)
			{
				Ink[Y * ImageW + X] = 0;
			}
		}
	}

	// ---- 3) 只认注视点脚下这一个墨块 ----
	// 旧版是「全图找离注视点最近的墨」：注视点稍微落在字外的空白/笔画空档里，
	// 最近的墨往往是隔了一个字距的邻字，拒绝阈值又松（0.5×长边），于是「看着『我』锁到『好』」。
	// 现在只做两件事：注视点在墨上 → 就是这一块；不在墨上 → 只在准星半径内找，
	// 半径外的墨一律不认（宁可失败重抓，也不吸附到别的字）。
	const int32 GazeX = FMath::Clamp(FMath::RoundToInt(static_cast<float>(TargetPixel.X)), 0, ImageW - 1);
	const int32 GazeY = FMath::Clamp(FMath::RoundToInt(static_cast<float>(TargetPixel.Y)), 0, ImageH - 1);

	TArray<int32> Labels;
	TArray<FCalliGlyphBox> ComponentBoxes;
	TArray<int32> ComponentCounts;
	LabelInkComponents(Ink, ImageW, ImageH, Labels, ComponentBoxes, ComponentCounts);

	// ---- 3.4) 去掉「细长贯穿」的墨块（纸边阴影 / 格线 / 装订线）----
	// 真机实测：注视落在纸边阴影上时，阴影是一个 27×464 px 的长条，比字高 5 倍，
	// 被当成种子后长成 0.9×19.3 cm 的整列，最后只能报 Too much ink。
	// 单个汉字在一个方向最多 ~5cm（≈120px），所以「长度超过画面长边 35% 且长宽比 >6」
	// 一定是线/阴影，不可能是字；整块抹掉再重新连通，种子就只会落在真正的字上。
	{
		TArray<uint8> RemoveLabel;
		RemoveLabel.SetNumZeroed(ComponentBoxes.Num());
		bool bRemovedAny = false;
		const int32 ImageLongPx = FMath::Max(ImageW, ImageH);
		for (int32 Label = 1; Label < ComponentBoxes.Num(); ++Label)
		{
			const FCalliGlyphBox& CB = ComponentBoxes[Label];
			const int32 LongSide = FMath::Max(CB.Width(), CB.Height());
			const int32 ShortSide = FMath::Max(1, FMath::Min(CB.Width(), CB.Height()));
			// 只删「几乎贯穿整幅纸 + 极细长」的块（纸边阴影/印刷边框）。
			// 10cm 字符的长竖/长横在 19cm 纸图上只有 ~52% 长、宽高比 ~12，
			// 必须留在 60%/12 的门槛下面，否则会把大字的主笔画删掉。
			if (LongSide > FMath::RoundToInt(0.60f * static_cast<float>(ImageLongPx))
				&& static_cast<float>(LongSide) > 12.0f * static_cast<float>(ShortSide))
			{
				RemoveLabel[Label] = 1;
				bRemovedAny = true;
			}
		}
		if (bRemovedAny)
		{
			for (int32 P = 0; P < Total; ++P)
			{
				const int32 Label = Labels[P];
				if (Label > 0 && RemoveLabel.IsValidIndex(Label) && RemoveLabel[Label] != 0)
				{
					Ink[P] = 0;
				}
			}
			UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 分字前抹掉细长墨块（纸边阴影/格线）"));
			LabelInkComponents(Ink, ImageW, ImageH, Labels, ComponentBoxes, ComponentCounts);
		}
	}

	// 准星半径（像素）：准星是边长 GazeReticleSizeCm 的十字，搜索半径 = 半边长 × 系数。
	// 系数默认 1.0（原来是 1.5）：只吸准星正下方的墨，空白处不再吸到旁边的字。
	const float ReticleHalfPx = 0.5f * FMath::Max(0.2f, GazeReticleSizeCm) / CmPerPx;
	const int32 GazeRadiusPx = FMath::Clamp(
		FMath::RoundToInt(ReticleHalfPx * FMath::Clamp(GazeSeedSearchRadiusScale, 0.2f, 3.0f)), 3, 80);

	int32 SeedLabel = INDEX_NONE;
	float GazeInkDistPx = 0.0f;
	if (Labels[GazeY * ImageW + GazeX] != 0)
	{
		SeedLabel = Labels[GazeY * ImageW + GazeX];
	}
	else
	{
		int64 BestDistSq = MAX_int64;
		const int32 RadiusSq = GazeRadiusPx * GazeRadiusPx;
		const int32 Y0 = FMath::Max(0, GazeY - GazeRadiusPx);
		const int32 Y1 = FMath::Min(ImageH - 1, GazeY + GazeRadiusPx);
		const int32 X0 = FMath::Max(0, GazeX - GazeRadiusPx);
		const int32 X1 = FMath::Min(ImageW - 1, GazeX + GazeRadiusPx);
		for (int32 Y = Y0; Y <= Y1; ++Y)
		{
			const uint8* Row = Ink.GetData() + Y * ImageW;
			for (int32 X = X0; X <= X1; ++X)
			{
				if (Row[X] == 0)
				{
					continue;
				}
				const int64 DX = X - GazeX;
				const int64 DY = Y - GazeY;
				const int64 DistSq = DX * DX + DY * DY;
				if (DistSq <= RadiusSq && DistSq < BestDistSq)
				{
					BestDistSq = DistSq;
					SeedLabel = Labels[Y * ImageW + X];
				}
			}
		}
		if (SeedLabel != INDEX_NONE)
		{
			GazeInkDistPx = FMath::Sqrt(static_cast<float>(BestDistSq));
		}
	}

	if (SeedLabel == INDEX_NONE || !ComponentBoxes.IsValidIndex(SeedLabel))
	{
		OutReason = TEXT("请正对字迹，把准星放在字上");
		return false;
	}

	// 硬门限：最近墨迹离注视点太远，说明准星停在纸的空白处。
	// 旧版这里只做评分、不拒绝，于是空白区域也会锁定旁边的字并开始倒计时 —— 必须挡住。
	{
		const float SeedDistCm = GazeInkDistPx * CmPerPx;
		if (SeedDistCm > GazeMaxInkDistanceCm)
		{
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 准星未落在字上：最近墨距 %.2fcm > 门限 %.2fcm（搜索半径 %d px，种子块 #%d）"),
				SeedDistCm, GazeMaxInkDistanceCm, GazeRadiusPx, SeedLabel);
			OutReason = TEXT("准星没落在字上，请把准星移到笔画上");
			return false;
		}
	}

	// ---- 4) 并块：默认走旧版单次双比例；关掉 bUseLegacyGazeRecognition 则走新版多尺度评分 ----
	FCalliGlyphBox Box;
	if (bUseLegacyGazeRecognition)
	{
		if (!GrowGlyphBoxFromSeedLegacy(ComponentBoxes, ComponentCounts, SeedLabel,
			ImageW, ImageH, Box, OutReason))
		{
			return false;
		}
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 旧版识别并块结果：框 %d×%d px（种子 #%d，%d×%d px）"),
			Box.Width(), Box.Height(), SeedLabel,
			ComponentBoxes[SeedLabel].Width(), ComponentBoxes[SeedLabel].Height());
	}
	else
	{
		// 小空隙 → 单笔/偏旁；大空隙 → 整个字。评分会避开「一串字」（密度低、比例大）
		// 和「半个字/糊团」（密度过高），同时要求框内含有注视点。
		const float MoatFactors[] = { 0.15f, 0.22f, 0.30f, 0.40f, 0.50f };
		const int32 NumMoatFactors = 5;
		// 注视点落在框外但不超过这个像素距离，仍算「指着这个字」（厘米容差按当前纸面尺度换算）
		const int32 GazeMarginPx = FMath::RoundToInt(
			FMath::Max(0.0f, GazeBoxGazeMarginCm) / FMath::Max(0.01f, CmPerPx));
		float BestScore = -1.0e9f;
		int32 BestFactorIdx = -1;
		int32 LocalScalePx = 0;
		for (int32 Fi = 0; Fi < NumMoatFactors; ++Fi)
		{
			FCalliGlyphBox CandBox;
			FString CandReason;
			if (!GrowGlyphBoxFromSeed(ComponentBoxes, ComponentCounts, SeedLabel, ImageW, ImageH,
				CmPerPx, MoatFactors[Fi] * FMath::Clamp(GazeMoatScale, 0.4f, 2.0f),
				CandBox, CandReason, &LocalScalePx))
			{
				continue;
			}

			// 框内墨密度
			int32 CandInk = 0;
			for (int32 Y = CandBox.Y0; Y < CandBox.Y1; ++Y)
			{
				const uint8* Row = Ink.GetData() + Y * ImageW;
				for (int32 X = CandBox.X0; X < CandBox.X1; ++X)
				{
					CandInk += Row[X] != 0 ? 1 : 0;
				}
			}
			const float CandDensity = static_cast<float>(CandInk)
				/ static_cast<float>(FMath::Max(1, CandBox.Width() * CandBox.Height()));
			const int32 CandLong = FMath::Max(CandBox.Width(), CandBox.Height());
			const float CandAspect = static_cast<float>(CandLong)
				/ static_cast<float>(FMath::Max(1, FMath::Min(CandBox.Width(), CandBox.Height())));
			const float CandSizeCm = static_cast<float>(CandLong) * CmPerPx;
			const bool bGazeInside = GazeX >= CandBox.X0 - GazeMarginPx && GazeX < CandBox.X1 + GazeMarginPx
				&& GazeY >= CandBox.Y0 - GazeMarginPx && GazeY < CandBox.Y1 + GazeMarginPx;

			// 硬条件：框罩不住注视点（含容差）的候选直接淘汰，旧版只用 -1.5 分惩罚，仍可能被选中
			if (!bGazeInside)
			{
				UE_LOG(LogCalliCam, Log,
					TEXT("[CalliCam] 分字候选 %.2f 淘汰：注视点在框外（容差 %d px）"), MoatFactors[Fi], GazeMarginPx);
				continue;
			}

			float Score = 0.f;
			if (CandSizeCm < 0.8f || CandSizeCm > 16.f)
			{
				Score -= 2.f;
			}
			// 密度：单字一般 0.15~0.45；一串字 <0.10，半个字/糊团 >0.55
			Score += 1.f - FMath::Clamp(FMath::Abs(CandDensity - 0.30f) / 0.22f, 0.f, 1.f);
			// 长宽比：汉字接近 1；>2.2 多半是一串字
			Score += 0.5f * (1.f - FMath::Clamp((CandAspect - 1.2f) / 1.2f, 0.f, 1.f));
			Score += 0.35f;  // 注视点已在框内（上面硬筛过），给个固定基础分

			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 分字候选 %.2f：框 %dx%d px (%.1fx%.1fcm) 密度 %.2f 比例 %.2f 注视在内 %d 分数 %.2f"),
				MoatFactors[Fi], CandBox.Width(), CandBox.Height(),
				CandBox.Width() * CmPerPx, CandBox.Height() * CmPerPx,
				CandDensity, CandAspect, bGazeInside ? 1 : 0, Score);

			if (Score > BestScore)
			{
				BestScore = Score;
				BestFactorIdx = Fi;
				Box = CandBox;
			}
		}
		if (BestFactorIdx < 0)
		{
			OutReason = TEXT("视线下没有字迹，请看向字迹");
			return false;
		}
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 分字选择：空隙系数 %.2f（分数 %.2f），局部尺度 %d px"),
			MoatFactors[BestFactorIdx], BestScore, LocalScalePx);
	}

	const int32 SeedLongPx = FMath::Max(ComponentBoxes[SeedLabel].Width(),
		ComponentBoxes[SeedLabel].Height());

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 注视分字：墨块 %d 个，种子块 #%d 框 %d×%d px（注视离墨 %.1f px，准星半径 %d px）；并块后 %d×%d px"),
		ComponentBoxes.Num() - 1, SeedLabel, ComponentBoxes[SeedLabel].Width(),
		ComponentBoxes[SeedLabel].Height(), GazeInkDistPx, GazeRadiusPx, Box.Width(), Box.Height());

	// ---- 5) 规则排版时用「最薄的一行」收敛到一个周期 ----
	// 只在这列的行段足够整齐时才生效；整块手写大字/连笔返回 0，直接跳过。
	const float PitchPx = EstimateRegularRowPitch(Ink, ImageW, ImageH, Box);
	if (PitchPx >= 16.0f)
	{
		const float BoxHeight = static_cast<float>(Box.Height());
		if (BoxHeight > 1.6f * PitchPx || BoxHeight < 0.5f * PitchPx)
		{
			// 行投影只统计当前框的 x 范围
			TArray<int32> RowProfile;
			RowProfile.SetNumZeroed(ImageH);
			const int32 ProfileX0 = FMath::Clamp(Box.X0, 0, ImageW);
			const int32 ProfileX1 = FMath::Clamp(Box.X1, 0, ImageW);
			for (int32 Y = 0; Y < ImageH; ++Y)
			{
				const uint8* Row = Ink.GetData() + Y * ImageW;
				int32 Count = 0;
				for (int32 X = ProfileX0; X < ProfileX1; ++X)
				{
					Count += Row[X] != 0 ? 1 : 0;
				}
				RowProfile[Y] = Count;
			}

			// 在名义边界附近找墨最少的一行（＝字与字之间的空白）
			auto ThinnestRow = [&](int32 Nominal, int32 Radius) -> int32
			{
				const int32 From = FMath::Max(0, Nominal - Radius);
				const int32 To = FMath::Min(ImageH - 1, Nominal + Radius);
				int32 BestY = FMath::Clamp(Nominal, 0, ImageH - 1);
				int32 BestCount = MAX_int32;
				for (int32 Y = From; Y <= To; ++Y)
				{
					if (RowProfile[Y] < BestCount)
					{
						BestCount = RowProfile[Y];
						BestY = Y;
					}
				}
				return BestY;
			};

			const int32 HalfPitch = FMath::RoundToInt(0.5f * PitchPx);
			const int32 SearchRadius = FMath::Max(2, FMath::RoundToInt(0.25f * PitchPx));
			const int32 CellY0 = ThinnestRow(GazeY - HalfPitch, SearchRadius);
			const int32 CellY1 = ThinnestRow(GazeY + HalfPitch, SearchRadius);
			if (CellY1 > CellY0 + 8)
			{
				UE_LOG(LogCalliCam, Log,
					TEXT("[CalliCam] 节距 %.1f px（%.2f cm），框高 %.1f px → 收敛到一格 y %d-%d"),
					PitchPx, PitchPx * CmPerPx, BoxHeight, CellY0, CellY1);
				Box.Y0 = CellY0;
				Box.Y1 = CellY1;
			}
		}
	}

	// ---- 6) 框必须真的包含注视点（不做并集）----
	// 旧版把 Box 并到注视点上（Box.X0 = Min(Box.X0, GazeX)），任何一次错误吸附都会被「修正」成
	// 看起来正确的框 —— 日志里注视像素 382 正好落在框右边界 383 上的原因就在这里。
	// 现在只校验不修改：框罩不住注视点，就说明这一帧锁的不是用户看的字，直接丢弃重抓。
	Box.X0 = FMath::Clamp(Box.X0, 0, ImageW);
	Box.X1 = FMath::Clamp(Box.X1, 0, ImageW);
	Box.Y0 = FMath::Clamp(Box.Y0, 0, ImageH);
	Box.Y1 = FMath::Clamp(Box.Y1, 0, ImageH);
	if (Box.Width() <= 0 || Box.Height() <= 0)
	{
		OutReason = TEXT("视线下没有字迹，请看向字迹");
		return false;
	}
	// ---- 6) 注视点必须在框内（含 GazeBoxGazeMarginCm 容差）----
	// 旧版只记录不丢弃，空白处注视时框会吸附到旁边的字，照样生成字迹/倒计时。
	if (GazeX < Box.X0 || GazeX >= Box.X1 || GazeY < Box.Y0 || GazeY >= Box.Y1)
	{
		const int32 FinalMarginPx = FMath::RoundToInt(
			FMath::Max(0.0f, GazeBoxGazeMarginCm) / FMath::Max(0.01f, CmPerPx));
		const bool bInsideWithMargin = GazeX >= Box.X0 - FinalMarginPx && GazeX < Box.X1 + FinalMarginPx
			&& GazeY >= Box.Y0 - FinalMarginPx && GazeY < Box.Y1 + FinalMarginPx;
		const int32 Dx = GazeX < Box.X0 ? (Box.X0 - GazeX)
			: (GazeX >= Box.X1 ? (GazeX - (Box.X1 - 1)) : 0);
		const int32 Dy = GazeY < Box.Y0 ? (Box.Y0 - GazeY)
			: (GazeY >= Box.Y1 ? (GazeY - (Box.Y1 - 1)) : 0);
		const float DistCm = FMath::Sqrt(static_cast<float>(Dx * Dx + Dy * Dy)) * CmPerPx;
		if (!bInsideWithMargin)
		{
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 注视点离字框 %.2fcm（容差 %.2fcm）→ 丢弃这一帧"),
				DistCm, GazeBoxGazeMarginCm);
			OutReason = TEXT("准星没落在字上，请把准星移到笔画上");
			return false;
		}
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 注视点在字框外 %.2fcm，但在容差 %.2fcm 内，接受"),
			DistCm, GazeBoxGazeMarginCm);
	}

	// ---- 6.5) 并块涨过头（大字/密集手写，字距 < 字高的 15%）→ 用墨投影切回注视点那一格 ----
	// 只有接近整页的框才切；15cm 大字在 20cm 纸上约 75%，不会被误切。
	const int32 PaperLongPx = FMath::Max(ImageW, ImageH);
	if (FMath::Max(Box.Width(), Box.Height()) > FMath::RoundToInt(0.85f * static_cast<float>(PaperLongPx)))
	{
		FCalliGlyphBox SplitBox;
		if (SplitOversizeBoxByProjection(Ink, ImageW, ImageH, GazeX, GazeY, SeedLongPx, Box, SplitBox))
		{
			Box = SplitBox;
		}
	}

	// ---- 7) 无量纲校验：像素下限 + 相对纸图上限，不写死任何厘米 ----
	const int32 LongPx = FMath::Max(Box.Width(), Box.Height());
	const float Aspect = static_cast<float>(LongPx)
		/ static_cast<float>(FMath::Max(1, FMath::Min(Box.Width(), Box.Height())));

	int32 InkInBox = 0;
	for (int32 Y = Box.Y0; Y < Box.Y1; ++Y)
	{
		const uint8* Row = Ink.GetData() + Y * ImageW;
		for (int32 X = Box.X0; X < Box.X1; ++X)
		{
			InkInBox += Row[X] != 0 ? 1 : 0;
		}
	}
	const float Density = static_cast<float>(InkInBox)
		/ static_cast<float>(FMath::Max(1, Box.Width() * Box.Height()));

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 锁定单字：框 (%d,%d)-(%d,%d) = %.1f×%.1f cm，长宽比 %.2f，密度 %.2f，墨 %d px（注视像素 %d,%d）"),
		Box.X0, Box.Y0, Box.X1, Box.Y1, Box.Width() * CmPerPx, Box.Height() * CmPerPx,
		Aspect, Density, InkInBox, GazeX, GazeY);

	// 1cm 下限：小于它的框是笔画碎片。按当前 mm/px 换算，不写死像素。
	const int32 MinGlyphLongPx = FMath::Max(12,
		FMath::RoundToInt(FMath::Max(0.5f, GazeGlyphMinSizeCm) / FMath::Max(0.01f, CmPerPx)));
	if (LongPx < MinGlyphLongPx)
	{
		OutReason = FString::Printf(TEXT("字迹太小，请靠近一点（%d px < %d px / %.1fcm）"),
			LongPx, MinGlyphLongPx, GazeGlyphMinSizeCm);
		return false;
	}
	if (LongPx > FMath::RoundToInt(0.90f * static_cast<float>(PaperLongPx)))
	{
		OutReason = TEXT("墨太多，请只看一个字");
		return false;
	}
	if (Aspect > 8.0f)
	{
		OutReason = TEXT("只框到半个字，请看向字的中心");
		return false;
	}
	if (Density < FMath::Clamp(GazeMinInkDensity, 0.02f, 0.30f) || InkInBox < 50)
	{
		OutReason = FString::Printf(TEXT("笔画太少，请只看一个字（密度 %.2f < %.2f）"),
			Density, GazeMinInkDensity);
		return false;
	}

	OutBox = Box;
	return true;
}

bool ACalliCameraTestActor::BuildSingleGlyphImage(FCalliPaperSolution& Solution, FString& OutReason)
{
	bPointerLockedBoxValid = false;
	OutReason.Reset();

	if (!Solution.bSuccess || Solution.RectifiedWidth <= 0 || Solution.RectifiedHeight <= 0)
	{
		OutReason = TEXT("纸面图像不清晰，请保持不动");
		return false;
	}

	const int32 ImageW = Solution.RectifiedWidth;
	const int32 ImageH = Solution.RectifiedHeight;
	if (Solution.RectifiedPixels.Num() < ImageW * ImageH)
	{
		OutReason = TEXT("纸面图像不清晰，请保持不动");
		return false;
	}

	FVector2D PointerPixel;
	if (!ProjectPointToRectified(Solution, PointerShotWorldLocation, PointerPixel))
	{
		OutReason = TEXT("超出纸面，请靠近一点");
		return false;
	}

	const float CmPerPx = FMath::Max(0.01f, Solution.MmPerPixel * 0.1f);
	TArray<FColor>& Pixels = Solution.RectifiedPixels;

	// 只裁「注视点所在的那一个字」：行/列投影分字（FindGazeGlyphBox）。
	// 以前用「注视点 ±13cm 的大窗口」让插件自己切，真机上插件会把整列字（3.7×16.7cm）
	// 当成一个字块，甚至把纸边也当候选 —— 生成出来就是一大片。
	FCalliGlyphBox Box;
	FString Reason;
	if (!FindGazeGlyphBox(Solution, PointerPixel, Box, Reason))
	{
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 单字锁定失败：%s（本帧不识别，自动重抓）"), *Reason);
		OutReason = Reason;
		return false;
	}

	// 四周留 1~2mm：投影框是二值掩膜的 bbox，抗锯齿/飞白的边缘会落在框外一点点，
	// 不留就会在框边把笔画切平（生成的字块边缘出现直切口）。
	const int32 BoxMarginPx = FMath::Max(2, FMath::RoundToInt(0.08f / CmPerPx));
	Box.X0 = FMath::Max(0, Box.X0 - BoxMarginPx);
	Box.Y0 = FMath::Max(0, Box.Y0 - BoxMarginPx);
	Box.X1 = FMath::Min(ImageW, Box.X1 + BoxMarginPx);
	Box.Y1 = FMath::Min(ImageH, Box.Y1 + BoxMarginPx);

	// 填充色取「框外紧邻一圈」的纸色中位数，而不是整窗的分位数：
	// 这张纸本身就有明暗（右上折痕比字旁边亮 30~50 级），用整窗常数去填，
	// 框边会变成一条几十级的台阶，插件的背景估计会沿整条边界造出一条假墨带。
	// 同时统计亮度与 R/G/B：填充色必须还原「纸的真实颜色」，不能是中性灰。
	// 原因：下游 ACalliScanActor 的墨色先验把「亮像素的彩度中位数」当纸色彩度基准，
	// 暖光下这张纸实测约 (83,58,27)（彩度 56），墨迹也偏暖（彩度 20~40）。
	// 若这里填中性灰，基准被拉到 0，墨迹就会被当成「彩色格线」抹成纸色——
	// 真机日志里「屏蔽 4916 px」与框内墨点（4729 px）同量级，提取占比随即跌到 0.02%，字迹只剩几个碎片。
	int32 RingHist[256] = {};
	int32 RingHistR[256] = {};
	int32 RingHistG[256] = {};
	int32 RingHistB[256] = {};
	int32 RingTotal = 0;
	{
		const int32 RingPx = FMath::Max(2, FMath::RoundToInt(0.4f / CmPerPx));
		const int32 RY0 = FMath::Max(0, Box.Y0 - RingPx);
		const int32 RY1 = FMath::Min(ImageH, Box.Y1 + RingPx);
		const int32 RX0 = FMath::Max(0, Box.X0 - RingPx);
		const int32 RX1 = FMath::Min(ImageW, Box.X1 + RingPx);
		for (int32 Y = RY0; Y < RY1; ++Y)
		{
			for (int32 X = RX0; X < RX1; ++X)
			{
				if (X >= Box.X0 && X < Box.X1 && Y >= Box.Y0 && Y < Box.Y1)
				{
					continue;
				}
				const FColor C = Pixels[Y * ImageW + X];
				++RingHist[FMath::Clamp((30 * C.R + 59 * C.G + 11 * C.B) / 100, 0, 255)];
				++RingHistR[C.R];
				++RingHistG[C.G];
				++RingHistB[C.B];
				++RingTotal;
			}
		}
	}

	// 环内中位数（环里只有很细的红格线，中位数仍是纸色）
	auto RingMedian = [RingTotal](const int32* Hist, int32 Fallback) -> int32
	{
		if (RingTotal <= 0)
		{
			return Fallback;
		}
		int32 Accum = 0;
		for (int32 I = 0; I < 256; ++I)
		{
			Accum += Hist[I];
			if (Accum * 2 >= RingTotal)
			{
				return I;
			}
		}
		return Fallback;
	};

	const int32 PaperGray = RingMedian(RingHist, 200);

	// 只保留这个字，其余全部填纸色：插件的笔画宽/字高/聚类估计只会看到一个字。
	// 框**内**的彩色像素（红/蓝分隔线、印章）也一起抹成纸色：敌人是"红色分隔线被 3D 化"——
	// 只把框外填掉不够，线穿过字的时候还会留在框里被插件当成笔画。
	const FColor Paper(
		uint8(RingMedian(RingHistR, PaperGray)),
		uint8(RingMedian(RingHistG, PaperGray)),
		uint8(RingMedian(RingHistB, PaperGray)));
	int32 ColoredInBox = 0;
	// 只有「比纸明显亮」的彩色像素才抹：保住笔画的暗软边（详见 IsColoredPixelAbove 注释）
	const int32 MinColoredLum = FMath::RoundToInt(0.6f * float(PaperGray));
	for (int32 Y = 0; Y < ImageH; ++Y)
	{
		FColor* Row = Pixels.GetData() + Y * ImageW;
		for (int32 X = 0; X < ImageW; ++X)
		{
			if (X < Box.X0 || X >= Box.X1 || Y < Box.Y0 || Y >= Box.Y1)
			{
				Row[X] = Paper;
			}
			else if (IsColoredPixelAbove(Row[X], MinColoredLum))
			{
				Row[X] = Paper;
				++ColoredInBox;
			}
		}
	}
	if (ColoredInBox > 0)
	{
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 框内抹掉彩色像素 %d 个（格线/印章，不算墨）"), ColoredInBox);
	}

	// 这个框就是最终字框：插件在这张「只剩一个字的图」上扫描，候选框之后也会被它覆盖
	PointerLockedBox = Box;
	bPointerLockedBoxValid = true;

	const float CmPerPxOut = Solution.MmPerPixel * 0.1f;
	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 锁定单字：像素 (%d,%d)-(%d,%d)，%.1f×%.1f cm（注视像素 %.0f,%.0f）"),
		Box.X0, Box.Y0, Box.X1, Box.Y1,
		Box.Width() * CmPerPxOut, Box.Height() * CmPerPxOut,
		PointerPixel.X, PointerPixel.Y);

	// 调试：把框中心换算回世界，跟注视落点比 —— 这是「认错字」最直接的证据。
	// 差值接近一个字宽 = 落点整体滑掉了（平面/投影问题）；
	// 差值很小但字不对 = 框锁定本身选错了（聚类问题）。
	{
		const FVector BoxCenterWorld = RectifiedPixelToWorld(Solution, FVector2D(Box.CenterX(), Box.CenterY()));
		const FVector Rel = BoxCenterWorld - PointerShotWorldLocation;
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 单字框 vs 注视落点：框心世界 %s，相对落点 右 %+.2f / 上 %+.2f cm（直线 %.2f cm）"),
			*BoxCenterWorld.ToCompactString(),
			FVector::DotProduct(Rel, Solution.PaperWorld.GetUnitAxis(EAxis::Y)),
			FVector::DotProduct(Rel, Solution.PaperWorld.GetUnitAxis(EAxis::Z)),
			Rel.Size());
	}
	return true;
}

void ACalliCameraTestActor::EvaluatePointerTarget()
{
	ACalliScanActor* Scan = (ScanActor && IsValid(ScanActor)) ? ScanActor.Get() : nullptr;
	if (!Scan || !PendingSolution.bSuccess)
	{
		FlashPointerHint(TEXT("识别失败，请再试一次"), FLinearColor(1.0f, 0.25f, 0.2f), 3.0f);
		PendingSolution.RectifiedPixels.Reset();
		ResetScanPhaseToIdle();
		return;
	}

	// 这一帧没锁到整字：直接重抓（失败原因 BuildSingleGlyphImage 已经给过提示）
	if (!bPointerLockedBoxValid)
	{
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 本帧没有单字锁定框，放弃重抓"));
		PendingSolution.RectifiedPixels.Reset();
		ResetScanPhaseToIdle();
		return;
	}

	FVector2D GazePixel = FVector2D::ZeroVector;
	if (!ProjectPointToRectified(PendingSolution, PointerShotWorldLocation, GazePixel))
	{
		FlashPointerHint(TEXT("视线落不到纸面上"), FLinearColor(1.0f, 0.25f, 0.2f), 3.0f);
		PendingSolution.RectifiedPixels.Reset();
		ResetScanPhaseToIdle();
		return;
	}

	// 尺寸判据改成绝对值：之前用「整页候选的中位数」，扫描大字时中位数是小字，
	// 大字会被判成「太大」一直不让过（真机 13:44 扫「空」就是卡在这里）
	FrameMedianGlyphCm = 0.0f;
	BuildCandidateCoverMask();

	// 插件现在只看到「这一个字」（框外全部填成纸色），它的候选只会是整字或整字的碎片。
	// 候选序号只用来拿一个「生成入口」；真正的框一律用投影出来的 PointerLockedBox。
	// 为什么不跟候选走：像「烽」这种左右结构会被插件拆成「火」+「夆」两块，
	// 只取最大的那块，生成出来还是半个字 —— 这正是用户反复说的「跟旁边的字一半一半」。
	const float CmPerPxOut = PendingSolution.MmPerPixel * 0.1f;
	int32 Index = INDEX_NONE;
	float BestIoU = 0.0f;
	for (int32 CandidateIdx = 0; CandidateIdx < Scan->GetCandidateCount(); ++CandidateIdx)
	{
		const FCalliGlyphBox& Cand = Scan->GetCandidateBox(CandidateIdx);
		const float IoU = GlyphBoxIoU(PointerLockedBox, Cand);
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 候选 #%d：(%d,%d)-(%d,%d) %.1f×%.1f cm，与投影框 IoU %.2f"),
			CandidateIdx, Cand.X0, Cand.Y0, Cand.X1, Cand.Y1,
			Cand.Width() * CmPerPxOut, Cand.Height() * CmPerPxOut, IoU);
		if (Index == INDEX_NONE || IoU > BestIoU)
		{
			BestIoU = IoU;
			Index = CandidateIdx;
		}
	}
	if (Index == INDEX_NONE)
	{
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 插件没有切出任何候选（框内墨迹不够），本帧不识别、自动重抓"));
		FlashPointerHint(TEXT("保持不动，正在重试"), FLinearColor(1.0f, 0.8f, 0.15f), 3.0f);
		PendingSolution.RectifiedPixels.Reset();
		ResetScanPhaseToIdle();
		return;
	}

	// 判定和生成都用投影框（= 一个完整的字），而不是插件候选框（可能是碎片）。
	const FCalliGlyphBox& Box = PointerLockedBox;
	const FVector World = RectifiedPixelToWorld(PendingSolution, FVector2D(Box.CenterX(), Box.CenterY()));
	const int32 LongSidePx = FMath::Max(Box.Width(), Box.Height());

	// 把候选框改成投影框：生成时按这个框取密度场（框里的墨全归这个字）。
	Scan->SetCandidateBox(Index, PointerLockedBox);

	float Cos = 0.0f;
	float Contrast = 0.0f;
	float SizeCm = 0.0f;
	float RingInk = 0.0f;
	float Aspect = 1.0f;
	const bool bQualityOk = EvaluateBoxQuality(Box, World, Cos, Contrast, SizeCm, RingInk, Aspect, false);

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 注视 → 锁定框 (%d,%d)-(%d,%d)，注视 (%.0f, %.0f) px，正对 %.2f，尺寸 %.1f cm，%s"),
		Box.X0, Box.Y0, Box.X1, Box.Y1, GazePixel.X, GazePixel.Y,
		Cos, SizeCm, bQualityOk ? TEXT("达标") : TEXT("未达标"));

	if (!bQualityOk)
	{
		// 扫描中只给「怎么把当前这个字拍清楚」，不出现会改变注视目标的提示
		FString Fix;
		if (Cos < GlyphAcceptMinCos)
		{
			Fix = TEXT("请正对字迹，保持不动");
		}
		else if (PendingSolution.MmPerPixel > GlyphAcceptMaxMmPerPixel
			|| LongSidePx < GlyphAcceptMinLongSidePx
			|| SizeCm < GetEffectiveMinGlyphSizeCm())
		{
			Fix = TEXT("请靠近一点，保持不动");
		}
		else if (SizeCm > GetEffectiveMaxGlyphSizeCm())
		{
			Fix = TEXT("请稍微退后一点，保持不动");
		}
		else if (Contrast < GlyphAcceptMinContrast)
		{
			Fix = TEXT("光线不足，请补光并保持不动");
		}
		else
		{
			Fix = TEXT("保持不动，正在重试");
		}
		FlashPointerHint(Fix, FLinearColor(1.0f, 0.45f, 0.15f), 4.0f);
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam]   未达标详情：对比 %.3f/%.3f，框外墨 %.2f/%.2f，长宽比 %.2f/%.2f，像素 %d/%d，精度 %.2f/%.2f mm/px"),
			Contrast, GlyphAcceptMinContrast, RingInk, GlyphAcceptMaxRingInk,
			Aspect, GlyphAcceptMaxAspect, LongSidePx, GlyphAcceptMinLongSidePx,
			PendingSolution.MmPerPixel, GlyphAcceptMaxMmPerPixel);

		PendingSolution.RectifiedPixels.Reset();
		ResetScanPhaseToIdle();
		return;
	}

	// 达标 = 这一次识别成功：把整字框转成纸面上的识别圈，开始「稳定 → 倒计时」。
	// 倒计时走完才生成 3D 字；准星离开圈超过宽限就取消。
	BeginConfirmCountdown(Index, Box);
	PendingSolution.RectifiedPixels.Reset();

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 识别成功：显示识别圈（候选 #%d，框 %d×%d px），注视停留 %.1f 秒后生成"),
		Index, Box.Width(), Box.Height(), ConfirmCountdownSeconds);
}

void ACalliCameraTestActor::FinishGazeScanForConfirm()
{
	// 会话结束，但**不调用 EndPointerSession** —— 那个会顺手把识别圈也收掉。
	bPointerSessionActive = false;
	bGazeSessionActive = false;
	GazeDwellAccum = 0.0f;
	bGazeShotHeadValid = false;
	PointerSessionElapsedSeconds = 0.0f;
	bGazeAwaitingRearm = true;
	ResetScanPhaseToIdle();

	// 这一轮的字已经识别完：融合缓冲清空，下一次注视从新帧开始累积
	if (ScanActor && IsValid(ScanActor))
	{
		ScanActor->ClearMrScanFrames();
	}
}

void ACalliCameraTestActor::FlashPointerHint(const FString& Text, const FLinearColor& Color, float Seconds)
{
	PointerHintText = Text;
	PointerHintColor = Color;
	PointerHintRemaining = FMath::Max(0.1f, Seconds);
}

// ======================================================================
// 视角文字提示（M8）
// ======================================================================

namespace
{
	/**
	 * 用引擎自带的 DroidSansFallback 字体面拼一个含中文字形的运行时 UFont。
	 * Text3D 走 FreeType 直接读字体面，所以不需要在 Content 里导入离线字体资产。
	 */
	UFont* CreateCjkRuntimeFont(UObject* Outer)
	{
		UFontFace* Face = LoadObject<UFontFace>(nullptr,
			TEXT("/Engine/EngineFonts/Faces/DroidSansFallback.DroidSansFallback"));
		if (!Face)
		{
			return nullptr;
		}

		UFont* Font = NewObject<UFont>(Outer ? Outer : GetTransientPackage());
		Font->FontCacheType = EFontCacheType::Runtime;
		Font->LegacyFontSize = 64;
		FTypefaceEntry& Entry =
			Font->GetMutableInternalCompositeFont().DefaultTypeface.Fonts.AddDefaulted_GetRef();
		Entry.Name = FName(TEXT("Regular"));
		Entry.Font = FFontData(Face);
		return Font;
	}
}

void ACalliCameraTestActor::EnsureHintTextScale()
{
	AText3DActor* TextActor = ScanHintTextActor.Get();
	if (!IsValid(TextActor) || bHintTextScaleInitialized)
	{
		return;
	}

	UText3DComponent* TextComp = TextActor->GetText3DComponent();
	if (!TextComp)
	{
		return;
	}

	// 用组件世界变换的逆取「真实局部字高」（与缩放/旋转无关）。
	// 不能用 CalcBounds(Identity)：它返回的是缓存的世界包围盒（含 actor 缩放），
	// 旧代码当局部高用 → scale 被放大上千倍 → 提示词 10 米高（2026-12-11 修复）。
	const FBoxSphereBounds LocalBounds = TextComp->CalcBounds(TextComp->GetComponentTransform().Inverse());
	const float LocalLineHeight = 2.0f * LocalBounds.BoxExtent.Z;

	// 单行中文局部字高约 0.7~1.3×FontSize；网格没生成完/空文本时接近 0，
	// 不达标不锁定，等网格有效（创建时先缩到极小防闪）
	if (LocalLineHeight > 0.4f * FMath::Max(8.0f, HintText3DFontSize))
	{
		const float TargetScale = HintTextHeightCm / LocalLineHeight;
		TextActor->SetActorScale3D(FVector(TargetScale));
		bHintTextScaleInitialized = true;
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 提示词尺寸锁定：局部字高 %.1f → 单字 %.1fcm（缩放 %.4f），此后不再改变"),
			LocalLineHeight, HintTextHeightCm, TargetScale);
	}
}

void ACalliCameraTestActor::CreateHintTextComponent()
{
	if (IsValid(ScanHintTextActor))
	{
		return;
	}

	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	FActorSpawnParameters SpawnParams;
	SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	AText3DActor* TextActor = World->SpawnActor<AText3DActor>(
		AText3DActor::StaticClass(), FTransform::Identity, SpawnParams);
	if (!TextActor)
	{
		return;
	}

	UText3DComponent* TextComp = TextActor->GetText3DComponent();
	if (!TextComp)
	{
		TextActor->Destroy();
		return;
	}

	TextActor->SetActorEnableCollision(false);
	// 网格异步生成且尺寸未定：先缩到极小防闪，EnsureHintTextScale 首次拿到有效
	// 网格时换算成单字 1cm（默认值）并锁定，此后不再改变
	TextActor->SetActorScale3D(FVector(0.001f));
	TextComp->SetMobility(EComponentMobility::Movable);
	TextComp->SetCastShadow(false);

	UFont* Font = HintFont;
	if (!Font)
	{
		if (!HintRuntimeFont)
		{
			HintRuntimeFont = CreateCjkRuntimeFont(this);
		}
		Font = HintRuntimeFont;
	}
	if (Font)
	{
		TextComp->SetFont(Font);
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 提示文字字体：%s"), *Font->GetName());
	}
	else
	{
		UE_LOG(LogCalliCam, Warning,
			TEXT("[CalliCam] 取不到中文字体，提示文字可能显示成方框"));
	}

	TextComp->SetFontSize(FMath::Max(8.0f, HintText3DFontSize));
	TextComp->SetExtrude(FMath::Max(0.0f, HintText3DExtrude));
	TextComp->SetHorizontalAlignment(EText3DHorizontalTextAlignment::Center);
	TextComp->SetVerticalAlignment(EText3DVerticalTextAlignment::Center);

	if (UText3DDefaultMaterialExtension* MaterialExt =
		TextComp->GetCastedMaterialExtension<UText3DDefaultMaterialExtension>())
	{
		if (HintTextMaterial)
		{
			// 自定义材质槽：材质上取消 XR Soft Occlusions 后，提示词不被桌子/墙壁遮挡
			MaterialExt->SetStyle(EText3DMaterialStyle::Custom);
			MaterialExt->SetUseSingleMaterial(true);
			MaterialExt->SetFrontMaterial(HintTextMaterial);
		}
		else
		{
			MaterialExt->SetIsUnlit(true);
		}
	}

	ScanHintTextActor = TextActor;
	bHintTextScaleInitialized = false;
	HintCurrentText.Reset();
	SetHintText(TEXT("请将视线对准字迹并保持不动"), FLinearColor(0.8f, 0.9f, 1.0f));
}

void ACalliCameraTestActor::UpdateHintText(float DeltaSeconds)
{
	AText3DActor* TextActor = ScanHintTextActor.Get();
	if (!IsValid(TextActor))
	{
		return;
	}

	// 应用失去焦点（退回系统菜单、被系统弹窗盖住）时藏起来；
	// 相机没起来（BP 还没调 StartCamera，或已 StopCamera）时也不显示提示词。
	if (!bShowScanHint || !FApp::HasFocus() || !bCameraRequested)
	{
		TextActor->SetActorHiddenInGame(true);
		// 下次显示时按当时的视角重新对准，避免先从旧朝向转过来
		bHintRotationInitialized = false;
		return;
	}

	// ------------------------------------------------------------------
	// 1. 先决定这一帧要不要显示：默认隐藏，非必要不出现
	// ------------------------------------------------------------------
	FString Text;
	FLinearColor Color = FLinearColor(0.85f, 0.92f, 1.0f);
	bool bWant = false;

	if (PointerHintRemaining > 0.0f)
	{
		// 一次性反馈（失败原因 / 成功）优先
		PointerHintRemaining -= DeltaSeconds;
		Text = PointerHintText;
		Color = PointerHintColor;
		bWant = true;
	}
	else if (IsRecognitionSuppressed() || ConfirmCooldownRemaining > 0.0f || bConfirmActive)
	{
		// 手持字迹 / 比对 / 指尖 hit / 生成后冻结 / 识别圈等待：都不显示提示词
		bWant = false;
	}
	else if (bPointerSessionActive)
	{
		// 识别通常 1~3 秒：只有拖久了才提示，刚触发不闪字
		if (PointerSessionElapsedSeconds >= 1.0f)
		{
			Text = TEXT("正在识别...");
			Color = FLinearColor(0.3f, 1.0f, 0.4f);
			bWant = true;
		}
	}
	else if (!bCachedPaperValid)
	{
		Text = TEXT("请看向纸面，正在搜索...");
		bWant = true;
	}
	else if (PaperSearchOutElapsedSeconds >= FMath::Max(0.2f, PaperSearchHoldSeconds))
	{
		// 还缓存着旧纸面，但视线已经离开它（换纸/看墙）：给明确反馈，别让玩家没反应
		Text = TEXT("看向新纸面，正在搜索...");
		Color = FLinearColor(0.8f, 0.9f, 1.0f);
		bWant = true;
	}
	else if (bGazeAwaitingRearm)
	{
		Text = TEXT("请换一个字迹，保持不动");
		Color = FLinearColor(0.8f, 0.9f, 1.0f);
		bWant = true;
	}

	if (!bWant)
	{
		TextActor->SetActorHiddenInGame(true);
		// 下次显示时按当时的视角重新对准
		bHintRotationInitialized = false;
		return;
	}
	TextActor->SetActorHiddenInGame(false);

	// ------------------------------------------------------------------
	// 2. 摆位：贴在「注视点下方几厘米」的纸面上；文字平面贴着纸，但文字上下跟随玩家视角
	// ------------------------------------------------------------------
	const bool bHintBranchPaper = bCachedPaperValid;
	if (bCachedPaperValid)
	{
		const FTransform PaperXf = CachedPaper.PaperWorld;
		const FVector PaperNormalAway = PaperXf.GetUnitAxis(EAxis::X).GetSafeNormal();
		const FVector PaperRight = PaperXf.GetUnitAxis(EAxis::Y);
		const FVector PaperUp = PaperXf.GetUnitAxis(EAxis::Z);

		// 文字平面仍然贴在纸上，但「文字的上下」跟玩家视角的上下对齐：
		// 把相机 up 投影到纸面、绕纸面法线转文字。这样纸斜着放时，提示词在玩家
		// 视野里也始终是正的，不会出现「跟着纸面歪过去」的感觉。
		FVector CameraUpWorld = PaperUp;
		{
			FVector CameraLoc = FVector::ZeroVector;
			FRotator CameraRot = FRotator::ZeroRotator;
			if (GetViewCameraPose(CameraLoc, CameraRot))
			{
				CameraUpWorld = FRotationMatrix(CameraRot).GetUnitAxis(EAxis::Z);
			}
		}
		FVector UpOnPaper = CameraUpWorld
			- PaperNormalAway * FVector::DotProduct(CameraUpWorld, PaperNormalAway);
		if (UpOnPaper.SizeSquared() < 0.001f)
		{
			// 极端角度（相机 up 与纸面垂直）：退回纸面自己的「上」
			UpOnPaper = PaperUp;
		}
		UpOnPaper.Normalize();
		const FQuat DesiredRotation = FRotationMatrix::MakeFromXZ(PaperNormalAway, UpOnPaper).ToQuat();
		if (!bHintRotationInitialized)
		{
			HintSmoothedRotation = DesiredRotation;
			bHintRotationInitialized = true;
		}
		else
		{
			// 轻微平滑：头部自然微动时文字不会跟着抖
			HintSmoothedRotation = FQuat::Slerp(HintSmoothedRotation, DesiredRotation,
				FMath::Clamp(DeltaSeconds * 12.0f, 0.0f, 1.0f));
		}
		TextActor->SetActorRotation(HintSmoothedRotation);

		UText3DComponent* TextComp = TextActor->GetText3DComponent();

		// 固定单字 1cm：网格首次有效时换算一次，之后尺寸永不改变（所有动态缩放已删除）
		EnsureHintTextScale();

		// 用组件逆变换取局部尺寸再乘回当前缩放 = 精确的朝向化世界尺寸
		//（世界 AABB 会随文字倾角虚胖，不能用；CalcBounds(Identity) 是世界盒，也不能再乘缩放）
		const FBoxSphereBounds LocalBounds = TextComp
			? TextComp->CalcBounds(TextComp->GetComponentTransform().Inverse()) : FBoxSphereBounds();
		const float Scale = TextActor->GetActorScale3D().Z;
		const float TextWidthCm = 2.0f * LocalBounds.BoxExtent.Y * Scale;
		const float TextHeightCm = 2.0f * LocalBounds.BoxExtent.Z * Scale;
		const float PaperHeightCm = CachedPaper.RectifiedHeight * CachedPaper.MmPerPixel * 0.1f;
		const float PaperWidthCm = CachedPaper.RectifiedWidth * CachedPaper.MmPerPixel * 0.1f;

		const float HalfW = 0.5f * PaperWidthCm;
		const float HalfH = 0.5f * PaperHeightCm;

		// 提示词跟着「当前视线落在纸上的点」走，而不是上一次停留点：
		// 换纸/抬头时旧点会留在上一张纸上，文字会被夹到纸角。
		FVector HintAnchorWorld = GazeDwellWorld;
		{
			FVector GazeOriginNow = FVector::ZeroVector;
			FVector GazeDirNow = FVector::ZeroVector;
			if (GetGazeRay(GazeOriginNow, GazeDirNow))
			{
				const FVector PlanePoint = PaperXf.GetLocation();
				const FVector PlaneNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
				const float Denom = FVector::DotProduct(GazeDirNow, PlaneNormal);
				if (FMath::Abs(Denom) > 0.05f)
				{
					const float RayT = FVector::DotProduct(PlanePoint - GazeOriginNow, PlaneNormal) / Denom;
					if (RayT > 5.0f && RayT < 200.0f)
					{
						// 与准星/停留点吃同一个视野下方偏移，提示词才不会和准星错开
						HintAnchorWorld = ApplyGazeAimOffsetDown(
							GazeOriginNow + GazeDirNow * RayT, PlaneNormal);
					}
				}
			}
		}
		const FVector LocalAnchor = PaperXf.InverseTransformPosition(HintAnchorWorld);

		// 「下方」取玩家视角的下方在纸面上的投影，而不是纸自己的下方：
		// 这样提示词在视野里是正下方，不会因为纸斜放而偏到侧面。
		const FVector LocalDown = PaperXf.InverseTransformVectorNoScale(-UpOnPaper);
		const float DownOffsetCm = FMath::Max(0.0f, HintBelowOffsetCm) + 0.5f * TextHeightCm;

		// 文字相对纸面转过一个视角角度，计算它在纸面两个轴上的投影半宽/半高，
		// 防止较长的一行被纸边裁掉。
		const FVector TextRightWorld = HintSmoothedRotation.GetAxisY();
		const float CosRoll = FMath::Abs(FVector::DotProduct(TextRightWorld, PaperRight));
		const float SinRoll = FMath::Abs(FVector::DotProduct(TextRightWorld, PaperUp));
		const float HalfTextWidthOnPaper = 0.5f * (TextWidthCm * CosRoll + TextHeightCm * SinRoll);
		const float HalfTextHeightOnPaper = 0.5f * (TextWidthCm * SinRoll + TextHeightCm * CosRoll);

		const float MarginCm = 0.6f;
		const float MaxY = FMath::Max(0.0f, HalfW - HalfTextWidthOnPaper - MarginCm);
		const float LocalY = FMath::Clamp(LocalAnchor.Y + LocalDown.Y * DownOffsetCm, -MaxY, MaxY);

		const float RawZ = LocalAnchor.Z + LocalDown.Z * DownOffsetCm;
		const float MinZ = -HalfH + MarginCm + HalfTextHeightOnPaper;
		const float MaxZ = HalfH - MarginCm - HalfTextHeightOnPaper;
		const float LocalZ = (MinZ <= MaxZ) ? FMath::Clamp(RawZ, MinZ, MaxZ) : 0.0f;

		const FVector LocalTextPos(0.0f, LocalY, LocalZ);
		// 沿纸面法线朝观察者抬一点，避免和纸/扫描面板 z-fighting
		const FVector TargetLocation = PaperXf.TransformPosition(LocalTextPos)
			- PaperNormalAway * HintNormalOffsetCm;

		TextActor->SetActorLocation(TargetLocation);

		// Text3D 锚点在字符串左端：用包围盒把文字中心搬到目标点
		const FBox TextBounds = TextActor->GetComponentsBoundingBox(true);
		if (TextBounds.GetSize().GetMax() > KINDA_SMALL_NUMBER)
		{
			const FVector Correction = TargetLocation - TextBounds.GetCenter();
			if (!Correction.IsNearlyZero(0.005f))
			{
				TextActor->AddActorWorldOffset(Correction);
			}
		}
	}
	else
	{
		// 还没识别到纸面：退回相机正前方（这是唯一必须提示的时候）。
		// 字高同样固定单字 1cm（EnsureHintTextScale 只换算一次，之后不变；
		// 不再重置重算 —— 旧的重置会在分支切换时反复触发换算）。
		EnsureHintTextScale();
		FVector CameraLocation = FVector::ZeroVector;
		FRotator CameraRotation = FRotator::ZeroRotator;
		if (GetViewCameraPose(CameraLocation, CameraRotation))
		{
			const FVector CameraForward = FRotationMatrix(CameraRotation).GetUnitAxis(EAxis::X);
			const FVector TargetLocation = CameraLocation + CameraForward * HintDistanceCm;
			TextActor->SetActorLocationAndRotation(TargetLocation, CameraRotation);

			const FBox TextBounds = TextActor->GetComponentsBoundingBox(true);
			if (TextBounds.GetSize().Z > KINDA_SMALL_NUMBER)
			{
				const FVector Correction = TargetLocation - TextBounds.GetCenter();
				if (!Correction.IsNearlyZero(0.005f))
				{
					TextActor->AddActorWorldOffset(Correction);
				}
			}
		}
	}

	// 尺寸诊断：只在尚未锁定时每秒一条，锁定成功后永久静默（排查完可删）
	if (!bHintTextScaleInitialized)
	{
		if (HintDiagLogSeconds += DeltaSeconds; HintDiagLogSeconds >= 1.0f)
		{
			HintDiagLogSeconds = 0.0f;
			UText3DComponent* DiagComp = TextActor->GetText3DComponent();
			const FTransform DiagXf = DiagComp ? DiagComp->GetComponentTransform() : FTransform::Identity;
			const float DiagLocalHeight = DiagComp
				? 2.0f * DiagComp->CalcBounds(DiagXf.Inverse()).BoxExtent.Z : 0.0f;
			UE_LOG(LogCalliCam, Warning,
				TEXT("[CalliCam][提示词诊断] 尚未锁定尺寸：局部字高=%.2f（门限 %.1f）当前缩放=%.4f 分支=%s 文本='%s'"),
				DiagLocalHeight,
				0.4f * FMath::Max(8.0f, HintText3DFontSize),
				TextActor->GetActorScale3D().Z,
				bHintBranchPaper ? TEXT("纸面") : TEXT("眼前"),
				*Text);
		}
	}

	SetHintText(Text, Color);
}

void ACalliCameraTestActor::SetHintText(const FString& Text, const FLinearColor& Color)
{
	AText3DActor* TextActor = ScanHintTextActor.Get();
	if (!IsValid(TextActor))
	{
		return;
	}

	UText3DComponent* TextComp = TextActor->GetText3DComponent();
	if (!TextComp)
	{
		return;
	}

	if (HintCurrentText != Text)
	{
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 提示词文本切换 → '%s'（网格将异步重建）"), *Text);
		HintCurrentText = Text;
		TextComp->SetText(FText::FromString(Text));
	}

	if (!HintCurrentColor.Equals(Color, 0.02f))
	{
		HintCurrentColor = Color;
		if (UText3DDefaultMaterialExtension* MaterialExt =
			TextComp->GetCastedMaterialExtension<UText3DDefaultMaterialExtension>())
		{
			MaterialExt->SetFrontColor(Color);
			MaterialExt->SetBackColor(Color);
			MaterialExt->SetExtrudeColor(Color);
			MaterialExt->SetBevelColor(Color);
		}
	}
}

void ACalliCameraTestActor::RefreshViewQuality()
{
	FVector CameraLocation = FVector::ZeroVector;
	FRotator CameraRotation = FRotator::ZeroRotator;
	if (!GetViewCameraPose(CameraLocation, CameraRotation))
	{
		return;
	}

	// 只有本轮锁定了真实纸面位姿才有意义（单目面板兜底时不做朝向判定）
	if (!bPaperPoseLocked || !PendingSolution.bSuccess)
	{
		return;
	}

	const FVector PaperCenter = PendingSolution.PaperWorld.GetLocation();
	const FVector ToPaper = PaperCenter - CameraLocation;
	const float Distance = ToPaper.Size();
	const FVector Normal = PendingSolution.PlaneNormalWorld.GetSafeNormal();
	if (Distance < 1.0f || Normal.IsNearlyZero())
	{
		return;
	}

	// 视线与纸面法线的夹角余弦：1 = 正对，越小越斜
	bHasViewQuality = true;
	ViewCos = FMath::Abs(FVector::DotProduct(ToPaper / Distance, Normal));
	ViewDistanceCm = Distance;
}

// ======================================================================
// 日志
// ======================================================================

void ACalliCameraTestActor::UpdateStatusLog(float DeltaSeconds)
{
	if (StatusLogIntervalSeconds <= 0.0f || !LeftPicoEye.bCapturing)
	{
		return;
	}

	StatusLogElapsedSeconds += DeltaSeconds;
	if (StatusLogElapsedSeconds < StatusLogIntervalSeconds)
	{
		return;
	}

	StatusLogElapsedSeconds = 0.0f;
	LogEyeStatus(TEXT("左目"), LeftCapture);
}

void ACalliCameraTestActor::LogEyeStatus(const FString& Tag, const FCalliEyeCapture& Capture)
{
	if (!Capture.bValid)
	{
		return;
	}

	const FQuat Orientation = Capture.Rotation;

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] %s：世界位姿 P=(%.2f, %.2f, %.2f) Q=(%.3f, %.3f, %.3f, %.3f)，焦距=(%.2f, %.2f)"),
		*Tag,
		Capture.Position.X, Capture.Position.Y, Capture.Position.Z,
		Orientation.X, Orientation.Y, Orientation.Z, Orientation.W,
		Capture.FocalLength.X, Capture.FocalLength.Y);
}

void ACalliCameraTestActor::LogIntrinsics(const FString& Tag, const FPICOCameraIntrinsics& Intrinsics)
{
	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] %s内参：焦距=(%.2f, %.2f) 主点=(%.2f, %.2f) FOV=(%.2f, %.2f) 度"),
		*Tag,
		Intrinsics.FocalLength.X, Intrinsics.FocalLength.Y,
		Intrinsics.PrincipalPoint.X, Intrinsics.PrincipalPoint.Y,
		Intrinsics.FOV.X, Intrinsics.FOV.Y);
}

void ACalliCameraTestActor::LogSupportedResolutions()
{
	const auto LogOne = [this](int64 CameraId, const TCHAR* Label)
	{
		if (CameraId < 0)
		{
			return;
		}
		FPICOCameraSupportedResolutions Supported;
		if (!UPICOCameraFunctionLibrary::GetSupportedResolutions(CameraId, Supported))
		{
			return;
		}
		TArray<FString> Items;
		Items.Reserve(Supported.Resolutions.Num());
		for (const FIntPoint& Res : Supported.Resolutions)
		{
			Items.Add(FString::Printf(TEXT("%d×%d"), Res.X, Res.Y));
		}
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] %s支持分辨率（%d 个）：%s"),
			Label, Supported.Resolutions.Num(), *FString::Join(Items, TEXT("，")));
	};

	LogOne(LeftPicoEye.CameraId, TEXT("左目"));
	LogOne(RightPicoEye.CameraId, TEXT("右目"));
}

bool ACalliCameraTestActor::GetViewCameraPose(FVector& OutLocation, FRotator& OutRotation) const
{
	APlayerController* PC = GetWorld() ? GetWorld()->GetFirstPlayerController() : nullptr;
	if (!PC || !PC->PlayerCameraManager)
	{
		return false;
	}

	OutLocation = PC->PlayerCameraManager->GetCameraLocation();
	OutRotation = PC->PlayerCameraManager->GetCameraRotation();
	return true;
}

// ======================================================================
// 12 注视触发 + 识别圈倒计时
// ======================================================================

bool ACalliCameraTestActor::GetHeadPose(FVector& OutPos, FQuat& OutRot) const
{
	FVector Location = FVector::ZeroVector;
	FRotator Rotation = FRotator::ZeroRotator;
	if (!GetViewCameraPose(Location, Rotation))
	{
		return false;
	}

	OutPos = Location;
	OutRot = Rotation.Quaternion();
	return true;
}

bool ACalliCameraTestActor::ComputeGazeTargetWorld(FVector& OutTarget) const
{
	FVector GazeOrigin = FVector::ZeroVector;
	FVector GazeDir = FVector::ZeroVector;
	if (!GetGazeRay(GazeOrigin, GazeDir))
	{
		return false;
	}

	// 没有纸面缓存时不知道纸在哪：先取眼前 50cm 当临时目标
	OutTarget = GazeOrigin + GazeDir * 50.0f;
	if (!bCachedPaperValid)
	{
		return true;
	}

	const FVector PlanePoint = CachedPaper.PaperWorld.GetLocation();
	const FVector PlaneNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
	const float Denom = FVector::DotProduct(GazeDir, PlaneNormal);
	if (!PlaneNormal.IsNearlyZero() && FMath::Abs(Denom) > 0.05f)
	{
		const float RayT = FVector::DotProduct(PlanePoint - GazeOrigin, PlaneNormal) / Denom;
		if (RayT > 12.0f && RayT < 150.0f)
		{
			OutTarget = GazeOrigin + GazeDir * RayT;
		}
	}
	return true;
}

void ACalliCameraTestActor::UpdateAutoCalibration(float DeltaSeconds)
{
	if (!bAutoCalibratePaper)
	{
		return;
	}

	PaperSearchCooldownSeconds = FMath::Max(0.0f, PaperSearchCooldownSeconds - DeltaSeconds);

	// 会话中 / 识别圈等待中 / 手持或命中字迹 / 正在抓帧求解：都不要插队。
	// 注意：生成后的 5 秒「禁止识别字迹」不拦纸面位姿标定 —— 位姿标定只更新纸在哪，
	// 不会生成字；否则玩家生成完马上转头看另一张纸，纸面会 5 秒不更新，看起来像又坏了。
	if (bPointerSessionActive
		|| bConfirmActive
		|| IsRecognitionSuppressed()
		|| bCalibrationOnly || bBusy || bReadbackPending || ScanPhase != ECalliScanPhase::Idle)
	{
		PaperSearchOutElapsedSeconds = 0.0f;
		PaperSearchStableSeconds = 0.0f;
		return;
	}

	AutoCalibrateElapsedSeconds += DeltaSeconds;

	// 认纸/纸面求解一律用头部正前方：眼动会微跳、会丢，用它判「稳不稳/有没有离开纸/换没换视角」
	// 会让求解永远不收敛（这也是眼动模式下整条链路跑不通的根因）。
	FVector GazeOrigin = FVector::ZeroVector;
	FVector GazeDir = FVector::ZeroVector;
	const bool bHaveGazeRay = GetHeadRay(GazeOrigin, GazeDir);

	FVector GazeTarget = FVector::ZeroVector;
	if (ComputeGazeTargetWorld(GazeTarget))
	{
		PointerShotWorldLocation = GazeTarget;
	}

	// ---- 判断「现在的注视点是不是已经离开当前这张纸」----
	// 离开 = 射线和已知纸面平面的交点跑到纸外（或射线几乎和纸面平行）。
	// 这是「换一张纸就重新认纸」的唯一判据：不维护纸张登记表，当前纸永远只有一张。
	bool bOutsidePaper = false;
	if (bCachedPaperValid && bHaveGazeRay)
	{
		// 视线方向稳定：相邻两帧夹角小于阈值才累计，扫视途中不发起搜索。
		// 先算它：后面无论射线打不打得中平面，都需要这个稳定度。
		const float StableCos = FMath::Cos(FMath::DegreesToRadians(8.0f));
		if (!PaperSearchLastDir.IsNearlyZero()
			&& FVector::DotProduct(PaperSearchLastDir, GazeDir) >= StableCos)
		{
			PaperSearchStableSeconds += DeltaSeconds;
		}
		else
		{
			PaperSearchStableSeconds = 0.0f;
		}
		PaperSearchLastDir = GazeDir;

		const FVector PlaneNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
		const float Denom = FVector::DotProduct(GazeDir, PlaneNormal);
		if (!PlaneNormal.IsNearlyZero() && FMath::Abs(Denom) > 0.05f)
		{
			const float RayT = FVector::DotProduct(
				CachedPaper.PaperWorld.GetLocation() - GazeOrigin, PlaneNormal) / Denom;
			if (RayT > 12.0f && RayT < 150.0f)
			{
				const FVector Hit = GazeOrigin + GazeDir * RayT;
				const FVector Local = CachedPaper.PaperWorld.InverseTransformPosition(Hit);
				const float HalfWCm = 0.5f * (CachedPaper.PaperWidthCm > 0.0f
					? CachedPaper.PaperWidthCm
					: CachedPaper.RectifiedWidth * CachedPaper.MmPerPixel * 0.1f);
				const float HalfHCm = 0.5f * (CachedPaper.PaperHeightCm > 0.0f
					? CachedPaper.PaperHeightCm
					: CachedPaper.RectifiedHeight * CachedPaper.MmPerPixel * 0.1f);
				bOutsidePaper = FMath::Abs(Local.Y) > HalfWCm + PaperSearchMarginCm
					|| FMath::Abs(Local.Z) > HalfHCm + PaperSearchMarginCm;
			}
			else
			{
				// 射线打不到这张纸所在的平面（几乎平行）= 肯定没在看这张纸
				bOutsidePaper = true;
			}
		}
		else
		{
			bOutsidePaper = true;
		}
	}

	// ---- 视角变化：方向转了多少度 ----
	bool bViewChanged = false;
	if (bCachedPaperValid && bHaveGazeRay && !PaperSolvedGazeDir.IsNearlyZero())
	{
		const float CosAngle = FMath::Clamp(
			static_cast<float>(FVector::DotProduct(GazeDir, PaperSolvedGazeDir)), -1.0f, 1.0f);
		const float DeltaDegrees = FMath::RadiansToDegrees(FMath::Acos(CosAngle));
		bViewChanged = DeltaDegrees > PaperViewChangeDegrees;
	}

	// 看墙/看地板离开过纸面：记一个标记，看回纸面时强制重识别一次。
	// 否则视线碰巧转回原来的方向（夹角 < PaperViewChangeDegrees）时不会触发，
	// 玩家会觉得「看回来也不认纸」；顺便把看墙期间拉长的失败退避清掉，避免干等 8~16 秒。
	bool bReturnedToPaper = false;
	if (bOutsidePaper)
	{
		if (PaperSearchOutElapsedSeconds >= PaperSearchHoldSeconds)
		{
			bPaperLeftSinceSolve = true;
		}
	}
	else if (bCachedPaperValid && bPaperLeftSinceSolve)
	{
		bPaperLeftSinceSolve = false;
		bReturnedToPaper = true;
		PaperSearchBackoffSeconds = FMath::Max(0.2f, PaperSearchIntervalSeconds);
		PaperSearchCooldownSeconds = 0.0f;
	}

	// 退避只针对「一直盯着同一块没纸的地方」：视线换到别的方向（换一张纸、桌面↔墙面）
	// 就立刻清零，否则要带着看墙时的 8 秒退避干等，换纸后迟迟不认。
	if (bHaveGazeRay && !PaperSearchFailDir.IsNearlyZero())
	{
		const float FailCos = FMath::Cos(FMath::DegreesToRadians(PaperViewChangeDegrees));
		if (FVector::DotProduct(GazeDir, PaperSearchFailDir) < FailCos)
		{
			PaperSearchBackoffSeconds = FMath::Max(0.2f, PaperSearchIntervalSeconds);
			PaperSearchCooldownSeconds = 0.0f;
			PaperSearchFailDir = FVector::ZeroVector;
		}
	}

	// 「需要重新认纸」的累计时间：离开纸面或换了视角，任意一条成立就累计，
	// 同一帧只计一次（两者同时成立时不能翻倍）；两条都不成立才清零。
	// 注意：不要在这里清 PaperSearchStableSeconds / PaperSearchLastDir，
	// 视角变化触发也依赖它们，而在纸面上方转头时 bOutsidePaper 一直是 false。
	const bool bNeedNewPaper = bOutsidePaper || bViewChanged || bReturnedToPaper;
	if (bNeedNewPaper)
	{
		PaperSearchOutElapsedSeconds += DeltaSeconds;
	}
	else
	{
		PaperSearchOutElapsedSeconds = 0.0f;
	}

	// ---- 什么时候发一次求解 ----
	bool bDoSolve = false;
	if (!bCachedPaperValid)
	{
		// 还没有任何纸面：按固定间隔重试
		bDoSolve = AutoCalibrateElapsedSeconds >= AutoCalibrateIntervalSeconds;
	}
	else if (bNeedNewPaper)
	{
		// 视线换了方向 / 离开了当前纸：稳定看了一会儿、且冷却结束 → 在现在看的地方重新识别。
		// 看回纸面时 PaperSearchOutElapsedSeconds 刚被清零，只要求「视线稳定」。
		const bool bHoldReady = bReturnedToPaper
			? (PaperSearchStableSeconds >= PaperSearchHoldSeconds)
			: (PaperSearchOutElapsedSeconds >= PaperSearchHoldSeconds
				&& PaperSearchStableSeconds >= PaperSearchHoldSeconds);
		bDoSolve = bHoldReady && PaperSearchCooldownSeconds <= 0.0f;
	}
	else
	{
		// 视角没变：沿用原来的周期刷新（纸面位姿缓慢漂移）
		bDoSolve = AutoCalibrateElapsedSeconds >= PaperPoseRefreshSeconds;
	}

	if (!bDoSolve)
	{
		return;
	}

	AutoCalibrateElapsedSeconds = 0.0f;
	PaperSearchOutElapsedSeconds = 0.0f;
	PaperSearchStableSeconds = 0.0f;
	// 只有「离开纸面 / 换了视角」才需要冷却/退避；纸上的周期刷新由 AutoCalibrateElapsedSeconds 控制，
	// 不能把冷却也设成 6 秒，否则刚刷新完就转头换纸会被拖住。
	PaperSearchCooldownSeconds = bNeedNewPaper
		? FMath::Max(PaperSearchIntervalSeconds, PaperSearchBackoffSeconds)
		: 0.0f;

	// 相机必须已经在出图（BP 调过 StartCamera）；C++ 不再自动启动相机
	if (!LeftPicoEye.bCapturing && !RightPicoEye.bCapturing)
	{
		return;
	}

	bCalibrationOnly = true;
	RequestScan(bNeedNewPaper ? TEXT("纸面重识别") : TEXT("纸面自动标定"));
	if (bBusy)
	{
		ScanPhase = ECalliScanPhase::Capturing;
	}
	// 相机刚启动的情况：RequestScan 只是排了预热定时器，那次抓帧同样按标定处理

	if (bNeedNewPaper)
	{
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] %s（稳定 %.1f 秒），在注视方向重新识别纸面；失败退避 %.1f 秒"),
			bOutsidePaper ? TEXT("注视点已离开当前纸面")
				: (bReturnedToPaper ? TEXT("已看回纸面") : TEXT("视角已明显改变")),
			PaperSearchHoldSeconds, PaperSearchCooldownSeconds);
	}
}

void ACalliCameraTestActor::BuildGazeReticleMesh()
{
	if (!GazeReticleMesh)
	{
		return;
	}

	TArray<FVector> Verts;
	TArray<int32> Tris;
	TArray<FVector> Normals;
	TArray<FLinearColor> Colors;

	// 组件局部：X = 纸面法线（很薄），Y = 纸面右，Z = 纸面上；一个十字
	const float Half = 0.5f * GazeReticleSizeCm;
	const float Thick = FMath::Clamp(GazeReticleSizeCm * 0.10f, 0.03f, 0.16f);
	const float Skin = 0.03f;

	AppendBox(Verts, Tris, Normals, Colors,
		FVector(-Skin, -Half, -Thick * 0.5f), FVector(Skin, Half, Thick * 0.5f), FLinearColor::White);
	AppendBox(Verts, Tris, Normals, Colors,
		FVector(-Skin, -Thick * 0.5f, -Half), FVector(Skin, Thick * 0.5f, Half), FLinearColor::White);

	GazeReticleMesh->ClearAllMeshSections();
	GazeReticleMesh->CreateMeshSection_LinearColor(0, Verts, Tris, Normals,
		TArray<FVector2D>(), Colors, TArray<FProcMeshTangent>(), false);
	if (GazeReticleMID)
	{
		GazeReticleMesh->SetMaterial(0, GazeReticleMID);
	}
}

void ACalliCameraTestActor::UpdateGazeReticle(float DeltaSeconds)
{
	// 手持字迹 / 比对中 / 指尖 hit：准星淡出并停止识别；
	// 其余情况只要纸面有效就一直显示（识别圈出现时也保留，方便判断自己是否还在圈里）。
	// 眼动数据不可信时也隐藏准星：这是「现在没在跟踪」的视觉提示
	const bool bWanted = bShowGazeReticle && bCachedPaperValid && !IsRecognitionSuppressed()
		&& IsEyeGazeTrusted();
	ReticleAlpha = FMath::FInterpTo(ReticleAlpha, bWanted ? 1.0f : 0.0f, DeltaSeconds, 8.0f);

	FVector ReticlePoint = FVector::ZeroVector;
	bool bHavePoint = false;

	if (bWanted && bPointerSessionActive)
	{
		// 扫描中：准星钉在冻结的目标点上，顺便当「目标已锁定」的视觉反馈
		ReticlePoint = PointerShotWorldLocation;
		bHavePoint = true;
	}
	else if (bWanted)
	{
		FVector GazeOrigin = FVector::ZeroVector;
		FVector GazeDir = FVector::ZeroVector;
		if (GetGazeRay(GazeOrigin, GazeDir))
		{
			const FVector PlanePoint = CachedPaper.PaperWorld.GetLocation();
			const FVector PlaneNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
			const float Denom = FVector::DotProduct(GazeDir, PlaneNormal);
			if (!PlaneNormal.IsNearlyZero() && FMath::Abs(Denom) > 0.05f)
			{
				const float RayT = FVector::DotProduct(PlanePoint - GazeOrigin, PlaneNormal) / Denom;
				if (RayT > 8.0f && RayT < 150.0f)
				{
					const FVector Hit = GazeOrigin + GazeDir * RayT;
					// 坐姿/站姿的头部射线都比真实视线偏上，统一往下挪 GazeAimOffsetDownCm
					const FVector AimPoint = ApplyGazeAimOffsetDown(Hit, PlaneNormal);
					// 只在纸面附近显示：看墙/地板时准星应该消失，而不是飘在空处
					const FVector LocalHit = CachedPaper.PaperWorld.InverseTransformPosition(AimPoint);
					const float HalfWCm = 0.5f * CachedPaper.RectifiedWidth * CachedPaper.MmPerPixel * 0.1f;
					const float HalfHCm = 0.5f * CachedPaper.RectifiedHeight * CachedPaper.MmPerPixel * 0.1f;
					// 只在纸面（含一点余量）上显示：余量原来给 15cm，视线扫到纸外时准星还贴在
					// 纸面所在平面的延长线上，看起来就是「离纸几厘米飘着」。
					if (FMath::Abs(LocalHit.Y) <= HalfWCm + GazeReticlePaperMarginCm
						&& FMath::Abs(LocalHit.Z) <= HalfHCm + GazeReticlePaperMarginCm)
					{
						ReticlePoint = AimPoint;
						bHavePoint = true;
					}
				}
			}
		}
	}

	if (!bHavePoint)
	{
		if (GazeReticleMesh)
		{
			if (ReticleAlpha <= 0.01f)
			{
				GazeReticleMesh->SetVisibility(false);
			}
			else if (GazeReticleMID)
			{
				// 淡出过程保持最后的位置，只把透明度收掉
				FLinearColor FadeColor = GazeReticleColor;
				FadeColor.A *= ReticleAlpha;
				GazeReticleMID->SetVectorParameterValue(TEXT("Color"), FadeColor);
				GazeReticleMID->SetScalarParameterValue(TEXT("Opacity"), FadeColor.A);
			}
		}
		if (GazeReticleNiagara)
		{
			// 与 Quest3 版一致：只隐藏，不停粒子、不重启。
			// 组件全程只有一个，位置每帧都在更新，重新出现时就在当前视角该在的地方。
			GazeReticleNiagara->SetVisibility(false);
		}
		return;
	}

	const bool bUseNiagaraReticle = GazeReticleNiagaraSystem != nullptr;

	// 贴在纸面上、朝观者抬 1.3cm（0.3 基准 + 1.5 - 0.5 用户回调），避免和纸/扫描面板 z-fighting；
	// 再用 EffectSurfaceOffsetCm 做整体微调（只影响准星/识别圈这两个特效，不动纸面几何）
	const FTransform PaperXf = CachedPaper.PaperWorld;
	const FVector NormalTowardViewer = -PaperXf.GetUnitAxis(EAxis::X);
	const FVector ReticleWorldLocation = ReticlePoint
		+ NormalTowardViewer * (1.3f + EffectSurfaceOffsetCm);

	if (bUseNiagaraReticle)
	{
		// 指定了粒子系统：原来的十字网格不显示，只在准星位置跑粒子
		if (GazeReticleMesh)
		{
			GazeReticleMesh->SetVisibility(false);
		}

		if (!GazeReticleNiagara)
		{
			GazeReticleNiagara = NewObject<UNiagaraComponent>(this, TEXT("CalliGazeReticleNiagara"));
			GazeReticleNiagara->SetMobility(EComponentMobility::Movable);
			GazeReticleNiagara->SetAsset(GazeReticleNiagaraSystem);
			GazeReticleNiagara->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			GazeReticleNiagara->SetCastShadow(false);
			// 先摆好位置再注册：注册时系统会自动首播一次，在原点首播会把粒子留在原点
			GazeReticleNiagara->SetWorldLocationAndRotation(ReticleWorldLocation, PaperXf.GetRotation());
			GazeReticleNiagara->RegisterComponent();

			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 准星粒子组件已创建（只创建这一次）：世界 %s，纸面法线 %s，纸心 %s"),
				*ReticleWorldLocation.ToCompactString(),
				*CachedPaper.PlaneNormalWorld.ToCompactString(),
				*PaperXf.GetLocation().ToCompactString());
		}

		// 与 Quest3 版一致：只创建一次，之后每帧跟随位置与朝向、用显隐控制出现/消失。
		// 不重启粒子：重启会重新播放一次，观感上就是「准星闪一下/生成了第二次」。
		GazeReticleNiagara->SetWorldLocationAndRotation(ReticleWorldLocation, PaperXf.GetRotation());
		GazeReticleNiagara->SetVisibility(true);
	}
	else
	{
		if (!GazeReticleMesh)
		{
			GazeReticleMesh = NewObject<UProceduralMeshComponent>(this, TEXT("CalliGazeReticle"));
			GazeReticleMesh->SetMobility(EComponentMobility::Movable);
			GazeReticleMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			GazeReticleMesh->SetCastShadow(false);
			GazeReticleMesh->RegisterComponent();

			UMaterialInterface* ReticleMaterial = ConfirmBoxMaterial;
			if (!ReticleMaterial && ScanActor && IsValid(ScanActor))
			{
				ReticleMaterial = ScanActor->CandidateBoxMaterial;
			}
			if (!ReticleMaterial)
			{
				ReticleMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
			}
			GazeReticleMID = GazeReticleMesh->CreateDynamicMaterialInstance(0, ReticleMaterial);
			BuildGazeReticleMesh();
		}

		GazeReticleMesh->SetWorldLocationAndRotation(ReticleWorldLocation, PaperXf.GetRotation());
		GazeReticleMesh->SetVisibility(true);
	}

	// 调试：每秒一行「准星落点」。纸面内偏移相对「缓存纸心」，配合纸面明细里的
	// 「纸心 / 平面偏移」就能判断准星贴的是不是真纸（准星本身总是落在缓存平面上）。
	{
		static double LastReticleLogSeconds = -1.0;
		const double NowSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
		if (NowSeconds - LastReticleLogSeconds >= 1.0)
		{
			LastReticleLogSeconds = NowSeconds;
			const FVector LocalHit = PaperXf.InverseTransformPosition(ReticlePoint);
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 准星落点：世界 %s，缓存纸心 %s，纸面法线 %s，纸面内 右 %+.1f / 上 %+.1f cm，沿法线 %+.2f cm%s"),
				*ReticlePoint.ToCompactString(), *PaperXf.GetLocation().ToCompactString(),
				*CachedPaper.PlaneNormalWorld.ToCompactString(),
				LocalHit.Y, LocalHit.Z, LocalHit.X,
				bPointerSessionActive ? TEXT("（扫描中：钉在冻结目标点）") : TEXT(""));

			// 粒子特效「实际渲染包围盒」相对组件原点的偏移：用来判断「特效浮在纸外」
			// 到底是粒子资产自带偏移（包围盒偏离原点），还是平面/纸面坐标系不对（包围盒居中）。
			auto LogFxBounds = [&PaperXf](const TCHAR* Tag, const UNiagaraComponent* Fx)
			{
				if (!Fx || !Fx->IsRegistered())
				{
					return;
				}
				const FTransform& Xf = PaperXf;
				const FVector Delta = Fx->Bounds.Origin - Fx->GetComponentLocation();
				UE_LOG(LogCalliCam, Log,
					TEXT("[CalliCam] %s：组件 %s，包围盒中心 %s（中心-组件 沿法线 %+.2f / 右 %+.2f / 上 %+.2f cm），半径 %.1f cm"),
					Tag, *Fx->GetComponentLocation().ToCompactString(),
					*Fx->Bounds.Origin.ToCompactString(),
					FVector::DotProduct(Delta, -Xf.GetUnitAxis(EAxis::X)),
					FVector::DotProduct(Delta, Xf.GetUnitAxis(EAxis::Y)),
					FVector::DotProduct(Delta, Xf.GetUnitAxis(EAxis::Z)),
					Fx->Bounds.BoxExtent.Size());
			};
			LogFxBounds(TEXT("准星粒子包围盒"), GazeReticleNiagara);
			LogFxBounds(TEXT("识别圈粒子包围盒"), ConfirmRingNiagara);
		}
	}

	// 颜色反馈：绿 = 已在扫描，黄 = 正在计时停留（越黄越接近触发），白 = 待机
	FLinearColor Color = GazeReticleColor;
	if (bPointerSessionActive)
	{
		Color = FLinearColor(0.25f, 1.0f, 0.35f, 0.95f);
	}
	else if (GazeDwellAccum > 0.0f)
	{
		const float Progress = FMath::Clamp(GazeDwellAccum / FMath::Max(0.1f, GazeDwellSeconds), 0.0f, 1.0f);
		Color = FMath::Lerp(GazeReticleColor, FLinearColor(1.0f, 0.75f, 0.1f, 0.95f), Progress);
	}
	Color.A *= ReticleAlpha;
	if (GazeReticleMID)
	{
		GazeReticleMID->SetVectorParameterValue(TEXT("Color"), Color);
		GazeReticleMID->SetScalarParameterValue(TEXT("Opacity"), Color.A);
	}
}

void ACalliCameraTestActor::TriggerGazeHitPulse()
{
	if (GazeHitPulseSeconds <= 0.0f)
	{
		return;
	}

	GazeHitPulseRemaining = GazeHitPulseSeconds + GazeHitPulseHoldSeconds;

	// 立即推一次起始值：脉冲从 0 开始，1 秒内爬到 1，保持 0.1 秒后归零
	if (GazeReticleNiagara)
	{
		GazeReticleNiagara->SetVariableFloat(GazeHitPulseParameter, 0.0f);
	}

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 识别成功：准星命中脉冲（%s 0→1，%.2f 秒爬升，到顶保持 %.2f 秒后归零）"),
		*GazeHitPulseParameter.ToString(), GazeHitPulseSeconds, GazeHitPulseHoldSeconds);
}

void ACalliCameraTestActor::UpdateGazeHitPulse(float DeltaSeconds)
{
	if (GazeHitPulseRemaining <= 0.0f)
	{
		return;
	}

	GazeHitPulseRemaining = FMath::Max(0.0f, GazeHitPulseRemaining - DeltaSeconds);
	float Value;
	if (GazeHitPulseRemaining > 0.0f)
	{
		// 结尾 GazeHitPulseHoldSeconds 保持满值，其余时间线性爬升 0→1
		Value = (GazeHitPulseRemaining <= GazeHitPulseHoldSeconds)
			? 1.0f
			: FMath::Clamp(1.0f - (GazeHitPulseRemaining - GazeHitPulseHoldSeconds)
				/ FMath::Max(0.01f, GazeHitPulseSeconds), 0.0f, 1.0f);
	}
	else
	{
		// 保持结束：推一次 0，之后 early return 不再推送，脉冲归零收尾
		Value = 0.0f;
	}

	// 组件可能还没创建（准星未显示过）：下一帧创建后这里会继续补推
	if (GazeReticleNiagara)
	{
		// 浮点 User 参数不存在时 SetVariableFloat 是 no-op，老资产不受影响
		GazeReticleNiagara->SetVariableFloat(GazeHitPulseParameter, Value);
	}
}

FVector ACalliCameraTestActor::ApplyGazeAimOffsetDown(const FVector& HitOnPlane,
	const FVector& PlaneNormal) const
{
	if (FMath::IsNearlyZero(GazeAimOffsetDownCm, 0.01f) || HitOnPlane.IsNearlyZero())
	{
		return HitOnPlane;
	}

	// 只在头部正前方模式下偏移：眼动的射线本身就是真实注视点，没有「头没低到位」的偏差。
	// 所有调用点（准星/停留/扫描重投影/识别圈/提示词）自动跟着这个门槛切换。
	if (GazeSource != ECalliGazeSource::HeadCenter)
	{
		return HitOnPlane;
	}

	const FVector Normal = PlaneNormal.GetSafeNormal();
	if (Normal.IsNearlyZero())
	{
		return HitOnPlane;
	}

	FVector CameraLocation = FVector::ZeroVector;
	FRotator CameraRotation = FRotator::ZeroRotator;
	const bool bHaveCamera = GetViewCameraPose(CameraLocation, CameraRotation);

	// 视野下方 = 相机 Up 在纸面上的投影取负：平放纸时指向「靠观者这一侧」，贴墙时指向墙下方。
	// 与提示词正向用的是同一套算法（见 UpdateHintActor 里的 UpOnPaper）。
	FVector DownOnPlane = FVector::ZeroVector;
	if (bHaveCamera)
	{
		const FVector CameraUpWorld = FRotationMatrix(CameraRotation).GetUnitAxis(EAxis::Z);
		DownOnPlane = -CameraUpWorld + Normal * FVector::DotProduct(CameraUpWorld, Normal);
	}
	if (DownOnPlane.SizeSquared() < 1.0e-3f && bHaveCamera)
	{
		// 极端角度（相机 up 几乎与纸面垂直）：退回「从落点指向观者」在纸面内的分量
		const FVector ToViewer = CameraLocation - HitOnPlane;
		DownOnPlane = ToViewer - Normal * FVector::DotProduct(ToViewer, Normal);
	}
	if (DownOnPlane.SizeSquared() < 1.0e-3f)
	{
		return HitOnPlane;
	}

	return HitOnPlane + DownOnPlane.GetSafeNormal() * GazeAimOffsetDownCm;
}

bool ACalliCameraTestActor::GetHeadRay(FVector& OutOrigin, FVector& OutDir) const
{
	FVector HeadPos = FVector::ZeroVector;
	FQuat HeadRot = FQuat::Identity;
	if (!GetHeadPose(HeadPos, HeadRot))
	{
		return false;
	}

	// 射线从「眼睛」出发，而不是头心：HMD 位姿原点在两眼中点，眼睛在它前方约 2~3cm、略低一点。
	// 注意前向分量本身沿射线，不改变交点；真正挪动落点的是垂直/横向分量（低头看纸时会差几毫米到一厘米）。
	const FVector EyeOffset = HeadRot.RotateVector(
		FVector(EyeForwardOffsetCm, 0.0f, EyeVerticalOffsetCm));
	OutOrigin = HeadPos + EyeOffset;
	OutDir = HeadRot.GetForwardVector();
	return true;
}

bool ACalliCameraTestActor::GetGazeRay(FVector& OutOrigin, FVector& OutDir) const
{
	// 基础射线永远是头部正前方：非眼动模式、眼动未就绪、眼动数据丢失时都用它。
	if (!GetHeadRay(OutOrigin, OutDir))
	{
		return false;
	}

	if (GazeSource != ECalliGazeSource::EyeTracking)
	{
		return true;
	}

	// 眼动可用：直接用眼动原点/平滑后的眼动方向。
	// 眼动只决定「准星落在纸上哪一点、裁哪个字」；纸面求解/认纸走 GetHeadRay，不受这里影响。
	if (bEyeTrackingReady && bEyeGazeFrameValid)
	{
		const FVector SmoothedDir = EyeGazeSmoothedDirection.GetSafeNormal();
		if (!SmoothedDir.IsNearlyZero())
		{
			OutOrigin = EyeGazeOrigin;
			OutDir = SmoothedDir;
		}
	}
	return true;
}

void ACalliCameraTestActor::UpdateGazeDwell(float DeltaSeconds)
{
	if (!bAutoGazeScan)
	{
		GazeDwellAccum = 0.0f;
		return;
	}

	// 掌中菜单的实时识别总开关关闭：不累计注视停留，也不发起新识别
	if (!IsRealtimeRecognitionAllowed())
	{
		GazeDwellAccum = 0.0f;
		return;
	}

	// 眼动模式：数据不可信（眨眼/遮挡/低置信度超过宽限）时暂停注视触发，
	// 准星也会隐藏（UpdateGazeReticle），玩家能看出「现在没在跟踪」。
	if (!IsEyeGazeTrusted())
	{
		GazeDwellAccum = 0.0f;
		return;
	}
	const float ActiveDwellRadiusCm = (GazeSource == ECalliGazeSource::EyeTracking)
		? EyeGazeDwellRadiusCm
		: GazeDwellRadiusCm;

	// 会话进行中、识别圈等待中、手持/比对/hit、冷却、后台标定/刷新中、正在读回/求解：
	// 都不累计新一轮停留
	if (bPointerSessionActive || bConfirmActive || IsRecognitionSuppressed()
		|| ConfirmCooldownRemaining > 0.0f || bCalibrationOnly
		|| ScanPhase != ECalliScanPhase::Idle || bBusy || bReadbackPending)
	{
		return;
	}

	// 还没有任何一次成功的解算（后台标定还没成功）：投不出注视点。
	// 自动标定在 UpdateAutoCalibration 里周期性重试，不需要玩家做任何操作。
	if (!bCachedPaperValid)
	{
		GazeDwellAccum = 0.0f;
		return;
	}

	FVector GazeOrigin = FVector::ZeroVector;
	FVector GazeDir = FVector::ZeroVector;
	if (!GetGazeRay(GazeOrigin, GazeDir))
	{
		GazeDwellAccum = 0.0f;
		return;
	}

	const FVector PlanePoint = CachedPaper.PaperWorld.GetLocation();
	const FVector PlaneNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
	if (PlaneNormal.IsNearlyZero())
	{
		GazeDwellAccum = 0.0f;
		return;
	}

	// 射线与纸面平面求交
	const float Denom = FVector::DotProduct(GazeDir, PlaneNormal);
	if (FMath::Abs(Denom) < 0.05f)
	{
		GazeDwellAccum = 0.0f;
		return;
	}
	const float RayT = FVector::DotProduct(PlanePoint - GazeOrigin, PlaneNormal) / Denom;
	if (RayT < 12.0f || RayT > 150.0f)
	{
		// 太近（贴着脸）或太远（看着墙/地板）：不是在看纸
		GazeDwellAccum = 0.0f;
		return;
	}

	// 命中点沿「视野下方」挪 GazeAimOffsetDownCm：准星、停留点、扫描 ROI 用的是同一个点，
	// 坐姿下本来就是「准星该在哪里」的地方，不再因为头部射线偏上而落不到字上
	const FVector AimHit = ApplyGazeAimOffsetDown(GazeOrigin + GazeDir * RayT, PlaneNormal);

	// 平面是无限大的：必须限制在最近一次扫描覆盖的纸面范围（余量见 GazeDwellPaperMarginCm），
	// 否则抬头看墙、低头看地板、或者看纸旁边的平板，都会在平面延长线上「命中纸面」。
	const FVector LocalHit = CachedPaper.PaperWorld.InverseTransformPosition(AimHit);
	const float HalfWCm = 0.5f * CachedPaper.RectifiedWidth * CachedPaper.MmPerPixel * 0.1f;
	const float HalfHCm = 0.5f * CachedPaper.RectifiedHeight * CachedPaper.MmPerPixel * 0.1f;
	if (FMath::Abs(LocalHit.Y) > HalfWCm + GazeDwellPaperMarginCm
		|| FMath::Abs(LocalHit.Z) > HalfHCm + GazeDwellPaperMarginCm)
	{
		// 原来这里余量写死 15cm：纸旁边 15cm 内的桌面/平板都会被当成「在看纸」，
		// 于是空白处也会起倒计时（真机录屏 1:11 就是点在平板上）。
		static double LastOutOfPaperLogSeconds = -1.0;
		const double NowSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
		if (NowSeconds - LastOutOfPaperLogSeconds >= 2.0)
		{
			LastOutOfPaperLogSeconds = NowSeconds;
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 停留点已在纸面外 %.1f / %.1f cm（纸面允许 %.1f / %.1f cm），不计时"),
				FMath::Abs(LocalHit.Y), FMath::Abs(LocalHit.Z),
				HalfWCm + GazeDwellPaperMarginCm, HalfHCm + GazeDwellPaperMarginCm);
		}
		GazeDwellAccum = 0.0f;
		return;
	}

	// 上一轮刚结束：必须先真的移开视线（离开停留半径 2 倍）才允许再次触发，
	// 否则玩家生成完一个字后还盯着同一个地方，2 秒后又被自动扫一遍。
	if (bGazeAwaitingRearm)
	{
		if ((AimHit - GazeDwellWorld).Size() <= ActiveDwellRadiusCm * 2.0f)
		{
			return;
		}
		bGazeAwaitingRearm = false;
		GazeDwellAccum = 0.0f;
	}

	// 停留点漂移超过半径 → 重新计时：扫视途中顺手扫过一眼不算注视
	if ((AimHit - GazeDwellWorld).Size() > ActiveDwellRadiusCm)
	{
		GazeDwellWorld = AimHit;
		GazeDwellAccum = 0.0f;
	}

	GazeDwellAccum += DeltaSeconds;
	if (GazeDwellAccum >= GazeDwellSeconds)
	{
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 注视停留 %.1f 秒（纸面世界点 %s），自动开始扫描"),
			GazeDwellAccum, *AimHit.ToCompactString());
		BeginPointerShotAt(AimHit, true);
	}
}

bool ACalliCameraTestActor::HeadMovedBeyondThreshold() const
{
	// 眼动模式：眼睛看纸时头本来就会微动，用「头动」取消是错的；
	// 改成看「注视点是否已经离开触发时冻结的目标」。
	if (GazeSource == ECalliGazeSource::EyeTracking)
	{
		return GazeDriftedBeyondThreshold();
	}

	if (!bGazeShotHeadValid)
	{
		return false;
	}

	FVector HeadPos = FVector::ZeroVector;
	FQuat HeadRot = FQuat::Identity;
	if (!GetHeadPose(HeadPos, HeadRot))
	{
		return false;
	}

	if ((HeadPos - GazeShotHeadPos).Size() > GazeCancelMoveCm)
	{
		return true;
	}

	const float TurnDegrees = FMath::RadiansToDegrees(HeadRot.AngularDistance(GazeShotHeadRot));
	return TurnDegrees > GazeCancelTurnDeg;
}

bool ACalliCameraTestActor::GazeDriftedBeyondThreshold() const
{
	// 眼动数据丢失时不判漂移：玩家可能只是眨眼，不能因此取消扫描
	if (!IsEyeGazeTrusted() || !bCachedPaperValid)
	{
		return false;
	}
	if (GazeShotTargetWorld.IsNearlyZero())
	{
		return false;
	}

	FVector GazeOrigin = FVector::ZeroVector;
	FVector GazeDir = FVector::ZeroVector;
	if (!GetGazeRay(GazeOrigin, GazeDir))
	{
		return false;
	}

	const FVector PlanePoint = CachedPaper.PaperWorld.GetLocation();
	const FVector PlaneNormal = CachedPaper.PlaneNormalWorld.GetSafeNormal();
	if (PlaneNormal.IsNearlyZero())
	{
		return false;
	}

	const float Denom = FVector::DotProduct(GazeDir, PlaneNormal);
	if (FMath::Abs(Denom) < 0.05f)
	{
		// 视线几乎和纸面平行 = 已经看走了
		return true;
	}
	const float RayT = FVector::DotProduct(PlanePoint - GazeOrigin, PlaneNormal) / Denom;
	if (RayT < 5.0f || RayT > 300.0f)
	{
		return true;
	}

	const FVector Hit = GazeOrigin + GazeDir * RayT;
	return (Hit - GazeShotTargetWorld).Size() > EyeGazeCancelDriftCm;
}

void ACalliCameraTestActor::EnsurePicoEyeTracking(float DeltaSeconds)
{
	if (GazeSource != ECalliGazeSource::EyeTracking)
	{
		return;
	}

	if (bEyeTrackingReady)
	{
		if (UMovementFunctionLibraryPICO::IsEyeTrackingRunningPICO())
		{
			return;
		}
		bEyeTrackingReady = false;
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] 眼动追踪已停止，尝试重新启动"));
	}

	EyeTrackingRetryRemaining -= DeltaSeconds;
	if (EyeTrackingRetryRemaining > 0.0f)
	{
		return;
	}
	EyeTrackingRetryRemaining = 2.0f;

	bool bSupported = false;
	const bool bQueryOk = UMovementFunctionLibraryPICO::IsEyeTrackerSupportedPICO(bSupported);
	if (!bQueryOk || !bSupported)
	{
		if (!bEyeTrackingWarned)
		{
			bEyeTrackingWarned = true;
			UE_LOG(LogCalliCam, Warning,
				TEXT("[CalliCam] 本机不支持眼动追踪；注视触发暂停（纸面标定等内部计算退回头部正前方）"));
		}
		return;
	}

	if (UMovementFunctionLibraryPICO::StartEyeTrackingPICO())
	{
		bEyeTrackingReady = true;
		bEyeTrackingWarned = false;
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 眼动追踪已启动"));
	}
	else if (!bEyeTrackingWarned)
	{
		bEyeTrackingWarned = true;
		UE_LOG(LogCalliCam, Warning, TEXT("[CalliCam] StartEyeTrackingPICO 失败，2 秒后重试"));
	}
}

void ACalliCameraTestActor::UpdateEyeGaze(float DeltaSeconds)
{
	bEyeGazeFrameValid = false;

	if (GazeSource != ECalliGazeSource::EyeTracking || !bEyeTrackingReady)
	{
		bEyeGazeSmoothedValid = false;
		return;
	}

	FEyeDataPICO LeftEye;
	FEyeDataPICO RightEye;
	bool bDepthValid = false;
	float DepthConfidence = 0.0f;
	float Depth = 0.0f;
	FEyeTrackerGazeData GazeData;
	const bool bDataOk = UMovementFunctionLibraryPICO::GetEyeTrackingDataPICO(
		LeftEye, RightEye, bDepthValid, DepthConfidence, Depth,
		/*QueryGazeData=*/true, GazeData);

	const FVector RawDirection = GazeData.GazeDirection.GetSafeNormal();
	const bool bDirectionOk = bDataOk && !RawDirection.IsNearlyZero()
		&& !GazeData.GazeOrigin.ContainsNaN();
	const bool bConfidenceOk = GazeData.ConfidenceValue >= EyeGazeMinConfidence;

	if (bDirectionOk && bConfidenceOk)
	{
		EyeGazeLostSeconds = 0.0f;
		EyeGazeOrigin = GazeData.GazeOrigin;
		EyeGazeDirection = RawDirection;

		if (!bEyeGazeSmoothedValid)
		{
			EyeGazeSmoothedDirection = RawDirection;
			bEyeGazeSmoothedValid = true;
		}
		else
		{
			// 帧率无关的 EMA：alpha = 1 - exp(-Rate * dt)
			const float Alpha = 1.0f - FMath::Exp(-EyeGazeSmoothingRate * FMath::Max(0.0f, DeltaSeconds));
			EyeGazeSmoothedDirection = FMath::Lerp(EyeGazeSmoothedDirection, RawDirection, Alpha)
				.GetSafeNormal();
		}
		bEyeGazeFrameValid = true;
		return;
	}

	EyeGazeLostSeconds += DeltaSeconds;

	// 短暂丢失（眨眼）：保留上一帧方向，避免停留计时被眨眼反复打断；
	// 超过宽限就彻底判为不可信，暂停注视触发并隐藏准星。
	if (EyeGazeLostSeconds <= EyeGazeLostGraceSeconds && bEyeGazeSmoothedValid)
	{
		bEyeGazeFrameValid = true;
		return;
	}
	bEyeGazeSmoothedValid = false;
}

bool ACalliCameraTestActor::IsEyeGazeTrusted() const
{
	return GazeSource != ECalliGazeSource::EyeTracking
		|| (bEyeTrackingReady && bEyeGazeFrameValid);
}

void ACalliCameraTestActor::PushEyeGazeToPaperWorld()
{
	UWorld* World = GetWorld();
	UCalliMountSubsystem* MountSubsystem = World
		? World->GetSubsystem<UCalliMountSubsystem>()
		: nullptr;
	if (!MountSubsystem)
	{
		return;
	}

	// 只有「眼动来源 + 追踪就绪 + 本帧数据可信」时才把眼动射线交给纸张/掌中菜单；
	// 其余情况喂无效值，让它们退回头部正前方（眨眼/追踪丢失时交互不会卡死）。
	const bool bEyeValid = GazeSource == ECalliGazeSource::EyeTracking
		&& bEyeTrackingReady && bEyeGazeFrameValid && bEyeGazeSmoothedValid;

	MountSubsystem->SetEyeGazeRay(
		bEyeValid ? EyeGazeOrigin : FVector::ZeroVector,
		bEyeValid ? EyeGazeSmoothedDirection : FVector::ZeroVector,
		bEyeValid);
}

// ======================================================================
// 12.5 识别圈（注视停留倒计时确认生成）
// ======================================================================


bool ACalliCameraTestActor::IsAnyGlyphGrabbedByHand() const
{
	if (!ScanActor || !IsValid(ScanActor))
	{
		return false;
	}

	auto AnyGrabbed = [this](const auto& Container) -> bool
	{
		for (const auto& Entry : Container)
		{
			UCalliGlyphComponent* Glyph = Entry.Glyph.Get();
			if (IsValid(Glyph) && ScanActor->IsGlyphBeingGrabbed(Glyph))
			{
				return true;
			}
		}
		return false;
	};

	return AnyGrabbed(RisingGlyphs) || AnyGrabbed(FloatingGlyphs) || AnyGrabbed(GlyphTouchStates);
}

bool ACalliCameraTestActor::IsRecognitionSuppressed() const
{
	if (GlyphHitSuppressRemaining > 0.0f)
	{
		return true;
	}
	return IsAnyGlyphGrabbedByHand();
}

bool ACalliCameraTestActor::IsRealtimeRecognitionAllowed() const
{
	const UWorld* World = GetWorld();
	const UCalliMountSubsystem* MountSubsystem = World
		? World->GetSubsystem<UCalliMountSubsystem>()
		: nullptr;
	if (!MountSubsystem)
	{
		// 没有纸张子系统（纯扫描测试关卡）：保持旧的始终识别行为
		return true;
	}
	return MountSubsystem->IsRealTimeRecognitionEnabled();
}


void ACalliCameraTestActor::BeginConfirmCountdown(int32 Index, const FCalliGlyphBox& Box)
{
	ACalliScanActor* Scan = (ScanActor && IsValid(ScanActor)) ? ScanActor.Get() : nullptr;
	if (!Scan || !PendingSolution.bSuccess || Scan->GetCandidateCount() <= 0)
	{
		PendingConfirmIndex = INDEX_NONE;
		FlashPointerHint(TEXT("没识别到字迹，请保持不动"), FLinearColor(1.0f, 0.8f, 0.15f), 3.0f);
		ResetScanPhaseToIdle();
		return;
	}

	PendingConfirmIndex = FMath::Clamp(Index, 0, Scan->GetCandidateCount() - 1);
	PendingConfirmBox = Box;

	// 圆环几何：中心 = 字框中心投影到纸面，半径包住整个字框
	const float CmPerPx = FMath::Max(0.001f, PendingSolution.MmPerPixel * 0.1f);
	const float GlyphWidthCm = PendingConfirmBox.Width() * CmPerPx;
	const float GlyphHeightCm = PendingConfirmBox.Height() * CmPerPx;
	const FTransform PaperXf = PendingSolution.PaperWorld;
	const FVector PaperNormalTowardViewer = -PaperXf.GetUnitAxis(EAxis::X);
	const FVector LocalCenter(
		0.0f,
		(PendingConfirmBox.CenterX() - PendingSolution.RectifiedWidth * 0.5f) * CmPerPx,
		(PendingSolution.RectifiedHeight * 0.5f - PendingConfirmBox.CenterY()) * CmPerPx);

	ConfirmRingCenter = PaperXf.TransformPosition(LocalCenter)
		+ PaperNormalTowardViewer * (1.32f + EffectSurfaceOffsetCm);
	ConfirmRingNormal = PaperNormalTowardViewer;
	ConfirmRingRight = PaperXf.GetUnitAxis(EAxis::Y);
	ConfirmRingUp = PaperXf.GetUnitAxis(EAxis::Z);
	ConfirmRingRadiusCm = 0.5f * FMath::Sqrt(GlyphWidthCm * GlyphWidthCm
		+ GlyphHeightCm * GlyphHeightCm) + 0.4f;

	bConfirmActive = true;
	bConfirmCounting = false;
	ConfirmStableElapsed = 0.0f;
	ConfirmCountdownElapsed = 0.0f;
	ConfirmGraceElapsed = 0.0f;
	ConfirmCancelFadeRemaining = 0.0f;

	// 识别成功（识别圈刚出现）→ 准星粒子播一次命中爆发
	TriggerGazeHitPulse();

	// 每圈都新建粒子组件（不复用：上一圈的飞溅可能还在播）
	if (ConfirmRingNiagaraSystem)
	{
		// ---------------- 粒子圆环 ----------------
		if (ConfirmRingMesh)
		{
			ConfirmRingMesh->SetVisibility(false);
		}
		if (ConfirmRingNiagara)
		{
			ConfirmRingNiagara->DestroyComponent();
			ConfirmRingNiagara = nullptr;
		}

		ConfirmRingNiagara = NewObject<UNiagaraComponent>(this);
		ConfirmRingNiagara->SetMobility(EComponentMobility::Movable);
		// 先关自动激活：等 User 参数（半径 / 粒子数 / 时长）都设好再开播
		ConfirmRingNiagara->SetAutoActivate(false);
		ConfirmRingNiagara->SetAsset(ConfirmRingNiagaraSystem);
		ConfirmRingNiagara->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		ConfirmRingNiagara->SetCastShadow(false);
		ConfirmRingNiagara->SetWorldLocationAndRotation(ConfirmRingCenter, PaperXf.GetRotation());
		ConfirmRingNiagara->RegisterComponent();

		// 新的一圈：按半径算粒子数（保持圆周间距恒定）
		const int32 RingParticles = FMath::Clamp(
			FMath::RoundToInt(2.0f * PI * ConfirmRingRadiusCm
				/ FMath::Max(0.05f, ConfirmRingNiagaraSpacingCm)),
			8, 256);
		ConfirmRingNiagara->SetVariableFloat(TEXT("User.MyRingRadiusCm"), ConfirmRingRadiusCm);
		ConfirmRingNiagara->SetVariableInt(TEXT("User.MyParticleCount"), RingParticles);
		// 本次确认从圈子出现算起的总时长（稳定期 + 倒计时），进度由粒子系统自行按时间算
		ConfirmRingNiagara->SetVariableFloat(TEXT("User.MyTime"),
			FMath::Max(0.01f, ConfirmStableSeconds + ConfirmCountdownSeconds));
		ConfirmRingNiagara->SetVariableBool(TEXT("User.MybCancel"), false);
		ConfirmRingNiagara->SetVisibility(true);
		ConfirmRingNiagara->Activate(true);
	}
	else
	{
		// 没配粒子系统（或运行时被清空）：回退到网格圆环
		if (!ConfirmRingMesh)
		{
			ConfirmRingMesh = NewObject<UProceduralMeshComponent>(this, TEXT("CalliConfirmRing"));
			ConfirmRingMesh->SetMobility(EComponentMobility::Movable);
			ConfirmRingMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			ConfirmRingMesh->SetCastShadow(false);
			ConfirmRingMesh->SetWorldLocationAndRotation(ConfirmRingCenter, PaperXf.GetRotation());
			ConfirmRingMesh->RegisterComponent();

			UMaterialInterface* RingMaterial = ConfirmBoxMaterial;
			if (!RingMaterial)
			{
				RingMaterial = Scan->CandidateBoxMaterial;
			}
			if (!RingMaterial)
			{
				RingMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
			}
			ConfirmRingMID = ConfirmRingMesh->CreateDynamicMaterialInstance(0, RingMaterial);
		}
		else
		{
			ConfirmRingMesh->SetWorldLocationAndRotation(ConfirmRingCenter, PaperXf.GetRotation());
		}
		ConfirmRingMesh->SetVisibility(true);
		BuildConfirmRingMesh(ConfirmRingRadiusCm, 0.0f, 1.0f);
	}

	// 开始倒计时前先结束本轮识别（不抛一次性的“点一下方框”提示）
	FinishGazeScanForConfirm();

	UE_LOG(LogCalliCam, Log,
		TEXT("[CalliCam] 识别圈出现：候选 #%d，字 %.1fx%.1f cm，圆半径 %.2f cm，稳定 %.2f 秒后开始 %.1f 秒倒计时"),
		PendingConfirmIndex, GlyphWidthCm, GlyphHeightCm, ConfirmRingRadiusCm,
		ConfirmStableSeconds, ConfirmCountdownSeconds);
}

bool ACalliCameraTestActor::IsGazeInsideConfirmRing() const
{
	if (!bConfirmActive || (!ConfirmRingMesh && !ConfirmRingNiagara))
	{
		return false;
	}

	FVector GazeOrigin = FVector::ZeroVector;
	FVector GazeDir = FVector::ZeroVector;
	if (!GetGazeRay(GazeOrigin, GazeDir))
	{
		return false;
	}

	const float Denom = FVector::DotProduct(GazeDir, ConfirmRingNormal);
	if (FMath::Abs(Denom) < 0.05f)
	{
		return false;
	}
	const float RayT = FVector::DotProduct(ConfirmRingCenter - GazeOrigin, ConfirmRingNormal) / Denom;
	if (RayT <= 0.0f || RayT > 150.0f)
	{
		return false;
	}

	const FVector Hit = GazeOrigin + GazeDir * RayT;
	// 识别圈中心在偏移后的目标点上，这里也要用同一个偏移点判定；
	// 否则原始射线和圈心差 5cm，圈半径只有几厘米，倒计时会被立刻判「准星离开」取消
	const FVector AimHit = ApplyGazeAimOffsetDown(Hit, ConfirmRingNormal);
	const FVector Rel = AimHit - ConfirmRingCenter;
	const FVector InPlane = Rel - ConfirmRingNormal * FVector::DotProduct(Rel, ConfirmRingNormal);
	return InPlane.Size() <= ConfirmRingRadiusCm;
}

void ACalliCameraTestActor::BuildConfirmRingMesh(float RadiusCm, float HiddenFraction, float Alpha)
{
	if (!ConfirmRingMesh)
	{
		return;
	}

	TArray<FVector> Verts;
	TArray<int32> Tris;
	TArray<FVector> Normals;
	TArray<FLinearColor> Colors;

	const float R = FMath::Max(0.5f, RadiusCm);
	const float Thick = FMath::Clamp(R * 0.07f, 0.05f, 0.18f);
	const float Skin = 0.02f;
	const float Hidden = FMath::Clamp(HiddenFraction, 0.0f, 1.0f);
	const FLinearColor Color(ConfirmBoxColor.R, ConfirmBoxColor.G, ConfirmBoxColor.B,
		FMath::Clamp(ConfirmBoxColor.A * Alpha, 0.0f, 1.0f));

	// 可见弧 [2π × Hidden, 2π]：进度 0 = 完整，进度 1 = 整圈消失。
	// 角度从 12 点开始、顺时针；组件局部 X = 朝向观察者，Y = 纸右，Z = 纸上。
	const int32 Segments = 96;
	const int32 FirstSeg = FMath::CeilToInt(static_cast<float>(Segments) * Hidden);
	for (int32 Seg = FirstSeg; Seg < Segments; ++Seg)
	{
		const float A0 = 2.0f * PI * static_cast<float>(Seg) / static_cast<float>(Segments);
		const float A1 = 2.0f * PI * static_cast<float>(Seg + 1) / static_cast<float>(Segments);
		// 顺时针：Y = sinθ, Z = cosθ（θ=0 在 12 点，θ=90° 在 3 点）
		const FVector2D D0(FMath::Sin(A0), FMath::Cos(A0));
		const FVector2D D1(FMath::Sin(A1), FMath::Cos(A1));

		const FVector P00(-Skin, (R - Thick * 0.5f) * D0.X, (R - Thick * 0.5f) * D0.Y);
		const FVector P01(-Skin, (R + Thick * 0.5f) * D0.X, (R + Thick * 0.5f) * D0.Y);
		const FVector P10(-Skin, (R - Thick * 0.5f) * D1.X, (R - Thick * 0.5f) * D1.Y);
		const FVector P11(-Skin, (R + Thick * 0.5f) * D1.X, (R + Thick * 0.5f) * D1.Y);

		const int32 Base = Verts.Num();
		Verts.Add(P00);
		Verts.Add(P01);
		Verts.Add(P11);
		Verts.Add(P10);
		for (int32 i = 0; i < 4; ++i)
		{
			Normals.Add(FVector::ForwardVector);
			Colors.Add(Color);
		}
		Tris.Append({ Base, Base + 1, Base + 2 });
		Tris.Append({ Base, Base + 2, Base + 3 });
		// 反面也写一遍：材质不一定双面
		Tris.Append({ Base, Base + 2, Base + 1 });
		Tris.Append({ Base, Base + 3, Base + 2 });
	}

	// 12 点方向的起点刻度：倒计时开始时能看出「从哪开始消失」
	if (Hidden < 0.999f)
	{
		const float TickHalf = FMath::Clamp(R * 0.045f, 0.04f, 0.12f);
		const float TickLen = FMath::Clamp(R * 0.16f, 0.15f, 0.45f);
		const int32 Base = Verts.Num();
		Verts.Add(FVector(-Skin, -TickHalf, R - TickLen));
		Verts.Add(FVector(-Skin, TickHalf, R - TickLen));
		Verts.Add(FVector(-Skin, TickHalf, R + TickLen));
		Verts.Add(FVector(-Skin, -TickHalf, R + TickLen));
		for (int32 i = 0; i < 4; ++i)
		{
			Normals.Add(FVector::ForwardVector);
			Colors.Add(Color);
		}
		Tris.Append({ Base, Base + 1, Base + 2 });
		Tris.Append({ Base, Base + 2, Base + 3 });
		Tris.Append({ Base, Base + 2, Base + 1 });
		Tris.Append({ Base, Base + 3, Base + 2 });
	}

	ConfirmRingMesh->ClearAllMeshSections();
	if (Verts.Num() > 0)
	{
		ConfirmRingMesh->CreateMeshSection_LinearColor(0, Verts, Tris, Normals,
			TArray<FVector2D>(), Colors, TArray<FProcMeshTangent>(), false);
		if (ConfirmRingMID)
		{
			ConfirmRingMesh->SetMaterial(0, ConfirmRingMID);
		}
	}

	if (ConfirmRingMID)
	{
		ConfirmRingMID->SetVectorParameterValue(TEXT("Color"), Color);
		ConfirmRingMID->SetScalarParameterValue(TEXT("Opacity"), Color.A);
	}
}

bool ACalliCameraTestActor::UpdateConfirmCountdown(float DeltaSeconds)
{
	// 飞溅收尾的粒子圈：各自独立计时，到点销毁（与当前识别圈无关）
	for (int32 SplashIndex = ConfirmRingNiagaraSplashes.Num() - 1; SplashIndex >= 0; --SplashIndex)
	{
		FConfirmRingNiagaraSplash& Splash = ConfirmRingNiagaraSplashes[SplashIndex];
		Splash.Remaining -= DeltaSeconds;
		if (Splash.Remaining > 0.0f)
		{
			continue;
		}
		if (Splash.Component)
		{
			Splash.Component->DestroyComponent();
		}
		ConfirmRingNiagaraSplashes.RemoveAtSwap(SplashIndex);
	}

	if (!bConfirmActive)
	{
		return false;
	}

	// 手持字迹 / 比对 / 指尖 hit：直接取消，等这一轮交互结束
	if (IsRecognitionSuppressed())
	{
		CancelConfirmCountdown();
		return false;
	}

	// 取消淡出
	if (ConfirmCancelFadeRemaining > 0.0f)
	{
		ConfirmCancelFadeRemaining = FMath::Max(0.0f, ConfirmCancelFadeRemaining - DeltaSeconds);
		const float Alpha = FMath::Clamp(ConfirmCancelFadeRemaining / 0.18f, 0.0f, 1.0f);
		BuildConfirmRingMesh(ConfirmRingRadiusCm, 0.0f, Alpha);
		if (ConfirmCancelFadeRemaining <= 0.0f)
		{
			HideConfirmRing();
		}
		return false;
	}

	const bool bInside = IsGazeInsideConfirmRing();
	if (bInside)
	{
		ConfirmGraceElapsed = 0.0f;
	}
	else
	{
		ConfirmGraceElapsed += DeltaSeconds;
	}

	const float Remaining = FMath::Max(0.0f, ConfirmCountdownSeconds - ConfirmCountdownElapsed);
	// 宽限 = min(设定值, 剩余时间)：剩余不足 0.5 秒时离开会立即取消
	const float AllowedGrace = FMath::Min(ConfirmCancelGraceSeconds, Remaining);
	if (!bInside && ConfirmGraceElapsed >= AllowedGrace)
	{
		UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 识别圈取消：准星离开 %.2f 秒（宽限 %.2f 秒）"),
			ConfirmGraceElapsed, AllowedGrace);
		CancelConfirmCountdown();
		return false;
	}

	if (!bConfirmCounting)
	{
		if (bInside)
		{
			ConfirmStableElapsed += DeltaSeconds;
		}
		if (ConfirmStableElapsed >= ConfirmStableSeconds)
		{
			bConfirmCounting = true;
			ConfirmCountdownElapsed = 0.0f;
			UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 确认倒计时开始（%.1f 秒）"), ConfirmCountdownSeconds);
		}
	}
	else if (bInside)
	{
		ConfirmCountdownElapsed = FMath::Min(ConfirmCountdownSeconds,
			ConfirmCountdownElapsed + DeltaSeconds);
	}

	if (!bConfirmCounting)
	{
		// 稳定期：完整圈 + 轻微呼吸（粒子圈的进度由系统自己按时间算，不用推）
		if (!ConfirmRingNiagara)
		{
			const double NowSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
			const float Pulse = 0.82f + 0.18f * FMath::Sin(static_cast<float>(NowSeconds) * 3.5f);
			BuildConfirmRingMesh(ConfirmRingRadiusCm, 0.0f, Pulse);
		}
		return false;
	}

	const float Progress = FMath::Clamp(
		ConfirmCountdownElapsed / FMath::Max(0.01f, ConfirmCountdownSeconds), 0.0f, 1.0f);
	if (!ConfirmRingNiagara)
	{
		BuildConfirmRingMesh(ConfirmRingRadiusCm, Progress, 1.0f);
	}

	if (Progress >= 1.0f)
	{
		// 倒计时完成：整圈刚好消失，开始生成 3D 字迹
		const int32 ConfirmIndex = PendingConfirmIndex;
		if (ConfirmRingNiagara)
		{
			// 粒子弹一下飞溅，5 秒后再销毁
			FinishConfirmRingNiagara(5.0f);
		}
		else
		{
			HideConfirmRing();
		}
		ConfirmCooldownRemaining = ConfirmCooldownSeconds;
		bGazeAwaitingRearm = true;

		PendingGenerateIndices.Reset();
		PendingGenerateIndices.Add(ConfirmIndex);
		ScanPhase = ECalliScanPhase::Generating;
		ScanPhaseElapsedSeconds = 0.0f;

		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 确认倒计时完成，开始生成 3D 字块（候选 #%d）"), ConfirmIndex);
		return true;
	}

	return false;
}

void ACalliCameraTestActor::CancelConfirmCountdown()
{
	if (!bConfirmActive)
	{
		return;
	}

	if (ConfirmRingNiagara)
	{
		// 粒子圈：交给特效演飞溅消散，5 秒后（UpdateConfirmCountdown 里）再销毁
		ConfirmRingNiagara->SetVariableBool(TEXT("User.MybCancel"), true);
		FinishConfirmRingNiagara(5.0f);
		return;
	}

	PendingConfirmIndex = INDEX_NONE;
	PendingConfirmBox = FCalliGlyphBox();
	bConfirmCounting = false;

	ConfirmCancelFadeRemaining = 0.18f;
	if (!ConfirmRingMesh)
	{
		HideConfirmRing();
	}
}

void ACalliCameraTestActor::FinishConfirmRingNiagara(float HoldSeconds)
{
	// 停掉识别逻辑；当前粒子圈转成独立的飞溅实例，HoldSeconds 后自行销毁，
	// 期间玩家看别的字可以立刻在别处生成新圈，两者互不影响
	if (ConfirmRingNiagara)
	{
		FConfirmRingNiagaraSplash Splash;
		Splash.Component = ConfirmRingNiagara;
		Splash.Remaining = FMath::Max(0.0f, HoldSeconds);
		ConfirmRingNiagaraSplashes.Add(Splash);
		ConfirmRingNiagara = nullptr;
	}

	PendingConfirmIndex = INDEX_NONE;
	PendingConfirmBox = FCalliGlyphBox();
	bConfirmActive = false;
	bConfirmCounting = false;
	ConfirmStableElapsed = 0.0f;
	ConfirmCountdownElapsed = 0.0f;
	ConfirmGraceElapsed = 0.0f;
	ConfirmCancelFadeRemaining = 0.0f;
	ConfirmRingRadiusCm = 0.0f;
}

void ACalliCameraTestActor::HideConfirmRing()
{
	if (ConfirmRingMesh)
	{
		ConfirmRingMesh->SetVisibility(false);
		ConfirmRingMesh->ClearAllMeshSections();
	}
	// 只销毁当前这一圈；飞溅中的实例各自计时，不受影响
	if (ConfirmRingNiagara)
	{
		ConfirmRingNiagara->DestroyComponent();
		ConfirmRingNiagara = nullptr;
	}

	PendingConfirmIndex = INDEX_NONE;
	PendingConfirmBox = FCalliGlyphBox();
	bConfirmActive = false;
	bConfirmCounting = false;
	ConfirmStableElapsed = 0.0f;
	ConfirmCountdownElapsed = 0.0f;
	ConfirmGraceElapsed = 0.0f;
	ConfirmCancelFadeRemaining = 0.0f;
	ConfirmRingRadiusCm = 0.0f;
}

// ======================================================================
// 14 字迹触摸（指尖 hit）
// ======================================================================

namespace
{
	/** 取某只手的拇指尖/食指尖世界坐标；PICO 手部追踪没数据时返回 false */
	bool GetPicoHandTips(EControllerHand Hand, FVector& OutThumbTip, FVector& OutIndexTip)
	{
		return UCalliPicoGrabComponent::GetHandTips(Hand, OutThumbTip, OutIndexTip);
	}
}

UMaterialInstanceDynamic* ACalliCameraTestActor::GetGlyphMaterialInstance(UCalliGlyphComponent* Glyph) const
{
	return ScanActor ? ScanActor->GetGlyphMaterialInstance(Glyph) : nullptr;
}

float ACalliCameraTestActor::GetGlyphMaxSideCm(UCalliGlyphComponent* Glyph) const
{
	if (!IsValid(Glyph))
	{
		return 0.0f;
	}
	// 局部包围盒 × 组件缩放：X=厚度 / Y=宽 / Z=高，不受字迹朝向影响
	const FBoxSphereBounds Local = Glyph->CalcBounds(FTransform::Identity);
	const FVector Extent = Local.BoxExtent * 2.0f * Glyph->GetComponentScale();
	return FMath::Max3(Extent.X, Extent.Y, Extent.Z);
}

bool ACalliCameraTestActor::DestroyGlyph(UCalliGlyphComponent* Glyph)
{
	if (!ScanActor || !IsValid(Glyph))
	{
		return false;
	}

	const bool bRemoved = ScanActor->RemoveGlyphComponent(Glyph);
	RemoveFloatingGlyph(Glyph);
	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 请求销毁字迹 %s：%s"),
		*GetNameSafe(Glyph), bRemoved ? TEXT("成功") : TEXT("未找到"));
	return bRemoved;
}

bool ACalliCameraTestActor::DetachGlyphGrab(UCalliGlyphComponent* Glyph)
{
	if (!ScanActor || !IsValid(Glyph))
	{
		return false;
	}

	// 交给蓝图淡出 / 消散前先退出漂浮系统，避免每帧和蓝图抢变换
	RemoveFloatingGlyph(Glyph);
	const bool bDetached = ScanActor->DetachGlyphGrab(Glyph);
	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 字迹脱离抓取 %s：%s"),
		*GetNameSafe(Glyph), bDetached ? TEXT("成功") : TEXT("没有抓取组件"));
	return bDetached;
}

bool ACalliCameraTestActor::EnableGlyphGrab(UCalliGlyphComponent* Glyph)
{
	if (!ScanActor || !IsValid(Glyph))
	{
		return false;
	}

	ScanActor->EnableGlyphGrab(Glyph);

	// DetachGlyphGrab 会连命中盒一起销毁，这里把触摸判定用的盒子指针更新到新建的盒子上
	if (FCalliGlyphTouchState* State = FindGlyphTouchState(Glyph))
	{
		State->HitBox = ScanActor->GetGlyphHitCollider(Glyph);
		State->bHitFiredThisContact = false;
		State->NoTouchSeconds = 0.0f;
	}

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 字迹恢复可拾取：%s"), *GetNameSafe(Glyph));
	return true;
}

void ACalliCameraTestActor::RegisterGlyphTouch(UCalliGlyphComponent* Glyph)
{
	if (!IsValid(Glyph) || !ScanActor || FindGlyphTouchState(Glyph))
	{
		return;
	}

	UBoxComponent* HitBox = ScanActor->GetGlyphHitCollider(Glyph);
	if (!HitBox)
	{
		// 抓取盒还没建出来（非游戏世界等）：不注册，避免绑到空组件
		return;
	}

	FCalliGlyphTouchState State;
	State.Glyph = Glyph;
	State.HitBox = HitBox;
	GlyphTouchStates.Add(State);

	UE_LOG(LogCalliCam, Log, TEXT("[CalliCam] 字迹触摸已注册（共 %d 个）"), GlyphTouchStates.Num());
}

FCalliGlyphTouchState* ACalliCameraTestActor::FindGlyphTouchState(const UCalliGlyphComponent* Glyph)
{
	for (FCalliGlyphTouchState& State : GlyphTouchStates)
	{
		if (State.Glyph.Get() == Glyph)
		{
			return &State;
		}
	}
	return nullptr;
}

void ACalliCameraTestActor::UpdateGlyphTouch(float DeltaSeconds)
{
	// 字迹被销毁：移除状态
	for (int32 i = GlyphTouchStates.Num() - 1; i >= 0; --i)
	{
		if (!GlyphTouchStates[i].Glyph.IsValid())
		{
			GlyphTouchStates.RemoveAtSwap(i);
		}
	}

	if (!bEnableGlyphTouchHit || !ScanActor)
	{
		return;
	}

	// PICO 手部追踪：确保本帧有最新的关节数据
	UCalliPicoGrabComponent::EnsurePicoHandTracking();
	UCalliPicoGrabComponent::UpdatePicoHandTracking();

	struct FHandSample
	{
		EControllerHand Hand = EControllerHand::Left;
		bool bValid = false;
		FVector ThumbTip = FVector::ZeroVector;
		FVector IndexTip = FVector::ZeroVector;
		float FingerDistanceCm = -1.0f;
	};

	FHandSample Hands[2];
	Hands[0].Hand = EControllerHand::Left;
	Hands[1].Hand = EControllerHand::Right;
	for (FHandSample& Sample : Hands)
	{
		Sample.bValid = GetPicoHandTips(Sample.Hand, Sample.ThumbTip, Sample.IndexTip);
		if (Sample.bValid)
		{
			Sample.FingerDistanceCm = FVector::Dist(Sample.ThumbTip, Sample.IndexTip);
		}
	}

	for (FCalliGlyphTouchState& State : GlyphTouchStates)
	{
		UCalliGlyphComponent* Glyph = State.Glyph.Get();
		UBoxComponent* HitBox = State.HitBox.Get();
		if (!Glyph || !IsValid(HitBox))
		{
			State.NoTouchSeconds += DeltaSeconds;
			if (State.NoTouchSeconds >= FMath::Max(0.0f, GlyphHitReArmSeconds))
			{
				State.bHitFiredThisContact = false;
			}
			continue;
		}

		// 食指尖落在命中盒内（外扩 GlyphHitBoxPaddingCm 提升灵敏度）= 接触
		// （PICO 关节已是世界坐标，直接换到盒局部判断）
		const FTransform BoxTransform = HitBox->GetComponentTransform();
		const FVector Extent = HitBox->GetUnscaledBoxExtent()
			+ FVector(FMath::Max(0.0f, GlyphHitBoxPaddingCm));
		auto IsInside = [&BoxTransform, &Extent](const FVector& WorldPoint)
		{
			const FVector Local = BoxTransform.InverseTransformPosition(WorldPoint);
			return FMath::Abs(Local.X) <= Extent.X
				&& FMath::Abs(Local.Y) <= Extent.Y
				&& FMath::Abs(Local.Z) <= Extent.Z;
		};

		bool bTouching = false;
		for (const FHandSample& Sample : Hands)
		{
			if (Sample.bValid && IsInside(Sample.IndexTip))
			{
				bTouching = true;
				break;
			}
		}

		// 接触结束后要离开一小段，才允许下一次 hit（防止薄字迹闪烁重复计数）
		if (!bTouching)
		{
			State.NoTouchSeconds += DeltaSeconds;
			if (State.NoTouchSeconds >= FMath::Max(0.0f, GlyphHitReArmSeconds))
			{
				State.bHitFiredThisContact = false;
			}
			continue;
		}
		State.NoTouchSeconds = 0.0f;

		if (State.bHitFiredThisContact)
		{
			continue;
		}

		// 字迹正被抓着：另一只手（伸食指）点到 = 即将销毁
		if (ScanActor->IsGlyphBeingGrabbed(Glyph))
		{
			EControllerHand GrabbingHand = EControllerHand::Left;
			if (!ScanActor->GetGlyphGrabHand(Glyph, GrabbingHand))
			{
				continue;
			}

			const FHandSample* OtherHand = nullptr;
			for (const FHandSample& Sample : Hands)
			{
				if (!Sample.bValid || Sample.Hand == GrabbingHand)
				{
					continue;
				}
				if (Sample.FingerDistanceCm <= GlyphHitMaxFingerDistanceCm)
				{
					continue;
				}
				if (!IsInside(Sample.IndexTip))
				{
					continue;
				}
				OtherHand = &Sample;
				break;
			}

			if (!OtherHand)
			{
				continue;
			}

			State.bHitFiredThisContact = true;
			const float MaxSideCm = GetGlyphMaxSideCm(Glyph);
			UE_LOG(LogCalliCam, Log,
				TEXT("[CalliCam] 字迹即将销毁（一手抓着、另一手点触）：%s 指距=%.1fcm 最长边=%.1fcm"),
				*GetNameSafe(Glyph), OtherHand->FingerDistanceCm, MaxSideCm);
			OnGlyphAboutToDestroy.Broadcast(Glyph);
			// 玩家正在和字迹交互：暂时关闭纸面识别（准星 / 提示词一起隐藏）
			GlyphHitSuppressRemaining = FMath::Max(GlyphHitSuppressRemaining,
				GlyphInteractionSuppressSeconds);
			continue;
		}

		// 没有被抓：正常点触，找一只「两指张开」的手（食指指着字，不是捏合）
		bool bAnyValid = false;
		const FHandSample* HitSample = nullptr;
		for (const FHandSample& Sample : Hands)
		{
			if (!Sample.bValid || !IsInside(Sample.IndexTip))
			{
				continue;
			}
			bAnyValid = true;
			if (Sample.FingerDistanceCm > GlyphHitMaxFingerDistanceCm)
			{
				HitSample = &Sample;
				break;
			}
		}

		if (!bAnyValid || !HitSample)
		{
			// 没有手在盒内，或两指靠在一起 = 捏合拾取意图，不算点触
			continue;
		}

		// 触发一次 hit
		State.bHitFiredThisContact = true;
		const FVector TouchWorld = HitSample->IndexTip;
		const float MaxSideCm = GetGlyphMaxSideCm(Glyph);
		UE_LOG(LogCalliCam, Log,
			TEXT("[CalliCam] 字迹点触：%s 世界位置=%s 最长边=%.1fcm 指距=%.1fcm"),
			*GetNameSafe(Glyph), *TouchWorld.ToCompactString(), MaxSideCm, HitSample->FingerDistanceCm);

		// hit = 和这个字迹交互过：开启悬浮
		EnableGlyphFloat(Glyph);
		OnGlyphFingertipHit.Broadcast(TouchWorld, Glyph, MaxSideCm);
		// hit 之后短暂关闭纸面识别：此时玩家显然不想再识别字迹
		GlyphHitSuppressRemaining = FMath::Max(GlyphHitSuppressRemaining,
			GlyphInteractionSuppressSeconds);
	}
}
