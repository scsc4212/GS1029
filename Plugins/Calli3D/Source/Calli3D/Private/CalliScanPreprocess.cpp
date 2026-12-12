#include "CalliScanPreprocess.h"

#include "Calli3DImageMath.h"

namespace
{
	/** 积分图（宽+1）×（高+1），用 double 避免大图累加溢出 */
	struct FIntegralImage
	{
		TArray<double> Sum;
		int32 W = 0;
		int32 H = 0;

		void Build(const TArray<float>& Data, int32 InW, int32 InH)
		{
			W = InW;
			H = InH;
			Sum.Reset();
			Sum.SetNumUninitialized((W + 1) * (H + 1));
			for (int32 X = 0; X <= W; ++X)
			{
				Sum[X] = 0.0;
			}
			for (int32 Y = 0; Y < H; ++Y)
			{
				double RowSum = 0.0;
				Sum[(Y + 1) * (W + 1)] = 0.0;
				for (int32 X = 0; X < W; ++X)
				{
					RowSum += double(Data[Y * W + X]);
					Sum[(Y + 1) * (W + 1) + X + 1] = Sum[Y * (W + 1) + X + 1] + RowSum;
				}
			}
		}

		float Mean(int32 X0, int32 Y0, int32 X1, int32 Y1) const
		{
			// 闭区间 [X0,X1] × [Y0,Y1]
			const double S =
				Sum[(Y1 + 1) * (W + 1) + X1 + 1]
				- Sum[Y0 * (W + 1) + X1 + 1]
				- Sum[(Y1 + 1) * (W + 1) + X0]
				+ Sum[Y0 * (W + 1) + X0];
			const double Area = double(FMath::Max(1, (X1 - X0 + 1) * (Y1 - Y0 + 1)));
			return float(S / Area);
		}
	};

	/**
	 * 局部背景窗口半径。
	 *
	 * 不能太大：纸张上的格线间距通常只有 20~40px，窗口一旦跨过一格，
	 * 背景均值就会被邻线的墨色拉暗，浅色线直接判不出来（实测 a1.jpg 就是这样）。
	 * 也不能太小：要能吃掉纸纹与光照不均。取短边的 2%，并夹在 6..24。
	 */
	int32 LocalBackgroundRadius(int32 W, int32 H)
	{
		return FMath::Clamp(int32(0.02f * float(FMath::Min(W, H))), 6, 24);
	}

	/** 「比局部背景暗」的判据：灰度越亮（纸越白）允许的绝对差越大 */
	void MarkDarkerThanBackground(
		const TArray<float>& Data, int32 W, int32 H, int32 Radius, float AbsFloor, float RelFactor, TArray<uint8>& Mask)
	{
		FIntegralImage Integral;
		Integral.Build(Data, W, H);

		for (int32 Y = 0; Y < H; ++Y)
		{
			const int32 Y0 = FMath::Max(0, Y - Radius);
			const int32 Y1 = FMath::Min(H - 1, Y + Radius);
			for (int32 X = 0; X < W; ++X)
			{
				const int32 X0 = FMath::Max(0, X - Radius);
				const int32 X1 = FMath::Min(W - 1, X + Radius);
				const float Background = Integral.Mean(X0, Y0, X1, Y1);
				const float Delta = FMath::Max(AbsFloor, RelFactor * Background);
				if (Data[Y * W + X] < Background - Delta)
				{
					Mask[Y * W + X] = 1;
				}
			}
		}
	}

	/** 「某个颜色通道比局部背景暗」的判据（用来救浅色的彩印线，与线到底是什么颜色无关） */
	void MarkChannelDeviation(
		const TArray<float>& Data, int32 W, int32 H, int32 Radius, float AbsThreshold, TArray<uint8>& Mask)
	{
		FIntegralImage Integral;
		Integral.Build(Data, W, H);

		for (int32 Y = 0; Y < H; ++Y)
		{
			const int32 Y0 = FMath::Max(0, Y - Radius);
			const int32 Y1 = FMath::Min(H - 1, Y + Radius);
			for (int32 X = 0; X < W; ++X)
			{
				const int32 X0 = FMath::Max(0, X - Radius);
				const int32 X1 = FMath::Min(W - 1, X + Radius);
				const float Background = Integral.Mean(X0, Y0, X1, Y1);
				if (Background - Data[Y * W + X] > AbsThreshold)
				{
					Mask[Y * W + X] = 1;
				}
			}
		}
	}

	/**
	 * 墨迹候选遮罩：比邻域背景明显暗的像素（灰度 + 三个颜色通道各判一次）。
	 *
	 * 这里只用来找「细长的深色结构」，阈值给得宽松即可，不追求精确二值化
	 * （精确的阈值仍然交给 FCalliExtractor::Extract 自己去做）。
	 * 之所以带上颜色：纸上的彩印格线在灰度上可能只比纸暗十几个灰阶，
	 * 但在某个颜色通道上差得很多（红线的 G/B 通道），只看灰度会漏掉。
	 */
	void BuildInkMask(
		const TArray<float>& GrayData, const FCalliColorImage& Color, int32 W, int32 H, TArray<uint8>& OutMask)
	{
		OutMask.Init(0, W * H);

		const int32 Radius = LocalBackgroundRadius(W, H);
		MarkDarkerThanBackground(GrayData, W, H, Radius, 6.f, 0.06f, OutMask);

		if (Color.IsValid() && Color.Width == W && Color.Height == H)
		{
			// 三个通道各建一张「偏离局部背景」的判据，任一条成立就算墨
			const int32 N = W * H;
			TArray<float> Channel;
			Channel.SetNumUninitialized(N);
			for (int32 c = 0; c < 3; ++c)
			{
				for (int32 i = 0; i < N; ++i)
				{
					const FColor& Pixel = Color.Data[i];
					Channel[i] = float(c == 0 ? Pixel.R : (c == 1 ? Pixel.G : Pixel.B));
				}
				MarkChannelDeviation(Channel, W, H, Radius, 10.f, OutMask);
			}
		}
	}

	/** 只保留「细」的墨迹像素（格线的另一核心特征：印刷线一般 1~3px） */
	void BuildThinMask(const TArray<uint8>& Ink, int32 W, int32 H, float MaxRadius, TArray<uint8>& OutThin)
	{
		const int32 N = W * H;

		// 距离变换：0 在 Mask=1 的像素上，非 Mask 像素得到「到最近 Mask 像素的距离」，
		// 所以这里传反相遮罩，得到的是「墨迹像素到最近背景像素的距离」= 半宽
		TArray<uint8> InvInk;
		InvInk.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			InvInk[i] = Ink[i] ? 0 : 1;
		}

		TArray<float> Dist;
		CalliMath::EDT2D(InvInk, W, H, Dist);

		OutThin.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			OutThin[i] = (Ink[i] && Dist[i] <= MaxRadius) ? 1 : 0;
		}
	}

	/**
	 * 竖线族的「带倾斜容差游程」：沿 (StepX, StepY) 方向走，每步只前进 StepY 行，
	 * 横向允许偏 ±1px（这 ±1 就是用来吸收纸的倾斜、镜头畸变和轻微弯曲的）。
	 *
	 * OutRun[i] = 以该像素为终点、连续命中 Thin 的步数（每步 = StepY 行）。
	 * bReverse = true 时反过来走（以该像素为起点），正反两段相加就能得到「整条线在该像素上的总长」。
	 * 用 DP 而不是「逐条射线重扫」，是为了让每条候选线只被计算一次，复杂度 O(N)。
	 */
	void BuildShearedRunVertical(
		const TArray<uint8>& Thin, int32 W, int32 H, int32 StepX, int32 StepY, bool bReverse, TArray<int32>& OutRun)
	{
		OutRun.Init(0, W * H);

		const int32 Dir = bReverse ? 1 : -1; // 依赖行 = Y + Dir * StepY
		const int32 YStart = bReverse ? H - 1 - StepY : StepY;
		const int32 YEnd = bReverse ? -1 : H;
		const int32 YInc = bReverse ? -1 : 1;

		for (int32 Y = YStart; Y != YEnd; Y += YInc)
		{
			if (Y < 0 || Y >= H)
			{
				continue;
			}
			const int32 RowBase = Y * W;
			const int32 PrevBase = (Y + Dir * StepY) * W;
			for (int32 X = 0; X < W; ++X)
			{
				if (!Thin[RowBase + X])
				{
					continue;
				}
				const int32 PX = X - StepX;
				int32 Best = 0;
				if (PX - 1 >= 0 && PX - 1 < W)
				{
					Best = FMath::Max(Best, OutRun[PrevBase + PX - 1]);
				}
				if (PX >= 0 && PX < W)
				{
					Best = FMath::Max(Best, OutRun[PrevBase + PX]);
				}
				if (PX + 1 >= 0 && PX + 1 < W)
				{
					Best = FMath::Max(Best, OutRun[PrevBase + PX + 1]);
				}
				OutRun[RowBase + X] = Best + 1;
			}
		}
	}

	/** 横线族的版本：每步前进 StepX 列，纵向允许偏 ±1px */
	void BuildShearedRunHorizontal(
		const TArray<uint8>& Thin, int32 W, int32 H, int32 StepX, int32 StepY, bool bReverse, TArray<int32>& OutRun)
	{
		OutRun.Init(0, W * H);

		const int32 Dir = bReverse ? 1 : -1; // 依赖列 = X + Dir * StepX
		const int32 XStart = bReverse ? W - 1 - StepX : StepX;
		const int32 XEnd = bReverse ? -1 : W;
		const int32 XInc = bReverse ? -1 : 1;

		for (int32 X = XStart; X != XEnd; X += XInc)
		{
			if (X < 0 || X >= W)
			{
				continue;
			}
			const int32 PrevCol = X + Dir * StepX;
			for (int32 Y = 0; Y < H; ++Y)
			{
				if (!Thin[Y * W + X])
				{
					continue;
				}
				const int32 PY = Y - StepY;
				int32 Best = 0;
				if (PY - 1 >= 0 && PY - 1 < H)
				{
					Best = FMath::Max(Best, OutRun[(PY - 1) * W + PrevCol]);
				}
				if (PY >= 0 && PY < H)
				{
					Best = FMath::Max(Best, OutRun[PY * W + PrevCol]);
				}
				if (PY + 1 >= 0 && PY + 1 < H)
				{
					Best = FMath::Max(Best, OutRun[(PY + 1) * W + PrevCol]);
				}
				OutRun[Y * W + X] = Best + 1;
			}
		}
	}
}

float CalliScanPreprocess::RemoveRulingLines(
	FCalliGrayImage& Gray,
	FCalliColorImage& Color,
	const FCalliRulingLineParams& Params,
	FString* OutDiagnostic)
{
	if (!Gray.IsValid())
	{
		if (OutDiagnostic)
		{
			*OutDiagnostic = TEXT("格线去除：灰度图无效");
		}
		return 0.f;
	}

	const int32 W = Gray.Width;
	const int32 H = Gray.Height;
	const int32 N = W * H;
	if (W < 8 || H < 8)
	{
		return 0.f;
	}

	// 1) 墨迹候选（只用来定位细长的深色结构）
	TArray<uint8> Ink;
	BuildInkMask(Gray.Data, Color, W, H, Ink);

	// 2) 细的墨迹（粗笔画在这一步就被排除掉，后面不会被当成线误删）
	const float MaxLineRadius = FMath::Max(1.f, FMath::CeilToFloat(Params.MaxThicknessPixels * 0.5f));
	TArray<uint8> Thin;
	BuildThinMask(Ink, W, H, MaxLineRadius, Thin);

	// 3) 带倾斜容差的「长细游程」：照片里纸是斜放的，线不会轴对齐，
	//    所以不能要求「某一列连续 N 像素」，而要求「沿某个斜方向能连续走 N 像素」。
	//    每步固定前进 Step（像素），方向横向偏移由 MaxTiltDegrees 决定。
	constexpr int32 Step = 16;
	const int32 MinRunV = FMath::Max(Params.MinLengthPixels, int32(Params.MinLengthRatio * float(H)));
	const int32 MinRunH = FMath::Max(Params.MinLengthPixels, int32(Params.MinLengthRatio * float(W)));
	const int32 NeedStepsV = (MinRunV + Step - 1) / Step;
	const int32 NeedStepsH = (MinRunH + Step - 1) / Step;

	float TanMax = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(Params.MaxTiltDegrees, 0.f, 44.f)));
	int32 MaxStepX = FMath::Clamp(int32(FMath::CeilToFloat(TanMax * float(Step))), 0, 12);
	MaxStepX += (MaxStepX & 1);

	// 每个线像素属于哪个族：1=竖线族，2=横线族（填平时用它决定往哪个方向取纸色）
	TArray<uint8> Family;
	Family.Init(0, N);

	// BestRun 存的是「整条线在该像素上的总长（按步数）」= 正向 + 反向 - 1，
	// 这样同一条线从头到尾每个像素都会被标到（只算单侧的话会漏掉线的另一半）
	TArray<int32> BestRun;
	BestRun.Init(0, N);
	TArray<int32> Fwd;
	TArray<int32> Bwd;

	if (Params.bRemoveVertical)
	{
		for (int32 T = -MaxStepX; T <= MaxStepX; T += 2)
		{
			BuildShearedRunVertical(Thin, W, H, T, Step, false, Fwd);
			BuildShearedRunVertical(Thin, W, H, T, Step, true, Bwd);
			for (int32 i = 0; i < N; ++i)
			{
				const int32 Total = Fwd[i] + Bwd[i] - 1;
				if (Total > BestRun[i])
				{
					BestRun[i] = Total;
					Family[i] = 1;
				}
			}
		}
	}
	if (Params.bRemoveHorizontal)
	{
		for (int32 T = -MaxStepX; T <= MaxStepX; T += 2)
		{
			BuildShearedRunHorizontal(Thin, W, H, Step, T, false, Fwd);
			BuildShearedRunHorizontal(Thin, W, H, Step, T, true, Bwd);
			for (int32 i = 0; i < N; ++i)
			{
				const int32 Total = Fwd[i] + Bwd[i] - 1;
				if (Total > BestRun[i])
				{
					BestRun[i] = Total;
					Family[i] = 2;
				}
			}
		}
	}

	// 4) 最终线掩码：又长又细的墨迹（长度按像素算，Run 每步 = Step 像素）
	TArray<uint8> LineMask;
	LineMask.Init(0, N);
	int32 LinePixels = 0;
	int32 VertPixels = 0;
	int32 HorzPixels = 0;
	for (int32 i = 0; i < N; ++i)
	{
		if (!Thin[i] || BestRun[i] <= 0)
		{
			continue;
		}
		const bool bVert = (Family[i] == 1) && Params.bRemoveVertical && (BestRun[i] >= NeedStepsV);
		const bool bHorz = (Family[i] == 2) && Params.bRemoveHorizontal && (BestRun[i] >= NeedStepsH);
		if (bVert || bHorz)
		{
			LineMask[i] = 1;
			++LinePixels;
			if (bVert)
			{
				++VertPixels;
			}
			else
			{
				++HorzPixels;
			}
		}
	}

	if (LinePixels == 0)
	{
		int32 InkCount = 0;
		int32 ThinCount = 0;
		for (int32 i = 0; i < N; ++i)
		{
			InkCount += Ink[i] ? 1 : 0;
			ThinCount += Thin[i] ? 1 : 0;
		}
		if (OutDiagnostic)
		{
			*OutDiagnostic = FString::Printf(
				TEXT("格线去除：未检测到格线（墨迹候选 %.2f%%、细墨 %.2f%%、最短线长 %dpx、容许倾斜 ±%d°）"),
				100.f * float(InkCount) / float(N),
				100.f * float(ThinCount) / float(N),
				MinRunV, FMath::RoundToInt(Params.MaxTiltDegrees));
		}
		return 0.f;
	}

	// 5) 填平：沿垂直于线的方向，取最近的非线、非墨像素的纸色补上
	const int32 MaxRadius = FMath::Clamp(Params.FillRadiusPixels, 1, 16);
	int32 Filled = 0;
	int32 DX[2] = { 1, -1 };
	int32 DY[2] = { 1, -1 };

	for (int32 Y = 0; Y < H; ++Y)
	{
		for (int32 X = 0; X < W; ++X)
		{
			const int32 Index = Y * W + X;
			if (!LineMask[Index])
			{
				continue;
			}

			// 竖线的垂直方向是左右，横线的垂直方向是上下
			const bool bVerticalLine = (Family[Index] == 1);

			float Accum = 0.f;
			float AccumR = 0.f;
			float AccumG = 0.f;
			float AccumB = 0.f;
			int32 Samples = 0;

			for (int32 D = 0; D < 2; ++D)
			{
				const int32 StepX = bVerticalLine ? DX[D] : 0;
				const int32 StepY = bVerticalLine ? 0 : DY[D];
				for (int32 S = 1; S <= MaxRadius; ++S)
				{
					const int32 SX = X + StepX * S;
					const int32 SY = Y + StepY * S;
					if (SX < 0 || SX >= W || SY < 0 || SY >= H)
					{
						break;
					}
					const int32 SIndex = SY * W + SX;
					// 跳过其它线像素和墨迹，只取真正的纸色
					if (LineMask[SIndex] || Ink[SIndex])
					{
						continue;
					}
					Accum += Gray.Data[SIndex];
					if (Color.IsValid())
					{
						const FColor& C = Color.Data[SIndex];
						AccumR += float(C.R);
						AccumG += float(C.G);
						AccumB += float(C.B);
					}
					++Samples;
					break;
				}
			}

			if (Samples == 0)
			{
				continue;
			}

			Gray.Data[Index] = Accum / float(Samples);
			if (Color.IsValid())
			{
				FColor& C = Color.Data[Index];
				C.R = uint8(FMath::Clamp(AccumR / float(Samples), 0.f, 255.f));
				C.G = uint8(FMath::Clamp(AccumG / float(Samples), 0.f, 255.f));
				C.B = uint8(FMath::Clamp(AccumB / float(Samples), 0.f, 255.f));
				C.A = 255;
			}
			++Filled;
		}
	}

	if (OutDiagnostic)
	{
		*OutDiagnostic = FString::Printf(
			TEXT("格线去除：竖线族 %d px / 横线族 %d px，填平 %d px（容许倾斜 ±%d°）"),
			VertPixels, HorzPixels, Filled, FMath::RoundToInt(Params.MaxTiltDegrees));
	}

	return float(Filled) / float(FMath::Max(1, N));
}

float CalliScanPreprocess::SuppressNonInkColors(
	FCalliColorImage& Color,
	const FCalliInkColorParams& Params,
	FString* OutDiagnostic)
{
	if (!Color.IsValid() || Params.Strength <= 0.f)
	{
		if (OutDiagnostic)
		{
			*OutDiagnostic = TEXT("墨色先验：跳过（图像无效或强度为 0）");
		}
		return 0.f;
	}

	const int32 N = Color.Data.Num();
	const float Strength = FMath::Clamp(Params.Strength, 0.f, 1.f);

	auto LumaOf = [](const FColor& P) -> int32
	{
		return FMath::Clamp(
			FMath::RoundToInt(0.114f * P.B + 0.587f * P.G + 0.299f * P.R), 0, 255);
	};
	auto ChromaOf = [](const FColor& P) -> int32
	{
		return FMath::Max3(int32(P.R), int32(P.G), int32(P.B))
			- FMath::Min3(int32(P.R), int32(P.G), int32(P.B));
	};
	auto PercentileOf = [](const int32* Hist, int32 Count, float Ratio) -> int32
	{
		if (Count <= 0)
		{
			return 0;
		}
		const int32 Target = FMath::Max(1, FMath::RoundToInt(
			float(Count) * FMath::Clamp(Ratio, 0.f, 1.f)));
		int32 Accum = 0;
		for (int32 Value = 0; Value < 256; ++Value)
		{
			Accum += Hist[Value];
			if (Accum >= Target)
			{
				return Value;
			}
		}
		return 255;
	};

	// 1) 全图亮度直方图：分出「亮像素」作为纸色样本，墨迹是暗像素，不参与纸色估计
	int32 LumaHist[256] = { 0 };
	for (const FColor& P : Color.Data)
	{
		++LumaHist[LumaOf(P)];
	}
	const int32 PaperLumaThreshold = PercentileOf(LumaHist, N, Params.PaperLumaPercentile);
	const int32 PaperLuma = PercentileOf(LumaHist, N, 0.75f);

	// 2) 亮像素的彩度中位数 = 纸色彩度。黑白纸接近 0，彩色纸/暖光下的纸会得到一个正的基准值。
	int32 ChromaHist[256] = { 0 };
	int32 BrightCount = 0;
	for (const FColor& P : Color.Data)
	{
		if (LumaOf(P) < PaperLumaThreshold)
		{
			continue;
		}
		++ChromaHist[FMath::Clamp(ChromaOf(P), 0, 255)];
		++BrightCount;
	}
	if (BrightCount <= 0)
	{
		// 整幅画面都偏暗（例如大幅墨迹占满）时退回全图统计，避免没有纸色基准
		for (const FColor& P : Color.Data)
		{
			++ChromaHist[FMath::Clamp(ChromaOf(P), 0, 255)];
			++BrightCount;
		}
	}
	const int32 PaperChroma = PercentileOf(ChromaHist, BrightCount, 0.50f);

	// 3) 彩度高出纸色的像素向纸色亮度插值：彩色线/标记被抹成纸色，黑墨的彩度低于纸色不受影响
	const float Tolerance = FMath::Max(
		1.f, FMath::Clamp(Params.ChromaTolerance, 0.02f, 0.6f) * 255.f);
	const float LowTolerance = Tolerance * 0.5f;

	int32 Suppressed = 0;
	int64 SuppR = 0;
	int64 SuppG = 0;
	int64 SuppB = 0;
	// 只处理「比墨明显亮」的彩色像素：朱丝栏红线 luma 约 85、纸 120、墨 20。
	// 暗墨（luma <= 0.55×纸）一律不动，避免把笔画边缘/飞白当成彩色抹掉。
	const int32 SuppressLumaFloor = FMath::RoundToInt(0.55f * float(PaperLuma));
	for (FColor& P : Color.Data)
	{
		const int32 PixelLuma = (30 * int32(P.R) + 59 * int32(P.G) + 11 * int32(P.B)) / 100;
		if (PixelLuma <= SuppressLumaFloor)
		{
			continue;
		}
		const float Excess = float(ChromaOf(P) - PaperChroma);
		if (Excess <= LowTolerance)
		{
			continue;
		}

		const float Weight = FMath::SmoothStep(LowTolerance, Tolerance, Excess) * Strength;
		if (Weight <= 0.f)
		{
			continue;
		}

		if (Weight > 0.5f)
		{
			++Suppressed;
			SuppR += P.R;
			SuppG += P.G;
			SuppB += P.B;
		}

		P.R = uint8(FMath::Clamp(FMath::RoundToInt(FMath::Lerp(float(P.R), float(PaperLuma), Weight)), 0, 255));
		P.G = uint8(FMath::Clamp(FMath::RoundToInt(FMath::Lerp(float(P.G), float(PaperLuma), Weight)), 0, 255));
		P.B = uint8(FMath::Clamp(FMath::RoundToInt(FMath::Lerp(float(P.B), float(PaperLuma), Weight)), 0, 255));
	}

	if (OutDiagnostic)
	{
		const int32 Inv = FMath::Max(1, Suppressed);
		*OutDiagnostic = FString::Printf(
			TEXT("墨色先验：纸色亮度 %d / 纸色彩度 %d，彩度容差 %.0f，屏蔽 %d px（被抹中位 RGB=(%d,%d,%d)）"),
			PaperLuma, PaperChroma, Tolerance, Suppressed,
			int32(SuppR / Inv), int32(SuppG / Inv), int32(SuppB / Inv));
	}
	return float(Suppressed) / float(FMath::Max(1, N));
}
