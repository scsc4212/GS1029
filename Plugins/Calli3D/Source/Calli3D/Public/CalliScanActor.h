#pragma once

#include "CoreMinimal.h"
#include "Calli3DTypes.h"
#include "Components/ActorComponent.h"
#include "GameFramework/Actor.h"
#include "InputCoreTypes.h"
#include "CalliScanActor.generated.h"

class UCalliGlyphComponent;
class UCalliScanPointerComponent;
struct FCalliStickerRecord;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UProceduralMeshComponent;
class UTexture2D;
class UBoxComponent;
class UCalliPicoGrabComponent;
class ACalliMountActor;

/** 候选框当前正在被怎样拖动（内部状态机用，蓝图不需要） */
enum class ECalliScanDragMode : uint8
{
	/** 没在拖 */
	None,
	/** 拖整块平移 */
	Move,
	/** 拖四角之一改大小 */
	Corner
};

/** MR 字块墨色来源（两种都从采集图取色，不再提供「合成黑」选项） */
UENUM(BlueprintType)
enum class ECalliMrInkColorMode : uint8
{
	/** 整字一个稳健墨色：框内最暗一撮像素的中位 RGB */
	WholeGlyph UMETA(DisplayName = "整字稳健色"),
	/** 逐像素：每个像素取采集色，按该字的纸色→墨芯色归一化（保留浓淡/飞白） */
	PerPixel UMETA(DisplayName = "逐像素归一化")
};

/**
 * 一个字块对应的抓取运行时数据。
 * 代理盒是字块的子组件，由 ACalliScanActor 上的 UCalliPicoGrabComponent 统一驱动。
 */
struct FCalliGlyphGrabSet
{
	TWeakObjectPtr<UBoxComponent> Collider;
};

/**
 * 字迹比对用的轻量快照（生成 3D 字块时一并算好，之后不再依赖密度场）。
 * Signature 是 48×48 的平均墨量网格（0~255，按墨迹包围盒等比缩放居中）；
 * 相似度用「软 Dice」：2·Σmin/(ΣA+ΣB)，两边都空白的格子不参与计分。
 * CentroidUV 是墨迹质心在字块框内的归一化坐标，用来做两个字迹的质心对齐。
 */
struct FCalliGlyphCompareData
{
	TArray<uint8> Signature;
	FVector2D CentroidUV = FVector2D(0.5f, 0.5f);
	bool bValid = false;
};

/**
 * 一个候选字块 + 用户在纸面上调整后的状态。
 *
 * 全部用「源图像素坐标」，和提取结果的坐标系完全一致：
 * 用户怎么拖，最后就按这个 Box 去取密度场建 3D 网格 —— 识别只负责给初值，
 * 最终字迹以用户调过的框为准。
 */
struct FCalliScanCandidate
{
	/** 当前生效的框（用户拖过就是拖过的结果） */
	FCalliGlyphBox Box;

	/** 识别阶段给出的原始框；ResetCandidateBoxes 用它恢复 */
	FCalliGlyphBox DetectedBox;

	/** 用户是否动过这个框（没动过 = 直接用了识别框） */
	bool bAdjusted = false;

	/** 是否已经按当前框生成过 3D 字块 */
	bool bGenerated = false;

	/** 纸面上的选框（半透明填充 + 细边框 + 选中时的四角把手） */
	TWeakObjectPtr<UProceduralMeshComponent> Visual;

	/** 按当前框生成的 3D 字块；用户再调框时会被拆掉重建 */
	TWeakObjectPtr<UCalliGlyphComponent> Glyph;
};

/**
 * MR 多帧融合用的一帧正视纸面图（V1.5）。
 *
 * 每帧都带自己的米制比例和纸面世界位姿，融合时按纸面物理坐标重投影到参考帧，
 * 不依赖「两次求解的图像尺寸/裁切区域完全一致」。
 */
struct FCalliMrScanFrame
{
	TArray<FColor> Pixels;
	int32 Width = 0;
	int32 Height = 0;

	/** 该帧的毫米/像素（重采样图的比例） */
	float MmPerPixel = 1.0f;

	/** 该帧重采样图中心对应的纸面世界位姿（图 +Y = 右、+Z = 上） */
	FTransform PaperWorld = FTransform::Identity;

	double Timestamp = 0.0;
};

/**
 * MR 扫描识别的**独立**验证 Actor（M0）。
 *
 * 职责很窄：读一张图 →（可选）去掉纸上印的格线 → 提取字迹 → 在纸面上给出可拖拽的候选框
 * → 用户把框调到满意 → 松手立刻按用户的框建一个 3D 浮雕字块。
 * 完全不依赖、也不改动 ACalliCalligraphyActor；后续接相机/确认交互时，只替换"读图"这一端。
 *
 * 为什么单独一个 Actor：现有书法纸链路（Rebuild / 分字 / 遮挡面片 / 回位）已经调好，
 * 扫描识别属于另一条链路，隔离对外开放才能避免互相影响。
 *
 * 用法（编辑器）：把本 Actor 放进场景 → 填图路径 → 勾/取消去格线 → 点 Scan。
 * 扫出候选后，鼠标左键在选框上按下即可拖动（拖框内 = 整块平移，拖四角 = 改大小），
 * 松手立刻生成该字的 3D 字块（再拖一次会按新的框重新生成）。
 * 头显里关掉 bAutoPointerFromViewport，改为每帧调 UpdatePointerRay（手柄射线 + 捏合）。
 */
UCLASS(BlueprintType, Blueprintable)
class CALLI3D_API ACalliScanActor : public AActor
{
	GENERATED_BODY()

public:
	ACalliScanActor();

	/** 读图 →（可选）去格线 → 提取 → 记录候选框。异步执行，完成后看日志/选框 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "CalliScan|流程")
	void Scan();

	/**
	 * 用**外部传入的彩色像素**扫描（真机相机帧走这条路径，不读盘）。
	 *
	 * Pixels：行优先的 BGRA 颜色（FColor），Width/Height 必须与 Pixels.Num() 严格相等；
	 * 相机路径的分辨率由取帧端决定，这里不缩图（MaxSidePixels 只对读盘路径生效）。
	 *
	 * 与 Scan() 共用同一套后台流程（灰度化 → 去格线 → 提取 → 候选框/原图平面），
	 * 完成后同样可以用 GenerateAllCandidates() 或按框生成 3D 字块。
	 *
	 * @return 参数合法并成功提交到后台线程时返回 true（识别结果依然是异步交付的）
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliScan|流程")
	bool ScanFromColorImage(const TArray<FColor>& Pixels, int32 Width, int32 Height);

	/**
	 * MR 多帧融合（V1.5）：把一个成功求解的纸面帧压入环形缓冲。
	 *
	 * 调用顺序要求：先 PushMrScanFrame，再 ScanFromColorImage 同一帧的像素 ——
	 * 这样 ScanFromColorImage 才能确认「缓冲里最新的一帧就是这次要识别的图」。
	 * 只有 bUseMrRelief 且 bEnableMrMultiFrameFusion 打开时才真正缓存。
	 */
	void PushMrScanFrame(const TArray<FColor>& Pixels, int32 Width, int32 Height,
		float InMmPerPixel, const FTransform& InPaperWorld);

	/** 清空多帧融合缓冲（换字/换纸/会话结束/单目兜底时调用） */
	void ClearMrScanFrames();

	/**
	 * 多帧融合的裁切框：融合在**未裁切**的整幅 rect 图上做，融合完成后再按这个框填纸色，
	 * 与单帧路径「相机 Actor 先裁好再传进来」的结果一致。坐标 = 传入图的像素坐标。
	 * 只有在融合成功时生效；单帧回退路径不用管它。
	 */
	void SetMrScanCropBox(const FCalliGlyphBox& Box);
	void ClearMrScanCropBox();

	/** 清掉候选结果、选框和已生成的 3D 字块 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "CalliScan|流程")
	void ClearCandidates();

	/** 按当前（用户调过的）框把**全部**候选都生成 3D 字块（想批量验收时用，正常玩法里是松手即生成） */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "CalliScan|流程")
	void GenerateAllCandidates();

	/**
	 * 按当前框生成**一个**候选的 3D 字块。
	 * 逐字扫描会话用：每帧只建一个网格，避免一帧建几十个字块把主线程卡住。
	 * @return 成功建出网格时返回 true
	 */
	bool GenerateCandidate(int32 Index);

	/** 第 Index 个候选是否已经按当前框生成过 3D 字块 */
	bool IsCandidateGenerated(int32 Index) const;

	/** 第 Index 个候选的框（源图像素坐标）。越界返回全 0 框；同行 SetCandidateBox 见 .cpp */
	const FCalliGlyphBox& GetCandidateBox(int32 Index) const; void SetCandidateBox(int32 Index, const FCalliGlyphBox& Box);

	/**
	 * 把一个候选的墨迹打包成「贴纸记录」：密度场 + 墨色 + 尺寸 + 当前 3D 参数快照。
	 *
	 * 这是贴纸功能与扫描识别之间**唯一**的数据出口：
	 * 贴纸子系统只认这条记录（纯数据，不含任何扫描 Actor / PICO 依赖），
	 * 所以贴到墙上之后，即使扫描 Actor 被销毁/重扫，贴纸也能独立重建。
	 *
	 * @return 候选越界或当前识别结果不可用时返回 false
	 */
	bool MakeStickerRecord(int32 Index, FCalliStickerRecord& OutRecord) const;

	/**
	 * 取某个候选已经生成的 3D 字块组件（未生成 / 已被清掉时返回 nullptr）。
	 * 给调用方在生成后接管这个字块用（例如把它从纸面上摘下来做浮起动画）。
	 */
	UCalliGlyphComponent* GetGeneratedGlyph(int32 Index) const;

	/**
	 * 抓取盒厚度方向每侧额外加厚（厘米）。
	 * 字块局部 X 是厚度方向；细笔画的 3D 字原本只有约 1cm 厚，捏合拾取很容易抓空。
	 * 原默认每侧 +2cm，真机反馈拾取仍偏不灵敏，放宽到每侧 +3cm（ClampMax 10.0 内）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|交互",
		meta = (ClampMin = "0.0", ClampMax = "10.0"))
	float GlyphGrabPaddingCm = 3.0f;

	/** 抓取盒平面方向（局部 Y/Z）的放大倍率。原默认 1.10（各放大 10%），放宽到 1.20 = 各放大 20% */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|交互",
		meta = (ClampMin = "1.0", ClampMax = "2.0"))
	float GlyphGrabPlaneScale = 1.20f;

	/**
	 * 手里 3D 字吸附到虚拟纸面的距离（厘米）。
	 * 字中心投影落在纸面内、且离纸面不超过这个距离时，自动吸附到纸面上；
	 * 松手即落成纸上的 2D 墨迹（原 3D 字块消失）。
	 * 注意：受 bEnableGlyphPaperPlacement 总开关控制，默认关闭。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|交互",
		meta = (ClampMin = "2.0", ClampMax = "60.0"))
	float GlyphPaperSnapDistanceCm = 12.0f;

	/**
	 * 「把 3D 字迹落纸到虚拟仿古纸张」这个功能的总开关，默认**关闭**。
	 *
	 * 关着的时候：抓着的字迹只跟手走，靠近任何虚拟纸都不会被吸走/瞬移。
	 * 只应由「菜单里新建虚拟仿古纸张 → 进入放置状态」这条流程在运行时打开，
	 * 否则手拿着字迹路过桌上一张纸就会整块飞过去（真机 1:16 的现象）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|交互")
	bool bEnableGlyphPaperPlacement = false;

	/**
	 * 让一个已经生成的字块支持手势抓取：
	 * 给它挂一个按包围盒算的代理碰撞盒（QueryOnly + Overlap），并登记到本 Actor 上的
	 * UCalliPicoGrabComponent（PICO 手部追踪捏合抓取）。重复调用无副作用，只对运行时世界有效。
	 */
	void EnableGlyphGrab(UCalliGlyphComponent* Glyph);

	/** 关掉字块的抓取：正被手抓着会先强制松开，然后销毁抓取用的运行时组件 */
	void DisableGlyphGrab(UCalliGlyphComponent* Glyph);

	/** 这个字块此刻是否正被手抓着 */
	bool IsGlyphBeingGrabbed(const UCalliGlyphComponent* Glyph) const;

	/** 取抓着该字块的手；没被抓住返回 false */
	bool GetGlyphGrabHand(const UCalliGlyphComponent* Glyph, EControllerHand& OutHand) const;

	/** 取本 Actor 上的 PICO 捏合抓取组件（EnableGlyphGrab 创建；未开启时返回 nullptr） */
	UCalliPicoGrabComponent* GetGlyphGrabber() const { return GlyphPicoGrabber; }

	/** 锁定/解锁字块旋转（字迹比对时学生字块保持朝向） */
	void SetGlyphRotationLock(const UCalliGlyphComponent* Glyph, bool bLocked);

	/**
	 * 取字块生成时创建的动态材质实例（MR 实时路径）。
	 * 和插件图片路径 ACalliCalligraphyActor::GetGlyphMaterialInstance 对齐：
	 * 蓝图里拿到后可以直接改参数（颜色/贴图/发光等）。
	 */
	UFUNCTION(BlueprintPure, Category = "CalliScan|交互")
	UMaterialInstanceDynamic* GetGlyphMaterialInstance(UCalliGlyphComponent* Glyph) const;

	/**
	 * 取字块的抓取代理盒（EnableGlyphGrab 创建；未开抓取 / 已销毁时返回 nullptr）。
	 * 盒子是 QueryOnly + OverlapAll，外部可以用它做指尖命中判定。
	 */
	UBoxComponent* GetGlyphHitCollider(UCalliGlyphComponent* Glyph) const;

	/** 取字块生成时保存的比对快照（签名 + 墨迹质心）；没有则返回 false */
	bool GetGlyphCompareData(const UCalliGlyphComponent* Glyph, FCalliGlyphCompareData& OutData) const;

	/**
	 * 两个字迹的形状相似度（0~1）。
	 * 用 32×32 归一化墨量签名做平均绝对差；任一方没有快照时返回 -1。
	 */
	UFUNCTION(BlueprintPure, Category = "CalliScan|交互")
	float GetGlyphSimilarity(UCalliGlyphComponent* GlyphA, UCalliGlyphComponent* GlyphB) const;

	/**
	 * 按组件销毁一个已生成的 3D 字块。
	 * 会同步摘掉抓取组件、清理动态材质实例记录、更新候选状态；跨轮保留的字块也能删。
	 * @return 找到并销毁返回 true
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliScan|交互")
	bool RemoveGlyphComponent(UCalliGlyphComponent* Glyph);

	/**
	 * 只摘掉字块的抓取组件（命中盒 / PICO 抓取登记），保留字块本身。
	 * 用于淡出、消散等过渡效果，避免抓取变换每帧覆盖组件缩放。
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliScan|交互")
	bool DetachGlyphGrab(UCalliGlyphComponent* Glyph);

	/**
	 * 销毁**全部**已生成的 3D 字块（包括跨轮保留的），但保留本轮候选框。
	 * 「按 A 开始新一轮扫描」时必须先调它：上一轮的 3D 字迹要先消失。
	 */
	void DestroyAllGeneratedGlyphs();

	/** 把所有候选框恢复成识别出来的原始框，并拆掉已生成的 3D 字块 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "CalliScan|流程")
	void ResetCandidateBoxes();

	/** 上一次扫描到的候选字块数量 */
	UFUNCTION(BlueprintPure, Category = "CalliScan")
	int32 GetCandidateCount() const { return Candidates.Num(); }

	/** 上一次扫描是否已出结果（成功或失败都算"已执行完"） */
	UFUNCTION(BlueprintPure, Category = "CalliScan")
	bool IsScanReady() const { return bHasResult; }

	/** 上一次扫描的诊断摘要（失败原因 / 字块数 / 去线信息） */
	UFUNCTION(BlueprintPure, Category = "CalliScan")
	FString GetLastDiagnostic() const { return LastDiagnostic; }

	/**
	 * 第 Index 个候选（当前框）中心处的世界坐标（纸面按 PaperWidthCm 等比映射到本 Actor 的正前平面）。
	 * 蓝图里想给每个候选放一个标记/特效时用；Index 越界返回 Actor 位置。
	 */
	UFUNCTION(BlueprintPure, Category = "CalliScan|交互")
	FVector GetCandidateWorldLocation(int32 Index) const;

	/** 当前被选中/正在拖拽的候选序号；-1 = 没有选中 */
	UFUNCTION(BlueprintPure, Category = "CalliScan|交互")
	int32 GetSelectedCandidateIndex() const { return ActiveCandidateIndex; }

	/**
	 * **外部射线驱动的统一入口**（头显手柄、或者你想自己用别的方式指到纸上）。
	 *
	 * RayOrigin / RayDirection：世界坐标里的射线起点与方向（不用归一化也行，内部会归一化）。
	 * bPrimaryPressed：这一帧「捏合」是否按下。
	 * 按下落在某个候选框上 = 选中并开始拖（拖框内平移，拖四角改大小），松手立刻按当前框生成 3D 字块。
	 *
	 * 编辑器/PC 用鼠标时不用调它：把 bAutoPointerFromViewport 保持打开，
	 * 组件会自己从当前视口/PlayerController 取鼠标射线，走的是**同一套**拾取与拖拽逻辑。
	 */
	UFUNCTION(BlueprintCallable, Category = "CalliScan|交互")
	void UpdatePointerRay(FVector RayOrigin, FVector RayDirection, bool bPrimaryPressed);

	// ------------------------------------------------------------------ 源图

	/** 要验证的图片路径（相对路径按 ProjectContentDir / ProjectDir 依次尝试） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|1 源图")
	FString SourceImagePath = TEXT("Calli3D/Images/a1.jpg");

	/** 长边上限；0 = 不缩图 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|1 源图", meta = (ClampMin = "0", ClampMax = "8192"))
	int32 MaxSidePixels = 0;

	/** BeginPlay 是否自动扫描一次 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|1 源图")
	bool bScanOnBeginPlay = false;

	/**
	 * 逐字扫描会话：新一轮扫描结果到达时，保留上一轮已生成的 3D 字块。
	 * 关掉（默认）= 老行为：每次扫描把选框和 3D 字块全部拆掉重来。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|1 源图")
	bool bKeepGeneratedGlyphsOnRescan = false;

	// ------------------------------------------------------------------ 去格线

	/**
	 * 提取前去掉纸上印的网格 / 分割线（朱丝栏、田字格、横线稿纸）。默认开启（本 Actor 就是为扫描纸面而生）。
	 *
	 * 判定不依赖颜色（黑、红、蓝、灰线都能处理）：只看「是否足够长 + 是否足够细」；
	 * 并且允许线是斜的 —— 拍摄时纸往往是歪的，格线在图像里不会正好竖直/水平。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线")
	bool bRemoveRulingLines = true;

	/**
	 * 墨色先验：只保留黑 / 深灰墨迹，彩色分隔线、彩色标记按纸色屏蔽。默认关闭（图片识别链路保持原行为）。
	 * MR 实时识别由 ACaliiCameraTestActor 打开；判定只用同一幅图内部的相对色度，
	 * 不依赖纸张颜色、字号或绝对像素尺寸。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线")
	bool bUseInkColorPrior = false;

	/**
	 * 彩度容差 = 该比例 × 满量程 255。默认 0.12 ≈ 30 个色阶。
	 * 调小：更多彩色像素被屏蔽（可能误伤带轻微色偏的黑墨）；调大：更保守。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bUseInkColorPrior", ClampMin = "0.02", ClampMax = "0.5"))
	float InkColorChromaTolerance = 0.12f;

	/** 屏蔽强度 0..1：0 = 不处理，1 = 非墨色像素完全变成纸色亮度 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bUseInkColorPrior", ClampMin = "0.0", ClampMax = "1.0"))
	float InkColorStrength = 1.0f;

	/**
	 * 仅 MR 实时路径开启：字块走「实时材质 + 密度纹理」，并使用与图片识别一致的实体挤出
	 * （FCalliMeshBuilder::Build：正面平顶 + 垂直侧壁，厚度 = 笔画宽 × MrGlyphThicknessRatio）。
	 * 默认关闭，图片扫描继续使用原来的 FCalliMeshBuilder::Build，互不影响。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格")
	bool bUseMrRelief = false;

	/**
	 * 仅 MR 实时路径：去掉纸上的折痕/印刷细线。
	 * 判据比插件默认更保守——厚度 ≤2px、长度 ≥35% 纸宽/高、倾斜 ≤10°；
	 * 真实笔画是 4~6px 厚，不会被当成分割线。纸边阴影由 MrPaperBorderMarginRatio 处理。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bUseMrRelief"))
	bool bMrRemoveThinLines = true;

	/**
	 * 仅 MR 实时路径：纸边抑制比例（相对纸图短边），默认 0.03。
	 * 这一圈内的纸边阴影/桌面/折痕不参与识别（用纸色亮度填掉），避免被当成墨迹。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0.0", ClampMax = "0.10"))
	float MrPaperBorderMarginRatio = 0.05f;

	// ---------------- MR 多帧融合（V1.5，仅在 bUseMrRelief 时生效） ----------------

	/**
	 * 多帧融合总开关。打开后，注视停留期间连续解出的多帧正视纸面图会在
	 * 纸面物理坐标里对齐、亚像素重采样后叠加，补偿单帧分辨率不足。
	 * 输出尺寸与输入帧一致，所有候选框/世界坐标换算不受影响。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief"))
	bool bEnableMrMultiFrameFusion = true;

	/** 融合缓冲最多保留多少帧（越新越优先；超出时丢最旧的） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief && bEnableMrMultiFrameFusion", ClampMin = "1", ClampMax = "16"))
	int32 MrFusionMaxFrames = 8;

	/**
	 * 帧的最大年龄（秒）：最新帧之后超过这个时间没有新帧，旧帧全部作废。
	 * 会话里「求解 + 识别 + 重抓间隔」实测约 1.5~2s，所以默认 3s，
	 * 既能跨几次重抓累积，又不会把很久以前的帧混进来。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief && bEnableMrMultiFrameFusion", ClampMin = "0.3", ClampMax = "10.0"))
	float MrFusionMaxAgeSeconds = 3.0f;

	/**
	 * 累积网格相对参考帧的超采样倍率（1~3）。
	 * 2 = 先在 2 倍网格上叠加，再盒式下采样回原尺寸；网格像素数超过
	 * MrFusionMaxGridPixels 时会自动降到 1。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief && bEnableMrMultiFrameFusion", ClampMin = "1", ClampMax = "3"))
	int32 MrFusionSuperSample = 2;

	/** 融合网格的像素上限（防止大图把内存/耗时拉爆） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief && bEnableMrMultiFrameFusion", ClampMin = "100000", ClampMax = "4000000"))
	int32 MrFusionMaxGridPixels = 1200000;

	/** 与参考帧的墨量 NCC 低于该值的帧被拒绝（0.6 ≈ 基本对齐） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief && bEnableMrMultiFrameFusion", ClampMin = "0.0", ClampMax = "0.99"))
	float MrFusionMinNCC = 0.6f;

	/** 帧间平移搜索半径（输入图像素）；纸面位姿已做主要对齐，这里只补残差（法线抖动 ~4° 约合 6~8px） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief && bEnableMrMultiFrameFusion", ClampMin = "0", ClampMax = "24"))
	int32 MrFusionSearchPixels = 8;

	/**
	 * MR 实时路径的字块材质覆盖（可选）。
	 * 留空：用 GlyphSourceMaterial（M_CalliGlyphInk）并关掉它的提亮项；
	 * 指定：完全用这里给的材质，参数一律不动。
	 * 图片识别链路永远不用这个字段。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief"))
	UMaterialInterface* MrGlyphMaterial = nullptr;

	/**
	 * MR 字块材质微调：把 InkGlow 压到 0、提高粗糙度、压低高光。
	 * 白边就是 M_CalliGlyphInk 的提亮项打在陡峭侧壁上的结果，关掉它墨色才回得来。
	 * 只在没有指定 MrGlyphMaterial 时生效。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief"))
	bool bMrTuneGlyphMaterial = true;

	/**
	 * MR 字块总厚度 = 实测笔画宽 × 该比例。
	 * 默认 1.0，与图片识别链路（FCalliMeshBuilder::Build）完全一致：
	 * 厚度等于笔画宽、正面平顶 + 垂直侧壁，侧壁能吃到光，才有「厚墨」的观感。
	 * 调小（如 0.3）会退回薄片，正面几乎看不出厚度。
	 *
	 * 注：这里换了属性名（原 MrReliefHeightRatio），避免蓝图里序列化的旧默认值 0.3 覆盖新默认。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0.05", ClampMax = "2.0"))
	float MrGlyphThicknessRatio = 1.0f;

	/** 兜底墨色（线性 RGB）：采集色估计失败时使用；同时用于边缘提亮项 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief"))
	FLinearColor MrInkColor = FLinearColor(0.f, 0.f, 0.f, 1.f);

	/** MR 字块墨色来源：逐像素归一化（默认，保留浓淡/飞白）/ 整字稳健色 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief"))
	ECalliMrInkColorMode MrInkColorMode = ECalliMrInkColorMode::PerPixel;

	/**
	 * 估采集墨色时取「字块内最暗的这一比例」像素做中位色。
	 * 0.05 ≈ 笔画芯；调大更稳但更浅，调小更黑但更容易被噪点带偏。
	 * 默认 0.1：真机细笔实测，0.05 会让墨色端点偏黑、丢掉淡墨层次。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0.02", ClampMax = "0.2"))
	float MrCapturedInkDarkRatio = 0.1f;

	/**
	 * 外缘提亮系数（>=1）：密度纹理从芯到边逐渐乘上它，形成一圈很弱的倒角。
	 * 1.35 ≈ 默认（外缘比芯浅约 35%，芯最暗）。1.0 = 全平。
	 * 注意方向：芯必须最暗；如果让外缘更暗，看起来就是空心描边。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "1.0", ClampMax = "2.5"))
	float MrBevelLighten = 1.35f;

	// ------------------------------------------------------------------ 空隙

	/**
	 * MR 轮廓高度阈值（0~1）。几何从这里切开：低于它的密度不算墨。
	 * 调大 → 笔画变细、空隙变多；调小 → 笔画变粗、空隙被填。
	 * 默认 0.1：细笔实测值，笔画间隙和饱满度比较平衡；想更细就往 0.15~0.30 调。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格|空隙",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0.05", ClampMax = "0.7"))
	float MrOutlineDensity = 0.1f;

	/**
	 * MR 淡墨外扩：确认墨迹外这个倍数 × 笔画宽的淡墨也算笔迹。
	 * 调大 → 笔画更饱满、空隙更少；调小 → 空隙更多、细笔画容易断。
	 * 默认 0.5：细笔实测值，避免相邻笔画被外扩糊成一块（2.2 时实测会粘连）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格|空隙",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0", ClampMax = "4.0"))
	float MrDensitySpillRatio = 0.5f;

	/** MR 淡墨亮度下限：调大更保守（空隙多），调小更激进（空隙少）。默认 0.2（细笔实测值） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格|空隙",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0", ClampMax = "0.4"))
	float MrWeakDensityFloor = 0.2f;

	/**
	 * 墨色软门限（逐像素路径和兜底路径都生效）。
	 *
	 * 每个纹素先算出「比纸暗了多少」：
	 *   RawT = (纸亮度 - 像素亮度) / (纸亮度 - 墨芯亮度)   // 0 = 纸，1 = 墨芯
	 * 再把它经 smoothstep(Low, High) 映射成「墨的浓度」T，颜色 = lerp(纸色, 墨色, T)。
	 * 所以 Low 以下是纸色、High 以上才是满墨，中间是一条渐变的淡墨带：
	 *   High 越小 → 稍微暗一点就变纯墨（字迹发死、太黑）；越大 → 淡墨/枯笔保留得越多。
	 * 想要「还原真实笔迹的浓淡」，默认 Low 0.1 / High 0.8（细笔实测值）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格|空隙",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0", ClampMax = "1"))
	float MrInkGateLow = 0.1f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 网格|空隙",
		meta = (EditCondition = "bUseMrRelief", ClampMin = "0", ClampMax = "1"))
	float MrInkGateHigh = 0.8f;

	/** 自动生成的密度纹理（仅 MR 路径，Transient） */
	UPROPERTY(Transient)
	UTexture2D* MrInkTexture = nullptr;

	/**
	 * 线的最短长度 = 该比例 × 图高（竖线）/ 图宽（横线）。默认 0.30。
	 *
	 * 调小：能抓到被字压断的短线，但太小会开始误伤长笔画（单笔长度一般不超过一个字高）；
	 * 调大：只处理整页连续的长线，最安全，但照片里被字切断的线会漏抓。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bRemoveRulingLines", ClampMin = "0.10", ClampMax = "0.95"))
	float RulingLineMinLengthRatio = 0.30f;

	/**
	 * 容许的最大倾斜角（度）：纸斜着拍时格线在图像里也是斜的，按 ±该角度搜索斜向长条。默认 25。
	 * 调大：能处理更歪的纸（耗时略增，也更容易把又长又斜的笔画算进去）；调小：更保守。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bRemoveRulingLines", ClampMin = "0", ClampMax = "44"))
	float RulingLineMaxTiltDegrees = 25.f;

	/**
	 * 线的最粗宽度（像素）。距离变换半径 ≤ 该值的一半才算「线」。默认 3。
	 * 印刷格线一般 1~2px；调大能处理较粗的分割线，但细线条（牵丝、飞白）被误删的风险会上升。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线",
		meta = (EditCondition = "bRemoveRulingLines", ClampMin = "1", ClampMax = "12"))
	float RulingLineMaxThicknessPixels = 3.f;

	/** 是否处理竖线（竖排稿纸、朱丝栏主要是竖线） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线", meta = (EditCondition = "bRemoveRulingLines"))
	bool bRemoveVerticalRulingLines = true;

	/** 是否处理横线（横线稿纸、上下边框） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|2 去格线", meta = (EditCondition = "bRemoveRulingLines"))
	bool bRemoveHorizontalRulingLines = true;

	// ------------------------------------------------------------------ 提取

	/** 最多分出多少个字块 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 提取", meta = (ClampMin = "1", ClampMax = "512"))
	int32 MaxGlyphs = 64;

	/**
	 * 竖排（true）/ 横排（false）排版，影响分列方向。
	 *
	 * 默认横排：绝大多数拍照场景（横线稿纸、田字格、整幅作品）都是横排，
	 * 竖排只在写竖幅/竖排信笺时才需要手动打开。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 提取")
	bool bVerticalTextLayout = false;

	/**
	 * 聚类分字的「字内合并」间隙（× 连通域宽度中位数）。
	 *
	 * 米字格相邻字的间隙约 0.15~0.35 字宽：调大（>0.25）容易把旁边的字一起识别成一个字块；
	 * 调小（<0.12）会把左右结构的字（如「明」）劈成两块。单字识别卡字时先调它。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 提取", meta = (ClampMin = "0.0", ClampMax = "0.4"))
	float ClusterMergeGapRatio = 0.15f;

	/**
	 * 碎片合并的并排方向最大间隙（× 该列中位字宽）。
	 *
	 * 用于把「本是一个字却被拆开」的偏旁并回去。默认从 0.35 收紧到 0.22：
	 * 0.35+ 会把米字格里并排的相邻字重新并成一个字块。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 提取", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float FragmentMergeGapRatio = 0.22f;

	/**
	 * 碎片合并后的框尺寸上限（× 该列中位字块尺寸）。
	 *
	 * 默认从 1.6 收紧到 1.35：两个字并起来约 2 倍中位字宽，越小越难把相邻字并成一个框。
	 * 如果正常字的偏旁合并后仍被拆开，适当调大它。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|3 提取", meta = (ClampMin = "1.0", ClampMax = "2.5"))
	float FragmentMergeMaxSizeRatio = 1.35f;

	// ------------------------------------------------------------------ 标记显示

	/** 是否把候选框画在纸面上（编辑器视口/PIE 都能看到，不需要 Tick） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	bool bShowCandidateBoxes = true;

	/**
	 * 是否在纸面上把**源图**铺出来（默认开）。
	 *
	 * 有原图才能直接看出「框有没有盖住字、字有没有漏」，调框也才有参照；
	 * 关掉就只剩悬浮的选框（不推荐）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	bool bShowSourceImage = true;

	/** 原图平面材质（无光照 + 贴图参数 ImageTex）；默认用工程里的 M_CalliImagePlane */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	TObjectPtr<UMaterialInterface> ImagePlaneMaterial;

	/**
	 * 原图平面相对纸面的前后偏移（厘米）。默认 0.3 = 放在选框和 3D 字块的**背后**，
	 * 这样半透明选框还能盖在图上，字块浮雕也不会被图挡住。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	float ImagePlaneOffsetCm = 0.3f;

	/** 候选框颜色（还没生成 3D 字块时） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	FLinearColor CandidateColor = FLinearColor(0.15f, 1.f, 0.45f, 1.f);

	/** 选中/正在拖拽的那个框的颜色 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	FLinearColor SelectedColor = FLinearColor(1.f, 0.75f, 0.1f, 1.f);

	/** 已经生成过 3D 字块的框的颜色（留一条细边，方便再点回去继续调） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	FLinearColor GeneratedColor = FLinearColor(0.35f, 0.7f, 1.f, 0.65f);

	/** 未生成时框内的半透明填充不透明度（0 = 不填，只看边框） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记", meta = (ClampMin = "0.0", ClampMax = "0.8"))
	float CandidateFillOpacity = 0.12f;

	/** 选中时框内的半透明填充不透明度（比未选中的明显一点） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记", meta = (ClampMin = "0.0", ClampMax = "0.8"))
	float SelectedFillOpacity = 0.22f;

	/** 框线宽度（厘米，世界尺度；会随纸张大小/相机远近看起来一致） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记", meta = (ClampMin = "0.02", ClampMax = "2.0"))
	float BoxBorderWidthCm = 0.15f;

	/** 选中时四角把手的边长（厘米） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记", meta = (ClampMin = "0.2", ClampMax = "6.0"))
	float HandleSizeCm = 1.2f;

	/**
	 * 选框材质（半透明、无光照最好）。
	 * 默认用引擎自带的 M_SimpleUnlitTranslucent（参数 Color / Opacity）。
	 * 打包到 PICO 时建议换成工程里自己的无光照半透明材质，并把 Color/Opacity 参数名对上。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	TObjectPtr<UMaterialInterface> CandidateBoxMaterial;

	/**
	 * 纸上区域的宽度（厘米）。仅用于把像素坐标映射到 Actor 正前的虚拟纸面，
	 * 决定画框和目标位置的实际大小；对齐到真实纸张时填真实值。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记", meta = (ClampMin = "1.0", ClampMax = "200.0"))
	float PaperWidthCm = 30.f;

	/** 纸面离 Actor 原点的前后偏移（厘米），避免与其它平面共面闪烁 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|4 标记")
	float PaperOffsetCm = 0.5f;

	// ------------------------------------------------------------------ 交互

	/** 是否允许用指针（鼠标/手柄）调框；关掉就只显示不能拖 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|5 交互")
	bool bEnableCandidateInteraction = true;

	/**
	 * 是否自动从当前视口/PlayerController 取鼠标射线。默认开（编辑器与 PIE 都能直接拖框）。
	 *
	 * 头显里关掉它，改由蓝图每帧调 UpdatePointerRay 传手柄射线 —— 拾取/拖拽用的是同一套代码。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|5 交互")
	bool bAutoPointerFromViewport = true;

	/**
	 * 手指/光标离框角多近（厘米）算「抓到了角把手」。
	 * 太小很难抓，太大会把「整块平移」抢掉；默认 1.6 ≈ 一个指腹。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|5 交互", meta = (ClampMin = "0.2", ClampMax = "8.0"))
	float HandlePickRadiusCm = 1.6f;

	/**
	 * 调框时的最小边长（像素）。防止把框拖成一个点导致密度场退化。
	 * 它挂在源图像素上，换图不用改；默认 6。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|5 交互", meta = (ClampMin = "2", ClampMax = "64"))
	int32 MinCandidateSizePixels = 6;

	// ------------------------------------------------------------------ 3D 字块

	/** 3D 字块材质；默认用工程里的水墨材质 M_CalliInk（和插件单独用 3D 字迹时的观感一致） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|6 3D 字块")
	TObjectPtr<UMaterialInterface> GlyphMaterial;

	/**
	 * 贴源图的字块材质（默认 M_CalliGlyphInk）：和插件 ACalliCalligraphyActor 用同一套做法——
	 * BaseColor = ImageTex（整幅源图）的 RGB，网格 UV 换算成整幅图坐标，
	 * 所以字块表面就是纸上墨迹原本的颜色。为空时退回 GlyphMaterial。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|6 3D 字块")
	TObjectPtr<UMaterialInterface> GlyphSourceMaterial;

	/** 单个字的三面预算：轮廓点数上限 = 预算 / 7（再夹到 24~180） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|6 3D 字块", meta = (ClampMin = "64", ClampMax = "200000"))
	int32 TriangleBudgetPerGlyph = 20000;

	/** 是否给生成的 3D 字块开查询碰撞（想用手柄直接指到已生成的字上时打开） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|6 3D 字块")
	bool bEnableGlyphCollision = false;

	/**
	 * 厚度夸张倍数：只放大厚度方向，字形平面尺寸不变。
	 * MR 实时字块：总厚度 = 笔画宽 × MrGlyphThicknessRatio(1.0) × 本倍数；
	 * 1 = 默认（与图片识别一致，约等于笔画宽）；2~3 = 更厚的墨块。
	 * 图片识别路径（Build）不使用本参数。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CalliScan|6 3D 字块", meta = (ClampMin = "0.3", ClampMax = "10.0"))
	float GlyphReliefScale = 1.0f;

	/** 当前字块抬升高度（厘米，沿纸面法线朝观察者）；0 = 贴在纸面上 */
	UPROPERTY(BlueprintReadOnly, Category = "CalliScan|6 3D 字块")
	float GlyphLiftCm = 0.0f;

	/** 设置抬升高度（厘米），立刻更新所有已生成字块的位置 */
	UFUNCTION(BlueprintCallable, Category = "CalliScan|6 3D 字块")
	void SetGlyphLiftCm(float InLiftCm);

protected:
	virtual void BeginPlay() override;

	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	virtual void Tick(float DeltaSeconds) override;

#if WITH_EDITOR
	/** 在详情面板改了纸张宽度/颜色/显隐等参数后，立刻刷新选框和已生成字块的位置 */
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	/** 处理后台线程交回来的结果（整份 Result 缓存下来，用户调框后要重新取密度场） */
	void ApplyScanResult(int32 InGeneration, bool bSuccess, const FString& Error, const FString& Diagnostic,
		FString LineDiagnostic, FCalliColorImage&& InColor, FCalliExtractResult&& InResult);

	/** 每帧（含编辑器）由指针组件调用：自动取鼠标射线并驱动拾取/拖拽 */
	void PollPointerFromViewport();

	/** 统一的「射线 → 纸面像素 → 拾取/拖拽」入口 */
	void HandlePointerRay(const FVector& WorldOrigin, const FVector& WorldDirection, bool bPrimaryPressed);

	/** 已经换算到纸面像素之后的按下/拖动/松开状态机 */
	void HandlePointerPixel(const FVector2D& Pixel, bool bPrimaryPressed);

	/** 结束当前拖拽：按此刻的框立即生成 3D 字块（单击没拖动也算「确认这个框」） */
	void EndDragIfAny();

	/** 按当前拖拽模式更新被拖的框（像素坐标，已夹在图像范围内） */
	void ApplyBoxDrag(const FVector2D& Pixel);

	/** 当前指针落在哪个候选上：先查「选中框的四角把手」，再查整框；返回 -1 = 没命中 */
	int32 FindCandidateAtPixel(const FVector2D& Pixel, ECalliScanDragMode& OutMode, int32& OutCorner) const;

	/** 选中某个候选（会刷新新旧两个框的颜色）；Index = -1 取消选中 */
	void SelectCandidate(int32 Index);

	/** 给某一个候选建/更新纸面选框网格 */
	void UpdateCandidateVisual(int32 Index);

	/** 刷新全部选框（换颜色/开关显示时用） */
	void RefreshAllVisuals();

	/** 按缓存的源图重建「原图平面」（扫描结束、改纸张宽度、开关显示时调用） */
	void RebuildImagePlane();

	/** 拆掉原图平面（ClearCandidates / 重新扫描前调用） */
	void DestroyImagePlane();

	/** 按当前框生成某一个候选的 3D 字块（先拆掉旧的）；失败返回 false */
	bool GenerateGlyphForCandidate(int32 Index);

	/** 拆掉某个候选已生成的 3D 字块 */
	void RemoveGeneratedGlyph(int32 Index);

	// ---- 逐字扫描会话（新功能，都不参与老路径；开关默认关时这些函数不会被调用）----

	/** 把当前候选里已生成的 3D 字块转到「跨轮保留」列表（新一轮扫描结果到达时用） */
	void RetainGeneratedGlyphs();

	/** 销毁并清空「跨轮保留」的 3D 字块 */
	void DestroyRetainedGlyphs();

	/** 把抬升高度应用到「跨轮保留」的 3D 字块 */
	void ApplyGlyphLiftToRetained();

	/** 世界坐标 → 纸面像素坐标（射线与纸面平面求交）；返回 false = 射线与纸面平行/在背后 */
	bool RayToPaperPixel(const FVector& WorldOrigin, const FVector& WorldDirection, FVector2D& OutPixel) const;

	/** 纸面像素 → Actor 局部（Y=右、Z=上，单位厘米） */
	FVector2D PixelToPaperLocal(const FVector2D& Pixel) const;

	/** 一个源图像素对应多少厘米（优先用 SourceMmPerPixel；没填时才退回「整幅图宽铺满 PaperWidthCm」） */
	float PixelsToCm() const;

	/** 指针组件每帧回调本 Actor 的交互逻辑 */
	friend class UCalliScanPointerComponent;

	bool bHasResult = false;
	FString LastDiagnostic;

	int32 CachedImageWidth = 0;
	int32 CachedImageHeight = 0;

	/** 整份提取结果（Density / Glyphs / Width / Height）——用户调完框要按他的框重新取密度场 */
	FCalliExtractResult CachedResult;

	/**
	 * 扫描时读到的彩色源图（喂给原图平面）。
	 * 留在内存里是为了改纸张宽度/开关显示时不用重新读盘就能重建平面。
	 */
	FCalliColorImage CachedColor;

	/** 原图平面组件（惰性创建，纸张宽度改变时可复用） */
	TObjectPtr<UProceduralMeshComponent> ImagePlaneComponent;

	/** 源图纹理（UObject，只能在游戏线程创建，尺寸不变时复用） */
	TObjectPtr<UTexture2D> SourceTexture;

	/**
	 * 取（必要时创建）整幅彩色源图的纹理。原图平面和 3D 字块的原色贴图共用这一张：
	 * 字块的网格 UV 是「整幅图归一化坐标」，只有整幅纹理才对得上（裁切小图会错位）。
	 */
	UTexture2D* EnsureSourceTexture();

	/**
	 * 用「这个字自己的密度场」生成一张墨色纹理（仅 MR 实时路径）。
	 * 整字模式：整张纹理是同一个采集墨色（或兜底色）。
	 * 逐像素模式：每个像素按「纸色→墨芯色」归一化，保留浓淡/飞白。
	 * 纹理尺寸 = 字块框尺寸，UV 直接用网格自带的 0~1，不再需要整幅图坐标。
	 */
	UTexture2D* EnsureMrInkTexture(const TArray<float>& Density, int32 W, int32 H,
		bool bPerPixelColor, const FLinearColor& InkColor, const FLinearColor& PaperColor,
		const FCalliColorImage* ColorSource, const FCalliGlyphBox& Box);

	/**
	 * 从采集彩色图里估这个字的稳健墨色与纸色：
	 * 墨色 = 框内最暗 DarkRatio 的像素（排掉高彩度）的中位 RGB；
	 * 纸色 = 框内最亮 20% 像素的中位 RGB。
	 * 框里几乎没有暗像素时返回 false（调用方回退到 MrInkColor）。
	 */
	bool EstimateMrInkColorFromCapture(const FCalliColorImage& Color, const FCalliGlyphBox& Box,
		float DarkRatio, FLinearColor& OutInk, FLinearColor& OutPaper) const;

	/** 所有候选 + 用户调整状态 */
	TArray<FCalliScanCandidate> Candidates;

	/**
	 * MR 多帧融合缓冲（V1.5）：最近若干个成功求解的纸面帧，按时间从旧到新。
	 * 只在游戏线程读写（Push / ScanFromColorImage / Clear 都在游戏线程调用）。
	 */
	TArray<FCalliMrScanFrame> MrScanFrames;

	/** 融合完成后的裁切框（只有融合成功时用） */
	FCalliGlyphBox MrScanCropBox;
	bool bHasMrScanCropBox = false;

	/**
	 * 跨轮保留的 3D 字块（bKeepGeneratedGlyphsOnRescan 打开时，重新扫描不会拆掉它们）。
	 * 逐字扫描会话里，一个字达标生成后就会一直留在纸面上。
	 */
	TArray<TWeakObjectPtr<UCalliGlyphComponent>> RetainedGlyphs;

	/**
	 * 字块 → 抓取组件。字块被拆掉时必须同步清理：
	 * 代理盒是字块的子组件，字块没了它就会变成孤儿组件留在 Actor 上。
	 */
	TMap<TWeakObjectPtr<UCalliGlyphComponent>, FCalliGlyphGrabSet> GlyphGrabSets;

	/** PICO 手部追踪捏合抓取驱动（首次 EnableGlyphGrab 时创建） */
	UPROPERTY(Transient)
	TObjectPtr<UCalliPicoGrabComponent> GlyphPicoGrabber = nullptr;

	/**
	 * 手里 3D 字当前吸附到的虚拟纸。被手抓着且靠近纸面时每帧刷新；
	 * 松手（不再是 Grabbed）时按这张纸落成 2D 墨迹。用弱引用，纸被销毁不会悬空。
	 */
	TMap<TWeakObjectPtr<UCalliGlyphComponent>, TWeakObjectPtr<ACalliMountActor>> GlyphSnapTargets;

	/** 已经由「落纸吸附」点亮边框的纸（每帧按需复位，避免和别的交互抢高亮） */
	TSet<TWeakObjectPtr<ACalliMountActor>> PlacementHighlightedPapers;

	// ---- 3D 字落到虚拟纸 ----

	/** 每帧（PostPhysics）：抓着的字靠近纸面就吸附，松手时落成纸上 2D 墨迹 */
	void UpdateGlyphPlacement();

	/** 找字块附近最合适、且吸附判定成功的可放置纸；成功时给出吸附位姿 */
	ACalliMountActor* FindPlacementPaper(const UCalliGlyphComponent* Glyph, FTransform& OutSnapped) const;

	/** 松手落纸：把字对应的墨迹写进纸，然后销毁原 3D 字块（搬移） */
	void CommitGlyphPlacement(UCalliGlyphComponent* Glyph, ACalliMountActor* Paper);

	/**
	 * 字块 → 生成时创建的动态材质实例。
	 * MID 的 Outer 是字块组件，字块销毁时会被 GC；这张表只负责给蓝图查询。
	 */
	TMap<TWeakObjectPtr<UCalliGlyphComponent>, TWeakObjectPtr<UMaterialInstanceDynamic>> GeneratedGlyphMIDs;

	/** 字块 → 比对快照（生成时写入，字块销毁时同步移除） */
	TMap<UCalliGlyphComponent*, FCalliGlyphCompareData> GlyphCompareData;

	/** 相似度单条缓存：签名不可变，同一对字迹重复查询直接返回（含旋转搜索，较重） */
	mutable TWeakObjectPtr<UCalliGlyphComponent> SimilarityCacheA;
	mutable TWeakObjectPtr<UCalliGlyphComponent> SimilarityCacheB;
	mutable float SimilarityCacheValue = -2.0f;

	void ClearGlyphGrabSet(UCalliGlyphComponent* Glyph);
	void ClearAllGlyphGrabSets();

	/** 当前选中的候选；-1 = 没选中 */
	int32 ActiveCandidateIndex = INDEX_NONE;

	// ---- 拖拽状态（都在像素坐标里）
	ECalliScanDragMode DragMode = ECalliScanDragMode::None;
	int32 DragCandidateIndex = INDEX_NONE;
	/** 正在拖的角：0=左上 1=右上 2=右下 3=左下；-1 = 平移 */
	int32 DragCorner = -1;
	FVector2D DragStartPixel = FVector2D::ZeroVector;
	FCalliGlyphBox DragStartBox;

	/** 上一帧指针是否按下（用来识别「刚按下 / 刚松开」） */
	bool bPointerWasPressed = false;

	/** PIE 里鼠标指针被隐藏时只提示一次 */
	bool bWarnedNoMousePointer = false;

	/** 代数：每次 Scan 递增，回来晚的旧结果直接丢弃 */
	int32 Generation = 0;

public:
	/**
	 * 源图一个像素对应多少毫米（由调用方按双目解算结果填，0 = 没填）。
	 *
	 * 为什么需要它：PixelsToCm 原来的换算是「整幅图宽铺满 PaperWidthCm」，
	 * 这只有在识别区域正好等于整张纸时才成立。逐字扫描的识别区域只是纸的一块
	 * （真机实录 6~8cm），按纸宽换算会把字块的位置和尺寸同时放大/缩小，
	 * 表现就是「小字被做成大字、位置也不对」。填了真实 mm/px 就直接用真实比例。
	 */
	UPROPERTY(EditAnywhere, Category = "Calli3D|纸面")
	float SourceMmPerPixel = 0.0f;
};

/**
 * 只为了「在编辑器里也能逐帧跑交互」而存在的空壳组件。
 *
 * 为什么需要它：UE5 的 AActor 在编辑器视口里**不会 Tick**（只有 UActorComponent 有 bTickInEditor）。
 * 所以把「每帧取鼠标射线、驱动候选框拖拽」放在这个组件里，运行时（PIE/头显）也是它，
 * 行为在编辑器和运行时完全一致。
 */
UCLASS(ClassGroup = (Calli3D), meta = (BlueprintSpawnableComponent))
class CALLI3D_API UCalliScanPointerComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UCalliScanPointerComponent(const FObjectInitializer& ObjectInitializer);

	virtual void TickComponent(float DeltaTime, ELevelTick TickType,
		FActorComponentTickFunction* ThisTickFunction) override;
};
