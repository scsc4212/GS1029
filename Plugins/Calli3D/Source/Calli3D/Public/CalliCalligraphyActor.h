#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Calli3DTypes.h"
#include "Calli3DMeshBuilder.h"
#include "CalliCalligraphyActor.generated.h"

class UCalliArtworkAsset;
class UCalliGlyphComponent;
class UMaterialInterface;
class UMaterialInstanceDynamic;
class UProceduralMeshComponent;
class UTexture2D;
class UBoxComponent;
class UCalliPicoGrabComponent;

/**
 * 图片上的一段文字区域。
 * 竖排时：右 = 最右那列（标题/作者），左 = 最左那列（署名），中间 = 其余各列。
 */
UENUM(BlueprintType)
enum class ECalliTextRegion : uint8
{
	/** 左/中/右三段全部 */
	All UMETA(DisplayName = "全部"),
	/** 最左那列（竖排里是署名列） */
	Left UMETA(DisplayName = "最左列"),
	/** 两端之间的所有列 */
	Middle UMETA(DisplayName = "中间列"),
	/** 最右那列（竖排里是标题/作者列） */
	Right UMETA(DisplayName = "最右列")
};

/**
 * 后台线程算完、准备交给游戏线程建组件的整批结果。
 * 里面全是 POD（不碰任何 UObject），后台线程可以安全写，游戏线程只读。
 */
struct FCalliBuildResult
{
	/** 发起时的代数；游戏线程拿到后对不上就丢弃（Actor 已销毁时也靠它兜底） */
	int32 Generation = 0;

	bool bSuccess = false;
	FString Error;
	FString Diagnostic;

	int32 ImageWidth = 0;
	int32 ImageHeight = 0;
	FCalliGrayImage Source;
	/** 原始彩色像素（和 Source 同尺寸），用于图片平面 / 字块显示原图颜色 */
	FCalliColorImage Color;

	/** W*H，0=背景 1=笔画。只用来生成「隐藏文字」用的区域遮罩贴图 */
	TArray<uint8> Mask;

	float StrokeWidthPx = 1.f;
	/** 实际生效的每字面预算（总预算开着时会被压低） */
	int32 EffectiveBudgetPerGlyph = 0;
	int32 OverBudgetCount = 0;
	int32 TotalTriangles = 0;

	/** 与 Meshes 一一对应 */
	TArray<FCalliGlyphBox> Boxes;
	TArray<FCalliMeshData> Meshes;

	/**
	 * 与 Boxes 一一对应的列号（提取阶段按墨量投影列带算出，同列同号）。
	 * 为空 = 提取阶段没给出，建列时退回按 bbox 重叠自行聚类。
	 */
	TArray<int32> GlyphColumns;
};

/** 一列（竖排）或一行（横排）字块，按阅读顺序从起始边往结束边排 */
struct FCalliColumn
{
	/** 列内字块索引，按阅读顺序（竖排从上到下，横排从左到右） */
	TArray<int32> GlyphIndices;

	/** 沿「列宽方向」的像素区间（竖排是 X，横排是 Y），用于聚类 */
	int32 MinAlong = 0;
	int32 MaxAlong = 0;

	/** 聚类时累加的列中心，最后除以字块数得到 Center */
	float SumCenter = 0.f;
	/** 列中心（竖排是 X，横排是 Y） */
	float Center = 0.f;
};

/** 一个字块从原位飞到图片边缘的过程 */
struct FCalliGlyphFlight
{
	int32 GlyphIndex = INDEX_NONE;
	bool bActive = false;

	/** 起飞延迟（秒）：离图心越远越晚飞，形成由内向外的一波 */
	float Delay = 0.f;
	/** 飞行时长（秒） */
	float Duration = 1.f;
	float Elapsed = 0.f;

	/** 起点 / 贝塞尔控制点 / 落点，都是相对原图平面的像素坐标 */
	FVector Start = FVector::ZeroVector;
	FVector Control = FVector::ZeroVector;
	FVector Target = FVector::ZeroVector;

	/** 落定后的翻滚角（绕面板法线，单位度），飞行途中从 0 插值到它 */
	float SpinDeg = 0.f;

	/**
	 * true = 这是「落点重叠」的补位飞行：只沿向外方向平移一小段，不重播翻转/回弹，
	 * 落定后会再触发一次重叠检测。
	 */
	bool bOverlapResolve = false;
};

/**
 * 一个字块从当前位置「回到出生位置」的过程。
 *
 * 和 FCalliGlyphFlight 是两条互不相干的队列：Flight 管「从出生位置飞出去」，
 * Return 管「从外面飞回来」，所以回位可以打断某个正在散开的字，而不影响其它字。
 */
struct FCalliGlyphReturn
{
	int32 GlyphIndex = INDEX_NONE;
	/** 目标格子所属的字块索引（用来查那一格的遮挡面片）；INDEX_NONE = 回自己 */
	int32 TargetGlyphIndex = INDEX_NONE;
	/** 本次动画时长（秒）；<= 0 时直接落位 */
	float Duration = 0.8f;
	float Elapsed = 0.f;

	/** 起点（调用瞬间的位置）/ 贝塞尔控制点 / 出生位置，都是相对原图平面的像素坐标 */
	FVector Start = FVector::ZeroVector;
	FVector Control = FVector::ZeroVector;
	FVector Target = FVector::ZeroVector;

	/** 起点翻滚角（度，绕面板法线）；RollDeltaDeg 是「从它转到 0」的最短角差 */
	float StartRollDeg = 0.f;
	float RollDeltaDeg = 0.f;

	/** 起点缩放（标题列弹出到一半时被叫回来，会从这里接着过渡到 1） */
	float StartScale = 1.f;

	/** 落定回调要带给蓝图的那块遮挡面片（调用时从「未归位」数组里取出的那个）。弱引用：面片中途被销毁也不会悬空 */
	TWeakObjectPtr<UProceduralMeshComponent> Cover;
};

/**
 * 「最后两个字」的连带归位：延时一段时间后自动触发一次 ReturnGlyphHome。
 * 延时通常取当前那个字动画时长的一半，让最后两个字一前一后错开收回去。
 */
struct FCalliPendingReturn
{
	/** 要移动的字块索引 */
	int32 GlyphIndex = INDEX_NONE;
	/** 目标格子所属的字块索引；INDEX_NONE = 回自己的出生位置 */
	int32 TargetIndex = INDEX_NONE;
	/** 还剩多少秒触发；<= 0 的那一帧就触发 */
	float Remaining = 0.f;
	/** 触发时用的动画时长（沿用触发它的那一次手动调用的时长，保证两次速度一致）；< 0 = 用 GlyphReturnSeconds */
	float Duration = -1.f;
};

/**
 * 某个 3D 字迹「回位落定」时广播。
 *
 * Glyph：归位的那块 3D 字迹组件。
 * Cover：它这次**落进去的那一格**对应的遮挡面片组件 —— 不一定是这个字迹自己出生时的那块。
 *        例：ReturnGlyphHome(A, B) 让 A 落进 B 的格子，这里给的就是 B 那格的面片。
 *        那一格没有面片时（最左列 / 最右列不生成面片，或还没调 CoverInk）为空。
 */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(
	FCalliGlyphReturnedEvent, UCalliGlyphComponent*, Glyph, UProceduralMeshComponent*, Cover);

/** 图片文字某个区域（左/中/右）的隐藏进度 */
struct FCalliTextFade
{
	/** 当前值：0 = 完全显示原图文字，1 = 完全隐藏 */
	float Value = 0.f;
	float StartValue = 0.f;
	float Target = 0.f;
	float Elapsed = 0.f;
	/** 本次过渡时长（秒）；0 = 立即到位 */
	float Duration = 0.f;
};

/**
 * 书法图片 -> 3D 浮雕字迹 的总控 Actor。
 *
 * 典型蓝图流程：
 *   1. BeginPlay 里调 HideImageText() 把图片上的文字全部藏掉（空白纸起步）；
 *   2. CoverInk() 给中间列每字生成一块遮挡面片（可见 + 查询碰撞）；
 *   3. ActivateGlyphs() 全部字块 3D 化：最右列隐藏、最左列原地、中间列飞到图片边缘；
 *   4. ShowTitleGlyphs() 显示最右列的 3D 字；
 *   5. RestoreImageText(区域) 想恢复哪段原图文字就调哪段。
 *
 * 每个字生成一个 UCalliGlyphComponent，按原图排版摆在一起。
 */
UCLASS(BlueprintType, Blueprintable)
class CALLI3D_API ACalliCalligraphyActor : public AActor
{
	GENERATED_BODY()

public:
	ACalliCalligraphyActor();

	virtual void BeginPlay() override;

	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	virtual void Tick(float DeltaSeconds) override;

	/** 重新读图、提取、重建；只重建原图平面和纹理，3D 字块等 ActivateGlyphs 再建 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void Rebuild();

	/** 清掉已生成的 3D 字块、遮挡面片和原图平面网格 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void ClearGlyphs();

	/** 上一次的提取结果摘要（调试用） */
	UFUNCTION(BlueprintPure, Category = "Calli3D")
	FString GetLastDiagnostic() const { return LastDiagnostic; }

	// ------------------------------------------------------------------ 文字流程

	/**
	 * 把图片上的「全部文字」按材质遮罩慢慢藏掉（时长 = TextHideSeconds）。
	 * 只改图片平面的材质参数，不动几何；蓝图 BeginPlay 里调一次即可。
	 * 若贴图还没生成完，调用会先记下目标值，等重建完成后自动生效。
	 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void HideImageText();

	/**
	 * 把指定区域的原图文字慢慢显示回来（时长 = TextRestoreSeconds），3D 字块不受影响。
	 * Region：All/Left/Middle/Right，对应「全部 / 最左列 / 中间列 / 最右列」。
	 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void RestoreImageText(ECalliTextRegion Region);

	/**
	 * 拿到某块遮挡面片的动态材质实例（每块面片都有一份独立的 MID）。
	 *
	 * 用法：按射线/手柄选中一块面片（或者用 FindGlyphForCover 找到面片），
	 * 把它传给本节点，拿回 MID 后直接 SetScalarParameterValue / SetVectorParameterValue
	 * 改颜色、透明度、发光等 —— 只影响这一块，别的面片不受影响。
	 *
	 * 返回空的情况：传进来的不是本 Actor 的面片、面片已被销毁、或 OccluderMaterial 没指定。
	 */
	UFUNCTION(BlueprintPure, Category = "Calli3D|交互")
	UMaterialInstanceDynamic* GetCoverMaterialInstance(UProceduralMeshComponent* Cover) const;

	/**
	 * 拿到某块 3D 字迹的动态材质实例（每块字迹都有一份独立的 MID）。
	 *
	 * 用法：把选中的字块组件传进来，拿回 MID 后直接改颜色/透明度/发光等参数，
	 * 只影响这一块字，别的字不受影响。与遮挡面片用的是同一个套路。
	 *
	 * 返回空的情况：传进来的不是本 Actor 的字块、字块还没建（未 ActivateGlyphs）、
	 * 或既没有 GlyphSourceMaterial 也没有 GlyphMaterial。
	 */
	UFUNCTION(BlueprintPure, Category = "Calli3D|交互")
	UMaterialInstanceDynamic* GetGlyphMaterialInstance(UCalliGlyphComponent* Glyph) const;

	/**
	 * 给中间列的每个字块生成一块面片，盖在图片对应位置上（两端的最左/最右列不生成）。
	 * 面片材质用 OccluderMaterial；面片开 QueryOnly 碰撞，可被射线/手柄指到。
	 * 每块面片会各自复制一份材质实例（MID），供蓝图单独改材质效果。
	 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void CoverInk();

	/**
	 * 全部字块 3D 化（独立组件）：
	 *   最右列 → 建好但隐藏；最左列 → 原地显示；中间列 → 飞到图片四边随机落点。
	 * 只能在 Rebuild 完成后调用；重复调用会被忽略。
	 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void ActivateGlyphs();

	/** 显示最右列（标题/作者）的 3D 字块，带缩放弹出（时长 = TitleRevealSeconds） */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Calli3D|流程")
	void ShowTitleGlyphs();

	/** 重建数据是否已就绪（Rebuild 是否已完成） */
	UFUNCTION(BlueprintPure, Category = "Calli3D|流程")
	bool IsBuildReady() const { return CachedResult.bSuccess && CachedResult.Meshes.Num() > 0; }

	/**
	 * 用遮挡面片查它对应的 3D 字块组件；没对应关系时返回 nullptr。
	 * 对应关系在 ActivateGlyphs 时按字块索引配对建立。
	 */
	UFUNCTION(BlueprintPure, Category = "Calli3D|交互")
	UCalliGlyphComponent* FindGlyphForCover(UProceduralMeshComponent* Cover) const;

	/**
	 * 判断两个 3D 字块组件是不是「同一个汉字」（几何相似度 >= GlyphSameCharThreshold）。
	 *
	 * 用途：玩法里要「把两个字配成一对」「选出一对相同的字」时直接用这个。
	 * 只支持同一个 Actor 里的组件；传空指针 / 不属于本 Actor / 签名还没建好时返回 false。
	 * 注意：这是形状近似，不认字义 —— 形近字可能误判成同一个，见阈值参数说明。
	 */
	UFUNCTION(BlueprintPure, Category = "Calli3D|交互")
	bool AreGlyphsSameCharacter(UCalliGlyphComponent* GlyphA, UCalliGlyphComponent* GlyphB) const;

	/**
	 * 两个字块的原始相似度分数（0..1，1 = 完全重合）。
	 * 蓝图里想自己定阈值（比如按玩法分档）就用它；不想自己判断就直接用 AreGlyphsSameCharacter。
	 * 传空指针 / 不属于本 Actor / 签名还没建好时返回 0。
	 */
	UFUNCTION(BlueprintPure, Category = "Calli3D|交互")
	float GetGlyphSimilarity(UCalliGlyphComponent* GlyphA, UCalliGlyphComponent* GlyphB) const;

	/**
	 * 让某一个 3D 字块「从当前位置飞向另一个字块的位置」，带弧线 + 缩放回弹 + 转正动画。
	 *
	 * 典型用途：图上有两个相同的字（比如两个「月」），其中一个被拖走了，
	 * 要让它回到「另一个月所在的那一格」—— 这时就把另一个月当作目标字传进来。
	 *
	 * GlyphToMove：要移动的那个组件（从 GlyphComponents 里取，或 FindGlyphForCover 查到的那个）。
	 * TargetGlyph：提供目标位置的参照组件，它自己不动。
	 *   传空（None）= 回自己的出生位置，即老行为；
	 *   传自己和 GlyphToMove 相同 = 同样回自己的出生位置。
	 *   目标位置取的是参照字的**出生位置**（它在本图上所属格子的中心），
	 *   与参照字此刻被拖到哪无关；落定姿态 = 参照字的出生姿态（正、100% 缩放）。
	 * Duration：本次动画时长（秒）。传负数（默认 -1）= 用 GlyphReturnSeconds；传 0 = 瞬间传回。
	 *
	 * 返回 true = 已经起飞或已经落位；false = 组件为空 / 不属于本 Actor / 还没 ActivateGlyphs。
	 *
	 * 同一个字块重复调用：只保留最新一次，从「当下这一刻的位置」重新起弧，不排队。
	 * 它原本正在进行的散开飞行会被立刻打断（从当前位置接着回位，位置不会跳变）；
	 * 若它当时被隐藏着（标题列还没亮出来），这里会顺带把它显示出来。
	 *
	 * 「最后两个字」的连带归位（自动，无需额外参数）：
	 * 内部维护一个「还没归位的字迹」数组（ActivateGlyphs 时只放入飞到纸边的那批）。
	 * 每次调用都会把本次这个从数组里取走，于是：
	 *   - 取走之后数组还剩 1 个 → 它就是最后一个，本次飞到**动画时长一半**时自动把它也送回去；
	 *   - 数组空了 → 本次就是最后一个，只送本次；
	 *   - 还剩 2 个以上 → 不动，玩家继续一个一个点。
	 * 判断完全按数组元素走，不受调用顺序、也不受前一个动画还没落定的影响。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli3D|交互")
	bool ReturnGlyphHome(UCalliGlyphComponent* GlyphToMove, UCalliGlyphComponent* TargetGlyph, float Duration = -1.f);

	/** 某个 3D 字迹回位落定时广播（蓝图里 Bind Event）。参数见 FCalliGlyphReturnedEvent 的说明 */
	UPROPERTY(BlueprintAssignable, Category = "Calli3D|交互")
	FCalliGlyphReturnedEvent OnGlyphReturned;

	/**
	 * 所有「飞到纸边」的 3D 字迹都归位后触发（无参数）。
	 *
	 * 蓝图里直接实现这个事件即可，不需要手动绑定。
	 * 触发顺序固定：先广播 OnGlyphReturned，同一次回调里紧接着再触发它。
	 * 整场只触发一次（重复把字拖走再收回不会再报），ActivateGlyphs / ClearGlyphs 时重置。
	 * 没有飞到纸边的字（例如整张图只有标题/署名）时不会触发。
	 */
	UFUNCTION(BlueprintImplementableEvent, Category = "Calli3D|流程")
	void OnAllGlyphsReturned();

	// ------------------------------------------------------------------ 数据资产

	/**
	 * 这幅作品的数据资产实例（图片路径 + 正文列数 + 每列字数 + 作品信息）。
	 *
	 * 这里要拖的是 Content Browser 右键 → Miscellaneous → Data Asset 建出来的「实例」；
	 * 用 Blueprint Class 建出来的只是类模板，选择器里不会列出它。
	 *
	 * 挂上之后：图片路径优先用资产里的 SourceImagePath（资产里留空才回落到下面的 SourceImagePath），
	 * 并且用「正文列数 × 每列字数」强制切字 —— 每个正文列按字数切，一个字一个 3D 组件。
	 * 不挂 = 完全沿用 Actor 上的旧参数，靠纯几何分字。
	 *
	 * 为什么需要：纯几何算法分不清「字内间隙」和「字间间隙」，草书（连笔、没有空白）尤其不行；
	 * 有了已知字数，切字就变成「在墨最薄的位置按数量下刀」，不再靠猜。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|0 数据资产")
	TObjectPtr<UCalliArtworkAsset> ArtworkAsset = nullptr;

	// ------------------------------------------------------------------ 源图

	/** 图片路径。相对路径按 ProjectContentDir / ProjectDir 依次尝试（挂了数据资产时以资产里的路径优先） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|1 源图")
	FString SourceImagePath = TEXT("Calli3D/Images/handwrite_sample.jpg");

	/** 长边上限；0 = 不缩图（只在总像素超 16M 时兜底缩一次） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|1 源图", meta = (ClampMin = "0", ClampMax = "8192"))
	int32 MaxSidePixels = 0;

	/** 是否在字块背后显示原图。关掉后 HideImageText/RestoreImageText 也会失效 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|1 源图")
	bool bShowSourceImage = true;

	/** 原图平面用的材质（无光照 + 贴图参数 ImageTex；要支持隐藏文字还需 TextMaskTex/PaperColor/HideLeft/HideMiddle/HideRight） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|1 源图")
	TObjectPtr<UMaterialInterface> ImagePlaneMaterial = nullptr;

	// ------------------------------------------------------------------ 提取

	/** 核大小随粗估笔画宽度自动放大（关掉就用下面两个固定值） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取")
	bool bAutoKernelSize = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (EditCondition = "!bAutoKernelSize", ClampMin = "3"))
	int32 ClosingKernel = 15;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (EditCondition = "!bAutoKernelSize", ClampMin = "3"))
	int32 SauvolaWindow = 31;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "0.01", ClampMax = "1.0"))
	float SauvolaK = 0.2f;

	/**
	 * 淡墨生长半径 = 该系数 × 实测笔画宽。
	 * 遮罩外的淡墨（枯笔、飞白）只要离确认墨迹在这个半径内、且密度够高就算真笔迹；
	 * 同时字块框也按这个半径放宽。调大能救更远的淡墨，过大时纸纹会被带出来。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "0.0", ClampMax = "12.0"))
	float DensitySpillRatio = 4.0f;

	/**
	 * 淡墨密度下限（无量纲 0..1，按本图画面的墨色深度归一）。
	 * 遮罩外的像素密度要达到它才算淡墨；调小能救更淡的笔迹，但会开始吃进纸纹。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "0.0", ClampMax = "0.6"))
	float WeakDensityFloor = 0.07f;

	/**
	 * 密度场的背景核 = 该系数 × 实测笔画宽（必须比最粗的笔画大）。
	 * 调小会让浓墨被当成背景、贴墨的淡墨被抹平；调大更稳但会削弱局部光照适应。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "2.0", ClampMax = "40.0"))
	float DensityBgKernelRatio = 8.0f;

	/** 连通域面积下限 = 该系数 × 笔画宽²（低于当噪点删掉） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "0.0"))
	float MinBlobStrokeSquares = 0.25f;

	/** 连通域面积上限 = 该系数 × 全图像素（只防极性判反时留下整片黑） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "0.05", ClampMax = "1.0"))
	float MaxBlobCoverage = 0.5f;

	/** 强制指定极性（自动判定失败时用） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取")
	bool bForcePolarity = false;

	/** 与 bForcePolarity 搭配：true = 亮字暗底（碑帖拓片常见） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (EditCondition = "bForcePolarity"))
	bool bInvertImage = false;

	/** 连通域聚类分字（主方案）；关掉改用 XY-cut 兜底 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取")
	bool bUseConnectedCluster = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "1", ClampMax = "512"))
	int32 MaxGlyphs = 64;

	/**
	 * 字块去重：按面积从大到小保留，某块「没被更大框覆盖到的墨量」低于
	 * 该比例 × 自身墨量时判为重复块丢弃（笔迹仍由大框建模，不会缺笔）。
	 * 独立偏旁有自己的墨量，不会被误删。0 = 关闭去重。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取", meta = (ClampMin = "0.0", ClampMax = "0.9"))
	float GlyphDedupMinNovelRatio = 0.15f;

	/**
	 * 同一字碎片合并：开着时，把「本该是一个字、但笔画没连上被拆成几块」的框并回一个框。
	 *
	 * 为什么需要：连通域分字只看墨有没有连上，左右结构的字（明=日+月、静=青+争）
	 * 会被拆成两个框 —— 3D 化后就是两个组件、两块互相重叠的遮挡面片，没法按字交互。
	 * 关掉就回到「拆开就拆开」的旧行为，只在你想保留每一片独立笔迹时用。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取")
	bool bMergeGlyphFragments = true;

	/**
	 * 碎片合并时「并排方向」允许的最大间隙 = 该系数 × 该列中位字块宽。
	 *
	 * 调大：分得更开的偏旁也能并回来（比如笔画特别散的行草）；
	 * 调小：只并几乎贴在一起的碎片，更保守。
	 * 过大会把同一列里左右相邻的两个字并掉，一般保持 0.3~0.4。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取",
		meta = (EditCondition = "bMergeGlyphFragments", ClampMin = "0.0", ClampMax = "1.0"))
	float FragmentMergeGapRatio = 0.45f;

	/**
	 * 碎片合并后框的尺寸上限 = 该系数 × 该列中位字块尺寸。
	 *
	 * 它也负责挡住「把上下相邻两个字并成一个」：两个字叠起来约 2 倍中位字高，超过这个系数就拒绝。
	 * 调大：更容易并回带分离部件的字（如「床」的点 + 广），但极端情况会把两个字并成一个；
	 * 调小：只并尺寸几乎相同的两半。
	 * 1.8 是大小字兼顾的折中：左右偏旁合并后 ≈1 倍字宽没问题，相邻两字 ≈2 倍会被挡住。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取",
		meta = (EditCondition = "bMergeGlyphFragments", ClampMin = "1.0", ClampMax = "2.5"))
	float FragmentMergeMaxSizeRatio = 1.8f;

	/**
	 * 小笔画救回：在「并排方向」上允许离主字块多远 = 该系数 × 中位字高。
	 *
	 * 救回是干什么的：被尺寸过滤掉的独立小笔画（比如「小」右边那一点）如果离某个字块够近，
	 * 就并进那个字块，否则这一笔永远建不出网格。原来只比「到最近字块的距离（0.35 字高，
	 * 不分方向）」，于是夹在正文列右侧的小字标题（「王湾 / 次北固山下」这种，离正文边缘
	 * 约 0.25 字高）会被吸进正文列最边上的字，把字块 bbox 一路撑到隔壁列 ——
	 * 分列时就误判成一列，字数约束随之整体失效。
	 *
	 * 现在单独限一个「并排方向」的上限（默认 0.15 字高），沿阅读方向仍按 0.35 字高。
	 * 调大：更容易救回离得远的散笔，但可能重新吃进隔壁列的小字；
	 * 调小：更保守，宁可丢一个远点的小笔画也不跨列。一般保持 0.12~0.20。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|2 提取",
		meta = (ClampMin = "0.02", ClampMax = "0.60"))
	float SmallStrokeAdoptPerpRatio = 0.15f;

	// ------------------------------------------------------------------ 网格

	/** 一个常规字的世界高度（cm）；所有字按同一比例缩放，保留原图大小差异 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.5"))
	float GlyphHeightCm = 10.f;

	/** 字块总厚度 = 该字实测笔画宽 × 该比例；1.0 = 默认（厚度等于笔画宽），0.3 ≈ 薄墨片 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.0", ClampMax = "4.0"))
	float ReliefHeightRatio = 1.0f;

	/** 最小厚度 = 该字实测笔画宽 × 该比例（极细笔画的厚度下限）；一般不需要动 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float BaseThicknessRatio = 0.1f;

	/** 旧版浮雕肩宽；当前挤出拓扑不使用（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.1", ClampMax = "4.0"))
	float ReliefWidthRatio = 1.0f;

	/**
	 * 倒角半径 = 实测笔画宽 × 该比例，再夹到总厚度的 45% 以内。
	 * 0 = 直角边（默认，和备份基线一致）；0.15 = 细圆边。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.0", ClampMax = "0.45"))
	float EdgeRoundRatio = 0.0f;

	/** 旧版整字穹顶参数；当前挤出拓扑是平顶，不再使用（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.0", ClampMax = "0.3"))
	float DomeHeightRatio = 0.0f;

	/**
	 * 边缘平滑半径 = 该字实测笔画宽 × 该比例（高斯）。
	 * 密度场本身是连续的，这里只压像素噪点；0.3 ≈ 默认，调大更顺但淡墨笔锋会被稀释。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.0", ClampMax = "2.0"))
	float EdgeSmoothRatio = 0.3f;

	/**
	 * 轮廓密度阈值：在密度场上取该值的等值线作为字形边缘。
	 * 0.05 = 默认，保留飞白/枯笔；调大更省面，但细笔锋会消失。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.01", ClampMax = "0.8"))
	float OutlineDensity = 0.05f;

	/** 旧版淡墨最小厚度参数；当前几何不再烘入密度（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float MinDensityHeightFactor = 0.15f;

	/** 旧版密度→高度指数；当前几何不再烘入密度（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.2", ClampMax = "4.0"))
	float DensityHeightGamma = 1.0f;

	/** 旧版密度归一化分位；当前几何不再烘入密度（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0.5", ClampMax = "1.0"))
	float DensityNormPercentile = 0.9f;

	/**
	 * 每字三角面预算：轮廓点数上限 = 预算 / 7（再夹到 24~180），
	 * 一个轮廓点约产生 6~8 个三角面；超预算时自动加大简化容差。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "64"))
	int32 TriangleBudgetPerGlyph = 20000;

	/**
	 * 全套字的总面数预算。>0 时每字预算 = 该值 / 字数（再与 TriangleBudgetPerGlyph 取小）。
	 * 0 = 只看每字预算。VR 头显建议 80000 ~ 150000。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0"))
	int32 MaxTotalTriangles = 0;

	/** 旧版「每笔至少几格」参数；当前挤出拓扑不使用（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "1", ClampMax = "8"))
	int32 MinCellsPerStroke = 3;

	/** 旧版逐像素网格步长；当前挤出拓扑不使用（保留属性兼容） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格", meta = (ClampMin = "0", ClampMax = "8"))
	int32 ForcedPixelStep = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格")
	TObjectPtr<UMaterialInterface> GlyphMaterial = nullptr;

	/**
	 * 阶段 2：字块表面直接画源图（原图的浓淡、飞白、笔锋画到浮雕上）。
	 * 打开后字块 UV 会重映射成「源图像素坐标 / 图宽高」，并用 GlyphSourceMaterial + ImageTex。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格")
	bool bGlyphUseSourceImage = true;

	/** 字块贴源图用的材质（默认 /Game/Calli3D/Materials/M_CalliGlyphInk） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|3 网格")
	TObjectPtr<UMaterialInterface> GlyphSourceMaterial = nullptr;

	// ------------------------------------------------------------------ 摆放

	/** BeginPlay 时自动摆到玩家正前方（关卡里摆好的位置会被覆盖） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|4 摆放")
	bool bAutoPlaceInFront = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|4 摆放", meta = (EditCondition = "bAutoPlaceInFront", ClampMin = "20.0"))
	float PlaceDistanceCm = 145.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|4 摆放", meta = (EditCondition = "bAutoPlaceInFront"))
	float PlaceHeightOffsetCm = 0.f;

	// ------------------------------------------------------------------ 图片文字

	/**
	 * HideImageText 把原图文字藏掉需要多久（秒）。
	 * 0 = 瞬间隐藏；1.5 ~ 2.5 适合「墨迹慢慢淡进纸里」的观感。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|5 图片文字", meta = (ClampMin = "0.0", ClampMax = "10.0"))
	float TextHideSeconds = 0.8f;

	/**
	 * RestoreImageText 把原图文字显示回来需要多久（秒）。0 = 瞬间出现。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|5 图片文字", meta = (ClampMin = "0.0", ClampMax = "10.0"))
	float TextRestoreSeconds = 0.6f;

	/**
	 * 遮挡面片用的材质（纯色/纸纹，建议无光照）。所有面片共用这一份。
	 * 留空时面片会用引擎默认灰格材质，只适合调试。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|5 图片文字")
	TObjectPtr<UMaterialInterface> OccluderMaterial = nullptr;

	/**
	 * 遮挡面片比字块包围盒大多少（比例）。0.1 = 四周各外扩 10% 字块尺寸，
	 * 用来盖住墨迹的抗锯齿边缘；调大能更保险，但面片更容易盖到邻近内容。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|5 图片文字", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float OccluderPaddingRatio = 0.1f;

	// ------------------------------------------------------------------ 分列 / 散开

	/**
	 * true = 竖排文字（按 X 聚成列，从右往左读）；false = 横排（按 Y 聚成行，从上往下读）。
	 * 当前书法图片默认竖排。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开")
	bool bVerticalTextLayout = true;

	/**
	 * 字块 X（竖排）/ Y（横排）区间重叠超过「较小宽度的该比例」就归同一列。
	 * 0.5 ≈ 默认；调小容易把相邻列并进来，调大可能把同一列拆成两列。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.1", ClampMax = "0.95"))
	float ColumnOverlapRatio = 0.5f;

	/**
	 * 散开落点离图片边缘向外偏多少（比例 × 图片短边）。
	 * 0 = 正好落在边缘线上；0.06 ≈ 默认，字会稍微探出纸外；调大更「飘在四周」。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "0.3"))
	float EdgeScatterOffsetRatio = 0.06f;

	/**
	 * 落点的随机抖动幅度（比例 × 图片短边）。0 = 严格落在边缘线上，
	 * 调大更无规则；过大会让字离边缘太远或互相重叠。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "0.2"))
	float EdgeScatterJitterRatio = 0.03f;

	/**
	 * 落点随机种子。0 = 每次调用 ActivateGlyphs 都重新随机；
	 * 非 0 = 固定布局，方便反复演示/录屏时保持一致。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0"))
	int32 ScatterSeed = 0;

	/**
	 * 单个字从原位飞到落点需要多久（秒）。0 = 瞬间到位。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "10.0"))
	float FlightSeconds = 1.6f;

	/**
	 * 错峰总时长（秒）：离图心最远的字比最中心的字晚多少秒起飞。
	 * 0 = 所有字同时飞；0.8 ≈ 默认，形成由内向外推开的一波。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "5.0"))
	float FlightStaggerSeconds = 0.8f;

	/**
	 * 弧线外凸高度（比例 × 图片短边）。0 = 直线飞；0.25 ≈ 默认，像被风带着绕出去。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float FlightArcRatio = 0.25f;

	/**
	 * 飞行途中朝观察者抬起的高度（比例 × 图片短边），落定回 0。
	 * 0 = 贴着纸面飞；0.06 ≈ 默认，有一点浮起来再落下的层次。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "0.5"))
	float FlightLiftRatio = 0.06f;

	/**
	 * 落定后的翻滚角上限（度，随机正负）。字在飞行途中绕面板法线转过去，
	 * 最后停在这个角度，看起来更「散」。0 = 不旋转；25 ≈ 默认。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "180.0"))
	float FlightSpinDegrees = 25.f;

	/**
	 * 飞行途中的缩放回弹幅度（0 = 不弹；0.12 ≈ 默认）。
	 * 越大越活泼，过大像气球。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "0.5"))
	float FlightOvershoot = 0.12f;

	/**
	 * 落点重叠消解：字块飞到位后，两两检查是否在纸面（Y/Z 平面）上重叠；
	 * 重叠就选一个沿它所在边的「向外方向」再推一小段，落定后再查一次，直到没有重叠或达到轮次上限。
	 * false = 不做这个检查（字可能叠在一起）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开")
	bool bResolveLandingOverlap = true;

	/**
	 * 最多外推多少次（一次推一个重叠的字块）。0 = 不启用。
	 * 8 ≈ 默认；字特别多、落点很挤时可能不够，会打 Warning 后停下。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开",
		meta = (ClampMin = "0", ClampMax = "32"))
	int32 MaxOverlapResolvePasses = 8;

	/**
	 * 每次「外推补位」的动画时长（秒），和初始散开的 FlightSeconds 完全独立。
	 * 0 = 瞬间挪过去；0.6 ≈ 默认（缓缓滑出去）；嫌慢就调小到 0.3 左右。
	 * 它只沿直线平移，不重播翻转/回弹，所以比 FlightSeconds 短很多。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开",
		meta = (ClampMin = "0.0", ClampMax = "3.0"))
	float OverlapResolveSeconds = 0.6f;

	/**
	 * 落点重叠的判定门槛：重叠面积 ≥ 该比例 × 较小字块的包围盒面积，才算「真重叠」。
	 *
	 * 为什么要门槛：字块是带弧面的浮雕，落点稍微贴边时包围盒会有一两像素的擦碰，
	 * 不算门槛的话每个擦碰都会触发一次外推，字块反而被推得越来越散。
	 * 0 = 严格（碰到就弹）；0.02 ≈ 默认（只忽略极小擦碰）；
	 * 调大 = 更宽容（小范围交叠放着不管，视觉上几乎看不出来）。
	 * 用「面积占比」而不是像素数，换图/换分辨率不用重调。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开",
		meta = (ClampMin = "0.0", ClampMax = "0.5"))
	float OverlapToleranceRatio = 0.02f;

	/**
	 * 推开重叠时额外留的间距（比例 × 该字块的短边）。0.12 ≈ 默认：除了把穿透量补掉，
	 * 再多留一点空隙，避免落定后看起来还是贴在一起。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float OverlapResolveGapRatio = 0.12f;

	/**
	 * 重叠弹开时，允许偏离「落点所在边的向外方向」的最大角度（度）。
	 *
	 * 原本只能沿左/右/上/下四个正交方向推：斜着擦碰时也必须按轴推一大段，
	 * 多推几次就越弹越远（落点越来越散）。
	 * 0 = 严格正交（老行为）；45 ≈ 默认：可以在 ±45° 内斜着推，推力只按「刚好分开」算，短得多；
	 * 太大（>45）会开始往回朝纸中心方向推，不建议。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开",
		meta = (ClampMin = "0.0", ClampMax = "60.0"))
	float OverlapResolveMaxAngleDeg = 45.f;

	/**
	 * ShowTitleGlyphs 的缩放弹出时长（秒）。0 = 瞬间出现。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.0", ClampMax = "3.0"))
	float TitleRevealSeconds = 0.35f;

	/**
	 * ShowTitleGlyphs 的起始缩放（0.1 ~ 1）。0.7 ≈ 默认，从 70% 弹到 100%。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开", meta = (ClampMin = "0.05", ClampMax = "1.0"))
	float TitleRevealScaleFrom = 0.7f;

	/**
	 * 是否为 3D 字块烘焙三角网格碰撞数据。
	 * 注意：碰撞是否启用由抓取状态控制 —— 只有「飞到纸边并落定」的字块才打开，纸上的标题/署名字块永远不参与碰撞。
	 * 三角网格碰撞在 ActivateGlyphs 时会占用一点游戏线程时间；字多且卡时把它关掉，手势抓取仍用包围盒代理，不受影响。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|6 分列与散开")
	bool bEnableGlyphCollision = true;

	// ------------------------------------------------------------------ 同字判定

	/**
	 * 「两个字是不是同一个汉字」的相似度阈值（0..1，蓝图里用 GetGlyphSimilarity 自己判断时不需要它）。
	 *
	 * 原理：比较前，把每个字块的墨迹缩放进 32×32 网格（等比、居中留白，跟图片大小/字号无关），
	 * 然后统计「A 的墨迹有多少落在 B 的墨迹附近」和反向的同一量，取平均。
	 * 完全重合 = 1.0；只是形近（木/禾、己/已）通常在 0.7~0.85。
	 *
	 * 调大：要求更严，只有几乎一模一样的字才算同一个（同一篇书法里重复出现的同一个字 ~0.95+）；
	 * 调小：形近字也会被判成同一个。
	 * 这是几何近似判定，不懂字义；要「准确知道是哪个汉字」得靠离线 OCR 先给字块打标签。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|7 同字判定",
		meta = (ClampMin = "0.5", ClampMax = "1.0"))
	float GlyphSameCharThreshold = 0.88f;

	// ------------------------------------------------------------------ 字块回位

	/**
	 * 单个字块默认的回位时长（秒）。ReturnGlyphHome 的 Duration 传负数时用它。
	 * 0.8 ≈ 默认：比初始散开（FlightSeconds 1.6）快一倍，收字显得利落；0 = 瞬间传回。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|8 字块回位",
		meta = (ClampMin = "0.0", ClampMax = "5.0"))
	float GlyphReturnSeconds = 0.8f;

	/**
	 * 回位弧线的外凸高度（比例 × 这次飞行的总距离）。
	 * 0.12 ≈ 默认：不走直线，在纸面（Y/Z 平面）里朝上拱一下再落回原来的格子。
	 * 0 = 直线飞回；调大绕得更明显，超过 0.5 会像兜了个大圈。
	 * 回位途中的缩放回弹幅度沿用「6 分列与散开」里的 FlightOvershoot。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Calli3D|8 字块回位",
		meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float GlyphReturnArcRatio = 0.12f;

	// ------------------------------------------------------------------ 结果

	/**
	 * 原图平面。它同时也是所有字块 / 面片组件的父节点：
	 * 几何用像素坐标、组件缩放 = Scale，所以缩放这个平面就等于缩放整幅字，
	 * 图片和字块永远保持对齐（Actor 摆成任何角度都不影响）。
	 */
	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> ImagePlaneComponent;

	/** 运行时从源图生成的贴图 */
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> SourceImageTexture;

	/** 运行时生成的区域遮罩贴图：R=最左列、G=中间列、B=最右列（线性空间，0/1） */
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> TextMaskTexture;

	/** 原图平面的材质实例（隐藏/恢复文字靠它下发 HideLeft/HideMiddle/HideRight） */
	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> ImagePlaneMID;

	UPROPERTY(Transient, BlueprintReadOnly, Category = "Calli3D|结果")
	TArray<TObjectPtr<UCalliGlyphComponent>> GlyphComponents;

	/**
	 * 中间列每个字一块遮挡面片（与 OccluderGlyphIndices、InkCoverMIDs 一一对应）。
	 * 弱引用：蓝图里单独销毁某块面片后，这里不会把它「吊住」，随 GC 正常回收。
	 * 注：TWeakObjectPtr 数组不能暴露给蓝图（UHT 不支持），蓝图侧请用 GetCoverMaterialInstance。
	 */
	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<UProceduralMeshComponent>> InkCoverComponents;

	/**
	 * 与 InkCoverComponents 一一对应的每块面片的动态材质实例（MID）。
	 * 用 GetCoverMaterialInstance 取出来改参数；Outer 挂在该面片组件上，面片销毁时 MID 一起回收。
	 */
	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<UMaterialInstanceDynamic>> InkCoverMIDs;

	/**
	 * 与 GlyphComponents 一一对应的每块字迹的动态材质实例（MID）。
	 * 弱引用、C++ 内部使用；蓝图侧用 GetGlyphMaterialInstance 取。
	 */
	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<UMaterialInstanceDynamic>> GlyphMIDs;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Calli3D|结果")
	FString LastDiagnostic;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Calli3D|结果")
	int32 LastTotalTriangles = 0;

private:
	/** 解析图片真实路径；找不到返回空串 */
	FString ResolveImagePath(const FString& InPath) const;

	/** 按相机把整个面板摆到正前方（只在 yaw 上对齐，保持竖直） */
	void PlaceInFrontOfPlayer();

	/** 后台线程算完后回到游戏线程：校验代数、缓存数据、建原图平面（不建 3D 字块） */
	void ApplyBuildResult(FCalliBuildResult In);

	/** 只建原图平面 + 源图纹理（游戏线程） */
	void CreateImagePlaneAndTextures(const FCalliBuildResult& In);

	/** 用缓存里的 Boxes/Meshes 建全部 3D 字块（游戏线程） */
	void CreateGlyphComponents();

	/** 按字块区间的重叠把字块聚成列；结果放进 Columns */
	void BuildColumns(const TArray<FCalliGlyphBox>& Boxes);

	/** 列号 → 区域（0=左 1=中 2=右） */
	int32 GetRegionForColumn(int32 ColumnIndex) const;

	/** 生成「隐藏文字」用的区域遮罩贴图（Mask 为 W*H 的 0/1 墨迹图） */
	void BuildTextMaskTexture(
		const TArray<uint8>& Mask, int32 ImageW, int32 ImageH, float StrokeWidthPx);

	/** 销毁全部遮挡面片 */
	void ClearInkCovers();

	/** 面片 → 3D 字块 的索引表（与 InkCoverComponents 一一对应） */
	TArray<int32> OccluderGlyphIndices;

	/** 同字判定用的墨迹签名网格边长（签名 = 该边长 × 该边长的 0/1 格） */
	static constexpr int32 GlyphSignatureGrid = 32;

	/** 每个字块的墨迹签名（下标与 GlyphComponents 一致），CreateGlyphComponents 时一并建好 */
	TArray<TArray<uint8>> GlyphSignatures;

	/** 按 CachedResult.Mask 为每个字块建「等比缩放、居中留白」的 32×32 墨迹签名 */
	void BuildGlyphSignatures();

	/** 按目标值启动一次文字淡入/淡出（0=左 1=中 2=右） */
	void StartTextFade(int32 Region, float Target, float Duration);
	void UpdateTextFade(float DeltaSeconds);
	void ApplyTextFadeParameters();

	/** 逐帧推进飞行 / 标题弹出 / 回位 */
	void UpdateFlights(float DeltaSeconds);
	void UpdateTitleReveal(float DeltaSeconds);
	void UpdateReturns(float DeltaSeconds);

	/** 某个字块落点那一格对应的遮挡面片；那一格没有面片时返回 nullptr */
	UProceduralMeshComponent* GetCoverForGlyphIndex(int32 GlyphIndex) const;

	/** 字块组件 → 下标；不属于本 Actor 时返回 INDEX_NONE */
	int32 FindGlyphIndex(UCalliGlyphComponent* Glyph) const;

	/** 某个字块在「未归位」数组里的位置；不在数组里返回 INDEX_NONE */
	int32 IndexOfPendingReturnGlyph(int32 GlyphIndex) const;

	/** 从「还没归位」数组里移除这个字迹；返回是否确实移除了 */
	bool TakePendingReturnGlyph(UCalliGlyphComponent* Glyph);

	/** 从「出生位置还空着」数组里移除这个字迹（它的出生位置刚被占了）；返回是否确实移除了 */
	bool TakeVacantSlotGlyph(int32 SlotGlyphIndex);

	/** 是否所有「飞到纸边」的字都已归位；一个飞出字都没有时返回 false（视为没有任务） */
	bool AreAllScatteredGlyphsReturned() const;

	/**
	 * 单字回位落定的统一出口：
	 * 先广播 OnGlyphReturned（带字块 + 落点那一格的面片），再判是否全部归位、要不要触发 OnAllGlyphsReturned。
	 */
	void NotifyGlyphReturned(int32 GlyphIndex, UProceduralMeshComponent* Cover);

	/** 给一个字块生成随机边缘落点（局部像素坐标），尽量不和已有落点重叠；OutOutward 返回该边的向外方向 */
	FVector MakeEdgeTarget(const FCalliGlyphBox& Box, FRandomStream& Stream, TArray<FVector2D>& UsedCenters,
		FVector2D& OutOutward);

	/**
	 * 落点重叠消解（一次只处理一对）：
	 * 在已飞到位（有向外方向）的字块里找穿透最深的一对，选其中离图心更远的那个，
	 * 沿它所在边的向外方向推「穿透量 + 一点间距」，推完再调一次本函数。
	 */
	void ResolveLandingOverlap();

	/** 设置字块可见性（碰撞由抓取状态机单独控制） */
	void SetGlyphVisible(UCalliGlyphComponent* Comp, bool bVisible);

	// ------------------------------------------------------------------ 手势抓取

	/**
	 * 字块此刻是否允许被抓：只有「飞到纸边并落定、还没回位、不在飞行/回位动画里」的字块可以。
	 * 纸上的标题列、署名印章、已回位的字块一律不行。
	 */
	bool IsGlyphGrabbableNow(int32 GlyphIndex) const;

	/** 这个字块此刻是否正被手抓着 */
	bool IsGlyphBeingGrabbed(int32 GlyphIndex) const;

	/** 打开单个字块的碰撞 + 登记到 PICO 捏合抓取组件（重复调用无副作用） */
	void EnableGlyphGrab(int32 GlyphIndex);

	/** 关掉单个字块的碰撞并强制松开（回位 / 隐藏 / 消散前调用） */
	void DisableGlyphGrab(int32 GlyphIndex);

	/** 按当前状态刷新所有字块的可抓性（飞行/外推补位全部落定后调用） */
	void RefreshGlyphGrabState();

	/** 销毁抓取用的运行时组件并清空数组 */
	void ClearGlyphGrabComponents();

	/** 每次 Rebuild / EndPlay +1；回来的结果对不上就丢弃 */
	int32 BuildGeneration = 0;

	/** 后台结果里长期留用的部分（源图数组在贴图建好后即释放） */
	FCalliBuildResult CachedResult;

	/** 按阅读顺序排好的列 */
	TArray<FCalliColumn> Columns;

	/** 最右列（标题）的字块索引 */
	TArray<int32> TitleGlyphIndices;

	/** 正在飞的字块 */
	TArray<FCalliGlyphFlight> Flights;

	/** 每个字块的出生位置（相对原图平面的像素坐标，下标与 GlyphComponents 一致），回位用 */
	TArray<FVector> GlyphHomeLocations;

	/** 正在回位的字块 */
	TArray<FCalliGlyphReturn> GlyphReturns;

	/** 「最后两个字」连带归位的延时队列 */
	TArray<FCalliPendingReturn> PendingReturns;

	/**
	 * 还没归位的 3D 字迹（ActivateGlyphs 时只把飞到纸边的那批放进来，原地字/标题字不入队）。
	 * 每次 ReturnGlyphHome 调用就移走一个，所以「数量」就是还剩几个没归位。
	 */
	TArray<TObjectPtr<UCalliGlyphComponent>> PendingReturnGlyphs;

	/**
	 * 出生位置还空着的 3D 字迹（用「它这个字迹」代表「它那一格还空着」）。
	 * 每次 ReturnGlyphHome 调用就移走「这次被占的那一格」对应的字迹。
	 * 全程和 PendingReturnGlyphs 同步递减，所以最后剩下的那一个，就是「最后一个字迹」和「最后一个空位」；
	 * 两者可能不是同一个字迹（图里有重复字时尤其明显），这样就自动回它该去的空位，而不是自己的出生位置。
	 */
	TArray<TObjectPtr<UCalliGlyphComponent>> VacantSlotGlyphs;

	/** 飞到纸边过的字块索引（「未归位」只在这批字里统计；原地字和标题字不计） */
	TArray<int32> ScatteredGlyphIndices;

	/** 每个字块是否已归位（下标与 GlyphComponents 一致）；没飞出过的记为 true */
	TArray<bool> GlyphReturnedHome;

	/** 全部归位的完成事件是否已经报过（整场只报一次） */
	bool bAllGlyphsReturnedNotified = false;

	/**
	 * 每个字块的「向外方向」（Y/Z 平面单位向量，下标与 GlyphComponents 一致）。
	 * 只有飞到纸边的中间列字块有值；最左列原地字块和最右列标题列保持零向量，
	 * 不参与落点重叠检查（它们在纸面内部，本来就不该被推出去）。
	 */
	TArray<FVector2D> GlyphOutward;

	// ------------------------------------------------------------------ 手势抓取（下标与 GlyphComponents 一致）

	/** 每个字块的抓取代理碰撞盒（字块的子组件；只在落到纸边后创建） */
	TArray<TObjectPtr<UBoxComponent>> GlyphGrabColliders;

	/** PICO 手部追踪捏合抓取驱动（首次 EnableGlyphGrab 时创建） */
	UPROPERTY(Transient)
	TObjectPtr<UCalliPicoGrabComponent> GlyphPicoGrabber = nullptr;

	/** 初始散开是否已经全部落定（落定后的第一帧做第一次重叠检查） */
	bool bScatterFlightsDone = false;

	/** 已外推补位的次数（也是重叠检查的轮次计数） */
	int32 OverlapResolvePass = 0;

	/** 左/中/右三段文字的隐藏进度 */
	FCalliTextFade TextFade[3];

	/** 材质参数有变化才下发 */
	bool bTextFadeDirty = false;

	/** TitleReveal 动画状态 */
	bool bTitleRevealing = false;
	float TitleRevealElapsed = 0.f;
};
