#include "Calli3DExtractor.h"
#include "Calli3DImageMath.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Misc/FileHelper.h"
#include "Modules/ModuleManager.h"

namespace CalliImpl
{
	FORCEINLINE int32 NearestOdd(float V)
	{
		int32 R = FMath::RoundToInt(V);
		if ((R & 1) == 0)
		{
			++R;
		}
		return FMath::Max(1, R);
	}

	// ------------------------------------------------------------------ 滤波

	/** 水平 1D 盒滤波，边界按边缘像素外插，O(N) */
	void BoxBlurH(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R)
	{
		Out.SetNumUninitialized(W * H);
		if (R < 1)
		{
			Out = In;
			return;
		}

		const int32 Window = 2 * R + 1;
		TArray<float> Prefix;
		Prefix.SetNumUninitialized(W + 1);

		for (int32 Y = 0; Y < H; ++Y)
		{
			const float* Row = In.GetData() + Y * W;
			float* Dst = Out.GetData() + Y * W;
			Prefix[0] = 0.f;
			for (int32 X = 0; X < W; ++X)
			{
				Prefix[X + 1] = Prefix[X] + Row[X];
			}
			for (int32 X = 0; X < W; ++X)
			{
				const int32 Lo = X - R;
				const int32 Hi = X + R;
				const int32 LoC = FMath::Max(Lo, 0);
				const int32 HiC = FMath::Min(Hi, W - 1);
				float Sum = Prefix[HiC + 1] - Prefix[LoC];
				if (Lo < 0)
				{
					Sum += float(-Lo) * Row[0];
				}
				if (Hi > W - 1)
				{
					Sum += float(Hi - (W - 1)) * Row[W - 1];
				}
				Dst[X] = Sum / float(Window);
			}
		}
	}

	/** 垂直 1D 盒滤波 */
	void BoxBlurV(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R)
	{
		Out.SetNumUninitialized(W * H);
		if (R < 1)
		{
			Out = In;
			return;
		}

		const int32 Window = 2 * R + 1;
		TArray<float> Prefix;
		Prefix.SetNumUninitialized(H + 1);

		for (int32 X = 0; X < W; ++X)
		{
			Prefix[0] = 0.f;
			for (int32 Y = 0; Y < H; ++Y)
			{
				Prefix[Y + 1] = Prefix[Y] + In[Y * W + X];
			}
			for (int32 Y = 0; Y < H; ++Y)
			{
				const int32 Lo = Y - R;
				const int32 Hi = Y + R;
				const int32 LoC = FMath::Max(Lo, 0);
				const int32 HiC = FMath::Min(Hi, H - 1);
				float Sum = Prefix[HiC + 1] - Prefix[LoC];
				if (Lo < 0)
				{
					Sum += float(-Lo) * In[X];
				}
				if (Hi > H - 1)
				{
					Sum += float(Hi - (H - 1)) * In[(H - 1) * W + X];
				}
				Out[Y * W + X] = Sum / float(Window);
			}
		}
	}

	/** 3 次盒滤波逼近高斯（方差等价），高斯模糊在 4K 图上也是 O(N) */
	void GaussianBlurBox(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, float Sigma)
	{
		if (Sigma < 0.6f)
		{
			Out = In;
			return;
		}

		const float RadiusF = (FMath::Sqrt(4.f * Sigma * Sigma + 1.f) - 1.f) * 0.5f;
		const int32 R = FMath::Max(1, FMath::RoundToInt(RadiusF));

		TArray<float> A = In;
		TArray<float> B;
		for (int32 Pass = 0; Pass < 3; ++Pass)
		{
			BoxBlurH(A, B, W, H, R);
			BoxBlurV(B, A, W, H, R);
		}
		Out = MoveTemp(A);
	}

	/** 水平方向滑窗极值（单调队列），边界钳制 */
	void SlidingExtremeH(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R, bool bMax)
	{
		Out.SetNumUninitialized(W * H);
		const int32 ExtLen = W + 2 * R;
		TArray<int32> Dq;
		Dq.SetNumUninitialized(ExtLen);

		for (int32 Y = 0; Y < H; ++Y)
		{
			const float* Row = In.GetData() + Y * W;
			float* Dst = Out.GetData() + Y * W;
			int32 Head = 0;
			int32 Tail = 0;
			for (int32 K = 0; K < ExtLen; ++K)
			{
				const int32 Src = FMath::Clamp(K - R, 0, W - 1);
				const float V = Row[Src];
				while (Tail > Head)
				{
					const float Back = Row[Dq[Tail - 1]];
					if (bMax ? (Back <= V) : (Back >= V))
					{
						--Tail;
					}
					else
					{
						break;
					}
				}
				Dq[Tail++] = Src;

				const int32 OutX = K - 2 * R;
				if (OutX >= 0)
				{
					while (Dq[Head] < OutX - R)
					{
						++Head;
					}
					Dst[OutX] = Row[Dq[Head]];
				}
			}
		}
	}

	/** 垂直方向滑窗极值 */
	void SlidingExtremeV(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R, bool bMax)
	{
		Out.SetNumUninitialized(W * H);
		const int32 ExtLen = H + 2 * R;
		TArray<int32> Dq;
		Dq.SetNumUninitialized(ExtLen);

		for (int32 X = 0; X < W; ++X)
		{
			int32 Head = 0;
			int32 Tail = 0;
			for (int32 K = 0; K < ExtLen; ++K)
			{
				const int32 Src = FMath::Clamp(K - R, 0, H - 1);
				const float V = In[Src * W + X];
				while (Tail > Head)
				{
					const float Back = In[Dq[Tail - 1] * W + X];
					if (bMax ? (Back <= V) : (Back >= V))
					{
						--Tail;
					}
					else
					{
						break;
					}
				}
				Dq[Tail++] = Src;

				const int32 OutY = K - 2 * R;
				if (OutY >= 0)
				{
					while (Dq[Head] < OutY - R)
					{
						++Head;
					}
					Out[OutY * W + X] = In[Dq[Head] * W + X];
				}
			}
		}
	}

	/** 灰度闭运算（先膨胀后腐蚀），等价 scipy grey_closing(size=(S,S)) */
	void GreyClosing(TArray<float>& Img, int32 W, int32 H, int32 Size)
	{
		const int32 R = FMath::Max(1, Size / 2);
		TArray<float> Tmp;
		TArray<float> Dst;
		SlidingExtremeH(Img, Tmp, W, H, R, true);
		SlidingExtremeV(Tmp, Dst, W, H, R, true);
		SlidingExtremeH(Dst, Tmp, W, H, R, false);
		SlidingExtremeV(Tmp, Img, W, H, R, false);
	}

	/** 二维盒滤波（先水平后垂直，边界钳制） */
	void BoxFilter2D(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R)
	{
		TArray<float> Tmp;
		BoxBlurH(In, Tmp, W, H, R);
		BoxBlurV(Tmp, Out, W, H, R);
	}

	/** 局部均值 / 标准差（用两次盒滤波代替积分图，省一半内存） */
	void BoxMeanStd(const TArray<float>& Img, int32 W, int32 H, int32 Win, TArray<float>& OutMean, TArray<float>& OutStd)
	{
		const int32 N = W * H;
		OutMean.SetNumUninitialized(N);
		OutStd.SetNumUninitialized(N);
		if (Win < 3)
		{
			Win = 3;
		}
		if ((Win & 1) == 0)
		{
			++Win;
		}
		const int32 R = Win / 2;

		TArray<float> Sq;
		Sq.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Sq[i] = Img[i] * Img[i];
		}

		TArray<float> SqBlur;
		BoxFilter2D(Img, OutMean, W, H, R);
		BoxFilter2D(Sq, SqBlur, W, H, R);

		for (int32 i = 0; i < N; ++i)
		{
			const float Mean = OutMean[i];
			const float Var = FMath::Max(SqBlur[i] - Mean * Mean, 0.f);
			OutStd[i] = FMath::Sqrt(Var);
		}
	}

	// ------------------------------------------------------------------ 形态学 / 连通域

	/** 3x3 中值（二值图退化为 5/9 多数表决） */
	void Median3x3(TArray<uint8>& Mask, int32 W, int32 H)
	{
		TArray<uint8> Src = Mask;
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				int32 Sum = 0;
				for (int32 DY = -1; DY <= 1; ++DY)
				{
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						if (Src[FMath::Clamp(Y + DY, 0, H - 1) * W + FMath::Clamp(X + DX, 0, W - 1)])
						{
							++Sum;
						}
					}
				}
				Mask[Y * W + X] = (Sum >= 5) ? 1 : 0;
			}
		}
	}

	/** 方形结构元腐蚀（分离式最小值滤波），radius = 1 即 3x3 全 1 */
	void ErodeSquare(TArray<uint8>& Mask, int32 W, int32 H, int32 Radius)
	{
		if (Radius < 1)
		{
			return;
		}
		TArray<uint8> Src = Mask;
		if (Radius == 1)
		{
			for (int32 Y = 0; Y < H; ++Y)
			{
				for (int32 X = 0; X < W; ++X)
				{
					uint8 V = 1;
					for (int32 DY = -1; DY <= 1 && V; ++DY)
					{
						for (int32 DX = -1; DX <= 1; ++DX)
						{
							if (!Src[FMath::Clamp(Y + DY, 0, H - 1) * W + FMath::Clamp(X + DX, 0, W - 1)])
							{
								V = 0;
								break;
							}
						}
					}
					Mask[Y * W + X] = V;
				}
			}
			return;
		}

		// 通用：先水平后垂直
		TArray<uint8> Tmp;
		Tmp.SetNumUninitialized(W * H);
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				uint8 V = 1;
				for (int32 DX = -Radius; DX <= Radius; ++DX)
				{
					if (!Src[Y * W + FMath::Clamp(X + DX, 0, W - 1)])
					{
						V = 0;
						break;
					}
				}
				Tmp[Y * W + X] = V;
			}
		}
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				uint8 V = 1;
				for (int32 DY = -Radius; DY <= Radius; ++DY)
				{
					if (!Tmp[FMath::Clamp(Y + DY, 0, H - 1) * W + X])
					{
						V = 0;
						break;
					}
				}
				Mask[Y * W + X] = V;
			}
		}
	}

	struct FLabels
	{
		TArray<int32> Label;            // 0 = 背景
		TArray<int32> Areas;            // 下标 0 对应 label 1
		TArray<FCalliGlyphBox> Boxes;   // 下标 0 对应 label 1
		int32 Count = 0;
	};

	/** 4 连通域标记（与 scipy.ndimage.label 默认结构一致） */
	void LabelComponents(const TArray<uint8>& Mask, int32 W, int32 H, FLabels& Out)
	{
		const int32 N = W * H;
		Out.Label.Init(0, N);
		Out.Areas.Reset();
		Out.Boxes.Reset();
		Out.Count = 0;

		TArray<int32> Stack;
		Stack.Reserve(1024);

		for (int32 Start = 0; Start < N; ++Start)
		{
			if (!Mask[Start] || Out.Label[Start] != 0)
			{
				continue;
			}

			const int32 LabelId = ++Out.Count;
			Stack.Reset();
			Stack.Add(Start);
			Out.Label[Start] = LabelId;

			int32 Area = 0;
			int32 MinX = W, MinY = H, MaxX = -1, MaxY = -1;

			while (Stack.Num() > 0)
			{
				const int32 Idx = Stack.Pop();
				const int32 X = Idx % W;
				const int32 Y = Idx / W;
				++Area;
				MinX = FMath::Min(MinX, X);
				MaxX = FMath::Max(MaxX, X);
				MinY = FMath::Min(MinY, Y);
				MaxY = FMath::Max(MaxY, Y);

				const int32 NB[4][2] = { { X - 1, Y }, { X + 1, Y }, { X, Y - 1 }, { X, Y + 1 } };
				for (int32 K = 0; K < 4; ++K)
				{
					const int32 NX = NB[K][0];
					const int32 NY = NB[K][1];
					if (NX < 0 || NX >= W || NY < 0 || NY >= H)
					{
						continue;
					}
					const int32 NIdx = NY * W + NX;
					if (Mask[NIdx] && Out.Label[NIdx] == 0)
					{
						Out.Label[NIdx] = LabelId;
						Stack.Add(NIdx);
					}
				}
			}

			FCalliGlyphBox Box;
			Box.X0 = MinX;
			Box.Y0 = MinY;
			Box.X1 = MaxX + 1;
			Box.Y1 = MaxY + 1;
			Out.Areas.Add(Area);
			Out.Boxes.Add(Box);
		}
	}

	/** 形态学开重建：只删「整块都太细」的碎片，不削笔画尖端 */
	void OpeningByReconstruction(TArray<uint8>& Mask, int32 W, int32 H, int32 Radius)
	{
		TArray<uint8> Eroded = Mask;
		ErodeSquare(Eroded, W, H, Radius);
		if (!Eroded.Contains(1))
		{
			return;
		}

		FLabels Labels;
		LabelComponents(Mask, W, H, Labels);

		TArray<uint8> Keep;
		Keep.Init(0, Labels.Count + 1);
		for (int32 i = 0; i < W * H; ++i)
		{
			if (Eroded[i])
			{
				const int32 L = Labels.Label[i];
				if (L > 0)
				{
					Keep[L] = 1;
				}
			}
		}

		for (int32 i = 0; i < W * H; ++i)
		{
			const int32 L = Labels.Label[i];
			Mask[i] = (L > 0 && Keep[L]) ? 1 : 0;
		}
	}

	/**
	 * 连通域面积过滤，同时返回统计量。
	 * 阈值是像素面积，由 BlobAreaLimits 按实测笔画宽换算，这里不出现任何绝对像素常量。
	 */
	void FilterComponents(
		TArray<uint8>& Mask,
		int32 W,
		int32 H,
		float MinAreaPx,
		float MaxAreaPx,
		int32& OutRawCount,
		int32& OutSmallCount,
		int32& OutBigCount,
		int32& OutFinalCount)
	{
		FLabels Labels;
		LabelComponents(Mask, W, H, Labels);

		OutRawCount = Labels.Count;
		OutSmallCount = 0;
		OutBigCount = 0;
		OutFinalCount = 0;

		TArray<uint8> Keep;
		Keep.Init(0, Labels.Count + 1);
		for (int32 i = 0; i < Labels.Count; ++i)
		{
			const double Area = double(Labels.Areas[i]);
			if (Area < double(MinAreaPx))
			{
				++OutSmallCount;
			}
			else if (Area > double(MaxAreaPx))
			{
				++OutBigCount;
			}
			else
			{
				Keep[i + 1] = 1;
				++OutFinalCount;
			}
		}

		for (int32 i = 0; i < W * H; ++i)
		{
			const int32 L = Labels.Label[i];
			Mask[i] = (L > 0 && Keep[L]) ? 1 : 0;
		}
	}

	/** 把「几个笔画宽²」「全图占比」换算成像素面积，保证同一套系数对任意图成立 */
	void BlobAreaLimits(
		const FCalliExtractParams& Params,
		int32 W,
		int32 H,
		float StrokeWidthPx,
		float& OutMinPx,
		float& OutMaxPx)
	{
		const float W2 = FMath::Square(FMath::Max(StrokeWidthPx, 1.f));
		OutMinPx = FMath::Max(Params.MinBlobStrokeSquares * W2, 1.f);
		OutMaxPx = FMath::Max(Params.MaxBlobCoverage, 0.05f) * float(W) * float(H);
	}

	// ------------------------------------------------------------------ 其它

	/** Otsu 阈值（对给定数值范围做 256 bin 直方图） */
	float OtsuThreshold(const TArray<float>& Values, float Lo, float Hi)
	{
		constexpr int32 Bins = 256;
		TArray<int32> Hist;
		Hist.Init(0, Bins);

		const float Range = FMath::Max(Hi - Lo, 1e-6f);
		for (float V : Values)
		{
			const int32 B = FMath::Clamp(int32((V - Lo) / Range * (Bins - 1)), 0, Bins - 1);
			++Hist[B];
		}

		const double Total = double(Values.Num());
		double SumAll = 0.0;
		for (int32 i = 0; i < Bins; ++i)
		{
			SumAll += double(Hist[i]) * i;
		}

		double SumB = 0.0;
		double WeightB = 0.0;
		double Best = -1.0;
		int32 BestBin = Bins / 2;

		for (int32 i = 0; i < Bins; ++i)
		{
			WeightB += Hist[i];
			if (WeightB <= 0.0)
			{
				continue;
			}
			SumB += double(Hist[i]) * i;
			const double WeightF = Total - WeightB;
			if (WeightF <= 0.0)
			{
				break;
			}
			const double MeanB = SumB / WeightB;
			const double MeanF = (SumAll - SumB) / WeightF;
			const double Var = WeightB * WeightF * (MeanB - MeanF) * (MeanB - MeanF);
			if (Var > Best)
			{
				Best = Var;
				BestBin = i;
			}
		}

		return Lo + (float(BestBin) / float(Bins - 1)) * Range;
	}

	/** 粗估笔画宽度（与极性无关）：大尺度归一化 → Otsu → 少数类 → 距离变换中值 × 2 */
	float EstimateStrokeWidth(const FCalliGrayImage& Img)
	{
		const int32 W = Img.Width;
		const int32 H = Img.Height;
		const int32 N = W * H;

		TArray<float> Blur;
		GaussianBlurBox(Img.Data, Blur, W, H, FMath::Max(1.f, float(FMath::Min(W, H)) / 8.f));

		TArray<float> Ratio;
		Ratio.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Ratio[i] = Img.Data[i] / FMath::Max(Blur[i], 1.f);
		}

		const float T = OtsuThreshold(Ratio, 0.f, 2.f);

		int32 LowCount = 0;
		for (int32 i = 0; i < N; ++i)
		{
			LowCount += (Ratio[i] < T) ? 1 : 0;
		}
		const bool bLowIsStroke = (LowCount * 2 < N);

		TArray<uint8> Coarse;
		Coarse.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			const bool bLow = Ratio[i] < T;
			Coarse[i] = (bLow == bLowIsStroke) ? 1 : 0;
		}

		// EDT2D 输出的是「到最近非 0 像素」的距离：直接传 Coarse（笔画=1）会让笔画内部
		// 全部得到 0，中值恒为 0，笔画宽就永远等于下限 1px。取反后再传，量到的才是
		// 「笔画内部到笔画边缘」的距离。
		TArray<uint8> Bg;
		Bg.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Bg[i] = Coarse[i] ? 0 : 1;
		}
		TArray<float> Dist;
		CalliMath::EDT2D(Bg, W, H, Dist);

		TArray<float> Samples;
		Samples.Reserve(FMath::Max(LowCount, 1));
		for (int32 i = 0; i < N; ++i)
		{
			if (Coarse[i])
			{
				Samples.Add(Dist[i]);
			}
		}
		if (Samples.Num() < 16)
		{
			return 6.f;
		}
		Samples.Sort();
		const float Median = Samples[Samples.Num() / 2];
		// 不设绝对上下限：1px 是图像能表达的最小笔画，上限交给调用方的自适应逻辑
		return FMath::Max(Median * 2.f, 1.f);
	}

	// ------------------------------------------------------------------ 分字（连通域聚类）

	struct FPiece
	{
		int32 X0 = 0;
		int32 Y0 = 0;
		int32 X1 = 0;
		int32 Y1 = 0;
		int32 Area = 0;
		int32 Width() const { return X1 - X0; }
		int32 Height() const { return Y1 - Y0; }
	};

	FPiece MergePieces(const FPiece& A, const FPiece& B)
	{
		FPiece M;
		M.X0 = FMath::Min(A.X0, B.X0);
		M.Y0 = FMath::Min(A.Y0, B.Y0);
		M.X1 = FMath::Max(A.X1, B.X1);
		M.Y1 = FMath::Max(A.Y1, B.Y1);
		M.Area = A.Area + B.Area;
		return M;
	}

	float MedianInt(TArray<int32> Values)
	{
		if (Values.Num() == 0)
		{
			return 0.f;
		}
		Values.Sort();
		const int32 n = Values.Num();
		return (n & 1) ? float(Values[n / 2]) : 0.5f * float(Values[n / 2 - 1] + Values[n / 2]);
	}

	/**
	 * 横排文字分片：连通域 → 垂直重叠聚行 → 行内水平重叠合并 → 小碎块归并 → 偏旁归并。
	 * 移植自 handwriting-stand-up 的 prepare.py，按 §4.10 修正两处：
	 *   1. 水平重叠阈值 0.5 → 0.7（左右偏旁本来只交叠一小段）
	 *   2. merge_gap 判据必须是 0 <= gap < merge_gap（负 gap 是重叠，否则链式吞并）
	 */
	void GroupHorizontal(const TArray<uint8>& Sub, int32 W, int32 H, float MergeGapRatio, TArray<FPiece>& Out)
	{
		Out.Reset();

		FLabels Labels;
		LabelComponents(Sub, W, H, Labels);
		if (Labels.Count == 0)
		{
			return;
		}

		TArray<FPiece> Comps;
		Comps.Reserve(Labels.Count);
		for (int32 i = 0; i < Labels.Count; ++i)
		{
			FPiece P;
			P.X0 = Labels.Boxes[i].X0;
			P.Y0 = Labels.Boxes[i].Y0;
			P.X1 = Labels.Boxes[i].X1;
			P.Y1 = Labels.Boxes[i].Y1;
			P.Area = Labels.Areas[i];
			Comps.Add(P);
		}

		// 参考尺度：连通域宽度中位数（不是行高 —— 行书里每个字都比行高窄）
		TArray<int32> Widths;
		Widths.Reserve(Comps.Num());
		for (const FPiece& C : Comps)
		{
			Widths.Add(C.Width());
		}
		const float MedianWidth = FMath::Max(MedianInt(Widths), 1.f);
		const float MergeGap = MergeGapRatio * MedianWidth;

		// 1) 按垂直重叠聚行（面积大的先占位，避免小偏旁抢行）
		TArray<FPiece> SortedComps = Comps;
		SortedComps.Sort([](const FPiece& A, const FPiece& B) { return A.Area > B.Area; });

		struct FLine
		{
			TArray<FPiece> Pieces;
			int32 Y0 = 0;
			int32 Y1 = 0;
		};
		TArray<FLine> Lines;

		for (const FPiece& C : SortedComps)
		{
			bool bPlaced = false;
			for (FLine& L : Lines)
			{
				const int32 Ov = FMath::Min(L.Y1, C.Y1) - FMath::Max(L.Y0, C.Y0);
				const int32 MinH = FMath::Min(L.Y1 - L.Y0, C.Y1 - C.Y0);
				if (Ov > 0.3f * float(MinH))
				{
					L.Pieces.Add(C);
					L.Y0 = FMath::Min(L.Y0, C.Y0);
					L.Y1 = FMath::Max(L.Y1, C.Y1);
					bPlaced = true;
					break;
				}
			}
			if (!bPlaced)
			{
				FLine NewLine;
				NewLine.Pieces.Add(C);
				NewLine.Y0 = C.Y0;
				NewLine.Y1 = C.Y1;
				Lines.Add(NewLine);
			}
		}

		Lines.Sort([](const FLine& A, const FLine& B) { return A.Y0 < B.Y0; });

		for (FLine& L : Lines)
		{
			TArray<FPiece> Big = L.Pieces;
			Big.Sort([](const FPiece& A, const FPiece& B) { return A.X0 < B.X0; });

			TArray<int32> Areas;
			Areas.Reserve(Big.Num());
			for (const FPiece& C : Big)
			{
				Areas.Add(C.Area);
			}
			const float MedianArea = FMath::Max(MedianInt(Areas), 1.f);

			TArray<FPiece> Small;
			TArray<FPiece> Large;
			for (const FPiece& C : Big)
			{
				if (float(C.Area) < 0.12f * MedianArea)
				{
					Small.Add(C);
				}
				else
				{
					Large.Add(C);
				}
			}

			TArray<FPiece> Row;
			for (const FPiece& C : Large)
			{
				if (Row.Num() > 0)
				{
					const FPiece& P = Row.Last();
					const int32 Ov = FMath::Min(P.X1, C.X1) - FMath::Max(P.X0, C.X0);
					const int32 Gap = C.X0 - P.X1;
					const float MinW = float(FMath::Min(P.Width(), C.Width()));
					if (float(Ov) > 0.7f * MinW || (MergeGap > 0.f && Gap >= 0 && float(Gap) < MergeGap))
					{
						Row.Last() = MergePieces(P, C);
						continue;
					}
				}
				Row.Add(C);
			}

			// 小碎块就近归到最近的字块
			for (const FPiece& S : Small)
			{
				if (Row.Num() == 0)
				{
					Row.Add(S);
					continue;
				}
				const float SX = 0.5f * float(S.X0 + S.X1);
				int32 Best = 0;
				float BestDist = TNumericLimits<float>::Max();
				for (int32 i = 0; i < Row.Num(); ++i)
				{
					const float D = FMath::Abs(0.5f * float(Row[i].X0 + Row[i].X1) - SX);
					if (D < BestDist)
					{
						BestDist = D;
						Best = i;
					}
				}
				Row[Best] = MergePieces(Row[Best], S);
			}

			// 偏旁归并：只有明显窄于常规字的片才并入较近邻，且合并后不超过 1.4 个字宽
			if (Row.Num() > 1)
			{
				TArray<int32> RowWidths;
				RowWidths.Reserve(Row.Num());
				for (const FPiece& P : Row)
				{
					RowWidths.Add(P.Width());
				}
				const float RowMedianWidth = FMath::Max(MedianInt(RowWidths), 1.f);

				bool bChanged = true;
				while (bChanged && Row.Num() > 1)
				{
					bChanged = false;

					TArray<int32> Order;
					Order.Reserve(Row.Num());
					for (int32 i = 0; i < Row.Num(); ++i)
					{
						Order.Add(i);
					}
					Order.Sort([&Row](int32 A, int32 B) { return Row[A].Width() < Row[B].Width(); });

					for (int32 oi = 0; oi < Order.Num(); ++oi)
					{
						const int32 i = Order[oi];
						if (float(Row[i].Width()) >= 0.35f * RowMedianWidth)
						{
							break;
						}
						int32 BestJ = INDEX_NONE;
						int32 BestOverlap = TNumericLimits<int32>::Max();
						for (int32 j = i - 1; j <= i + 1; j += 2)
						{
							if (j < 0 || j >= Row.Num())
							{
								continue;
							}
							const int32 Ovl = FMath::Max(Row[j].X0, Row[i].X0) - FMath::Min(Row[j].X1, Row[i].X1);
							if (Ovl < BestOverlap)
							{
								BestOverlap = Ovl;
								BestJ = j;
							}
						}
						if (BestJ == INDEX_NONE)
						{
							continue;
						}
						const int32 A = FMath::Min(i, BestJ);
						const int32 B = FMath::Max(i, BestJ);
						const FPiece Merged = MergePieces(Row[A], Row[B]);
						if (float(Merged.Width()) <= 1.4f * RowMedianWidth)
						{
							Row.RemoveAt(B);
							Row[A] = Merged;
							bChanged = true;
							break;
						}
					}
				}
			}

			Out.Append(Row);
		}
	}

	/** 连通域聚类分字：竖排图转置后走同一套横排逻辑 */
	void SplitByCluster(const TArray<uint8>& Mask, int32 W, int32 H, float MergeGapRatio, TArray<FCalliGlyphBox>& Out)
	{
		Out.Reset();

		// 整图前景 bbox
		int32 MinX = W, MinY = H, MaxX = -1, MaxY = -1;
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				if (Mask[Y * W + X])
				{
					MinX = FMath::Min(MinX, X);
					MaxX = FMath::Max(MaxX, X);
					MinY = FMath::Min(MinY, Y);
					MaxY = FMath::Max(MaxY, Y);
				}
			}
		}
		if (MaxX < 0 || MaxY < 0)
		{
			return;
		}

		const int32 SW = MaxX - MinX + 1;
		const int32 SH = MaxY - MinY + 1;

		TArray<uint8> Sub;
		Sub.SetNumUninitialized(SW * SH);
		for (int32 Y = 0; Y < SH; ++Y)
		{
			for (int32 X = 0; X < SW; ++X)
			{
				Sub[Y * SW + X] = Mask[(MinY + Y) * W + (MinX + X)];
			}
		}

		const bool bVertical = SW < int32(float(SH) * 0.8f);
		TArray<FPiece> Pieces;

		if (bVertical)
		{
			TArray<uint8> SubT;
			SubT.SetNumUninitialized(SW * SH);
			for (int32 Y = 0; Y < SH; ++Y)
			{
				for (int32 X = 0; X < SW; ++X)
				{
					SubT[X * SH + Y] = Sub[Y * SW + X];
				}
			}
			GroupHorizontal(SubT, SH, SW, MergeGapRatio, Pieces);
			for (const FPiece& P : Pieces)
			{
				FCalliGlyphBox Box;
				Box.X0 = MinX + P.Y0;
				Box.X1 = MinX + P.Y1;
				Box.Y0 = MinY + P.X0;
				Box.Y1 = MinY + P.X1;
				Out.Add(Box);
			}
		}
		else
		{
			GroupHorizontal(Sub, SW, SH, MergeGapRatio, Pieces);
			for (const FPiece& P : Pieces)
			{
				FCalliGlyphBox Box;
				Box.X0 = MinX + P.X0;
				Box.X1 = MinX + P.X1;
				Box.Y0 = MinY + P.Y0;
				Box.Y1 = MinY + P.Y1;
				Out.Add(Box);
			}
		}
	}

	// ------------------------------------------------------------------ 分字（XY-cut 兜底）

	struct FIntRange
	{
		int32 A = 0;
		int32 B = 0;
	};

	void CutRanges(const TArray<int32>& Profile, int32 MinGap, float Thr, TArray<FIntRange>& Out)
	{
		Out.Reset();
		const int32 N = Profile.Num();
		int32 Start = 0;
		int32 i = 0;
		while (i < N)
		{
			if (float(Profile[i]) < Thr)
			{
				int32 j = i;
				while (j < N && float(Profile[j]) < Thr)
				{
					++j;
				}
				if (j - i >= MinGap && i > 0 && j < N)
				{
					if (i - Start > 2)
					{
						FIntRange R;
						R.A = Start;
						R.B = i;
						Out.Add(R);
					}
					Start = j;
				}
				i = j;
			}
			else
			{
				++i;
			}
		}
		if (N - Start > 2)
		{
			FIntRange R;
			R.A = Start;
			R.B = N;
			Out.Add(R);
		}
	}

	void XYCut(const TArray<uint8>& Mask, int32 W, int32 H, FCalliGlyphBox Box, bool bHorizontal, int32 MinGap, int32 Depth,
		TArray<FCalliGlyphBox>& Out)
	{
		if (Depth <= 0 || Box.Width() < 4 || Box.Height() < 4)
		{
			Out.Add(Box);
			return;
		}

		TArray<int32> Profile;
		if (bHorizontal)
		{
			Profile.Init(0, Box.Height());
			for (int32 Y = Box.Y0; Y < Box.Y1; ++Y)
			{
				int32 Sum = 0;
				for (int32 X = Box.X0; X < Box.X1; ++X)
				{
					Sum += Mask[Y * W + X];
				}
				Profile[Y - Box.Y0] = Sum;
			}
		}
		else
		{
			Profile.Init(0, Box.Width());
			for (int32 X = Box.X0; X < Box.X1; ++X)
			{
				int32 Sum = 0;
				for (int32 Y = Box.Y0; Y < Box.Y1; ++Y)
				{
					Sum += Mask[Y * W + X];
				}
				Profile[X - Box.X0] = Sum;
			}
		}

		const float Thr = FMath::Max(1.f, float(bHorizontal ? Box.Width() : Box.Height()) * 0.004f);

		TArray<FIntRange> Spans;
		CutRanges(Profile, MinGap, Thr, Spans);
		if (Spans.Num() <= 1)
		{
			if (Depth <= 1)
			{
				Out.Add(Box);
				return;
			}
			XYCut(Mask, W, H, Box, !bHorizontal, MinGap, Depth - 1, Out);
			return;
		}

		for (const FIntRange& R : Spans)
		{
			FCalliGlyphBox Sub = Box;
			if (bHorizontal)
			{
				Sub.Y0 = Box.Y0 + R.A;
				Sub.Y1 = Box.Y0 + R.B;
			}
			else
			{
				Sub.X0 = Box.X0 + R.A;
				Sub.X1 = Box.X0 + R.B;
			}
			XYCut(Mask, W, H, Sub, !bHorizontal, MinGap, Depth - 1, Out);
		}
	}

	void SplitByXYCut(const TArray<uint8>& Mask, int32 W, int32 H, int32 MinGap, TArray<FCalliGlyphBox>& Out)
	{
		Out.Reset();
		int32 MinX = W, MinY = H, MaxX = -1, MaxY = -1;
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				if (Mask[Y * W + X])
				{
					MinX = FMath::Min(MinX, X);
					MaxX = FMath::Max(MaxX, X);
					MinY = FMath::Min(MinY, Y);
					MaxY = FMath::Max(MaxY, Y);
				}
			}
		}
		if (MaxX < 0)
		{
			return;
		}

		FCalliGlyphBox Whole;
		Whole.X0 = MinX;
		Whole.Y0 = MinY;
		Whole.X1 = MaxX + 1;
		Whole.Y1 = MaxY + 1;

		TArray<FCalliGlyphBox> CandA;
		TArray<FCalliGlyphBox> CandB;
		XYCut(Mask, W, H, Whole, false, MinGap, 6, CandA);
		XYCut(Mask, W, H, Whole, true, MinGap, 6, CandB);

		// 两种起始方向各跑一遍，取「块数多、尺寸更均匀」的结果
		auto ScoreBoxes = [](const TArray<FCalliGlyphBox>& Boxes)
		{
			if (Boxes.Num() == 0)
			{
				return -1000.f;
			}
			float SumW = 0.f;
			float SumH = 0.f;
			for (const FCalliGlyphBox& B : Boxes)
			{
				SumW += float(B.Width());
				SumH += float(B.Height());
			}
			const float MeanW = SumW / Boxes.Num();
			const float MeanH = SumH / Boxes.Num();
			float VarW = 0.f;
			float VarH = 0.f;
			for (const FCalliGlyphBox& B : Boxes)
			{
				VarW += FMath::Square(float(B.Width()) - MeanW);
				VarH += FMath::Square(float(B.Height()) - MeanH);
			}
			const float StdW = FMath::Sqrt(VarW / Boxes.Num());
			const float StdH = FMath::Sqrt(VarH / Boxes.Num());
			const float Cv = StdW / FMath::Max(MeanW, 1.f) + StdH / FMath::Max(MeanH, 1.f);
			return float(Boxes.Num()) - Cv;
		};

		Out = (ScoreBoxes(CandA) >= ScoreBoxes(CandB)) ? CandA : CandB;
	}

	/**
	 * 去掉尺寸/面积明显不成立的块，并按面积截断数量。
	 * 所有阈值都挂在「中位字高 / 笔画宽」上：同一套系数对硬笔、毛笔、拓片都成立。
	 */
	void CleanGlyphs(
		TArray<FCalliGlyphBox>& Boxes,
		const TArray<uint8>& Mask,
		int32 W,
		int32 H,
		int32 MaxGlyphs,
		float StrokeWidthPx,
		bool bVertical,
		float AdoptPerpRatio)
	{
		if (Boxes.Num() == 0)
		{
			return;
		}

		TArray<int32> Areas;
		Areas.Reserve(Boxes.Num());
		for (const FCalliGlyphBox& B : Boxes)
		{
			Areas.Add(B.Area());
		}
		const float MedianArea = FMath::Max(MedianInt(Areas), 1.f);

		TArray<int32> Heights;
		Heights.Reserve(Boxes.Num());
		for (const FCalliGlyphBox& B : Boxes)
		{
			Heights.Add(B.Height());
		}
		const float MedianHeight = FMath::Max(MedianInt(Heights), 1.f);
		const float MinSide = FMath::Max(0.15f * MedianHeight, 1.f);
		const float MinInk = FMath::Max(2.f * FMath::Square(FMath::Max(StrokeWidthPx, 1.f)), 1.f);

		// 被滤掉的小块里，哪些是「实心真墨」（如「小」右边那一点），后面要救回来
		struct FRejectedGlyph
		{
			FCalliGlyphBox Box;
			int32 Ink = 0;
		};
		TArray<FRejectedGlyph> Rejected;

		TArray<FCalliGlyphBox> Kept;
		for (const FCalliGlyphBox& B : Boxes)
		{
			int32 Count = 0;
			for (int32 Y = B.Y0; Y < B.Y1; ++Y)
			{
				for (int32 X = B.X0; X < B.X1; ++X)
				{
					Count += Mask[Y * W + X];
				}
			}

			const bool bTooSmall = float(B.Width()) < MinSide || float(B.Height()) < MinSide
				|| float(B.Area()) < 0.05f * MedianArea;
			if (bTooSmall || float(Count) < MinInk)
			{
				FRejectedGlyph R;
				R.Box = B;
				R.Ink = Count;
				Rejected.Add(R);
				continue;
			}
			Kept.Add(B);
		}

		// 小笔画救回：尺寸/排序不达标、但本身是「实心墨」且紧挨着某个保留字块的小块，
		// 把它的 bbox 并进最近的那个字块，而不是丢掉 —— 否则像「小」右边那一点这种
		// 独立小笔画会整块消失，永远进不了建模（跟面数预算无关）。
		//
		// 沿阅读轴（字与字排开的方向）允许 0.35 字高；并排轴（列宽方向）只允许
		// AdoptPerpRatio 字高，见下方注释。墨量 ≥ 自身框面积 25%（空地上的稀疏纸纹噪点不满足）。
		const float AdoptMargin = 0.35f * MedianHeight;
		// 并排方向的接缝上限：真实小笔画与主字块的间隙是「笔画宽」量级，
		// 而隔壁列的小字（标题/署名）与正文边缘的间隙是「列间距」量级（约 0.2~0.4 字高）。
		// 只限这一个方向，就能救回散笔又不把隔壁列的小字吞进来（吞进来会把 bbox 撑宽到隔壁列，
		// 分列时两列被并成一列，字数约束整体失效）。
		const float AdoptPerpMargin = FMath::Max(0.02f, AdoptPerpRatio) * MedianHeight;
		int32 AdoptedCount = 0;
		auto TryAdopt = [&](const FCalliGlyphBox& R, int32 Ink)
		{
			const float BoxArea = float(R.Area());
			if (BoxArea <= 0.f || Ink < 4 || float(Ink) < 0.25f * BoxArea)
			{
				return;
			}

			int32 BestIndex = INDEX_NONE;
			float BestDist = TNumericLimits<float>::Max();
			for (int32 i = 0; i < Kept.Num(); ++i)
			{
				const FCalliGlyphBox& K = Kept[i];
				const float GapX = FMath::Max3(0.f, float(K.X0 - R.X1), float(R.X0 - K.X1));
				const float GapY = FMath::Max3(0.f, float(K.Y0 - R.Y1), float(R.Y0 - K.Y1));
				const float GapAlong = bVertical ? GapY : GapX;
				const float GapPerp = bVertical ? GapX : GapY;
				if (GapAlong > AdoptMargin || GapPerp > AdoptPerpMargin)
				{
					continue;
				}
				const float Dist = GapAlong + GapPerp;
				if (Dist < BestDist)
				{
					BestDist = Dist;
					BestIndex = i;
				}
			}
			if (BestIndex == INDEX_NONE)
			{
				return;
			}

			FCalliGlyphBox& K = Kept[BestIndex];
			K.X0 = FMath::Min(K.X0, R.X0);
			K.Y0 = FMath::Min(K.Y0, R.Y0);
			K.X1 = FMath::Max(K.X1, R.X1);
			K.Y1 = FMath::Max(K.Y1, R.Y1);
			++AdoptedCount;
		};

		for (const FRejectedGlyph& R : Rejected)
		{
			TryAdopt(R.Box, R.Ink);
		}

		Kept.Sort([](const FCalliGlyphBox& A, const FCalliGlyphBox& B) { return A.Area() > B.Area(); });
		if (Kept.Num() > MaxGlyphs)
		{
			// 被 MaxGlyphs 面积截掉的通常正是小点这类小块；同样并进邻近字块，不能直接扔
			TArray<FCalliGlyphBox> Overflow;
			Overflow.Append(Kept.GetData() + MaxGlyphs, Kept.Num() - MaxGlyphs);
			Kept.SetNum(MaxGlyphs);

			for (const FCalliGlyphBox& R : Overflow)
			{
				int32 Ink = 0;
				for (int32 Y = R.Y0; Y < R.Y1; ++Y)
				{
					for (int32 X = R.X0; X < R.X1; ++X)
					{
						Ink += Mask[Y * W + X];
					}
				}
				TryAdopt(R, Ink);
			}
		}

		if (AdoptedCount > 0)
		{
			UE_LOG(LogTemp, Log, TEXT("[Calli3D] 小笔画救回：%d 个小块并入邻近字块（不新增字块）"), AdoptedCount);
		}

		// 恢复成阅读顺序：先按行（Y），再按列（X）
		Kept.Sort([](const FCalliGlyphBox& A, const FCalliGlyphBox& B)
		{
			const int32 RowA = FMath::RoundToInt(A.CenterY() / FMath::Max(float(A.Height()), 1.f));
			const int32 RowB = FMath::RoundToInt(B.CenterY() / FMath::Max(float(B.Height()), 1.f));
			if (RowA != RowB)
			{
				return RowA < RowB;
			}
			return A.CenterX() < B.CenterX();
		});

		Boxes = MoveTemp(Kept);
	}

	/**
	 * 字块去重（保守，按「独有墨量」判定）：
	 * 按面积从大到小依次保留；某块里「还没被已保留框覆盖到的墨量」低于
	 * MinNovelRatio × 自身墨量时，判为重复块丢弃 —— 因为它的笔迹已经完整落在更大的框里，
	 * 那个框会照样把这片墨建模出来，所以画面不会缺笔。
	 * 反之，只要块里有足够独有的墨就保留，独立偏旁（哪怕框被大框包住）也不会被误删。
	 *
	 * 复杂度 O(所有框面积之和)，另需一张 W×H 的 uint8 覆盖位图（临时，用完即释放）。
	 */
	void DedupGlyphs(TArray<FCalliGlyphBox>& Boxes, const TArray<uint8>& Mask, int32 W, int32 H, float MinNovelRatio)
	{
		if (Boxes.Num() < 2 || MinNovelRatio <= 0.f)
		{
			return;
		}

		const float Ratio = FMath::Clamp(MinNovelRatio, 0.f, 1.f);

		TArray<int32> Order;
		Order.SetNumUninitialized(Boxes.Num());
		for (int32 i = 0; i < Boxes.Num(); ++i)
		{
			Order[i] = i;
		}
		Order.Sort([&Boxes](int32 A, int32 B)
		{
			const int32 AreaA = Boxes[A].Area();
			const int32 AreaB = Boxes[B].Area();
			if (AreaA != AreaB)
			{
				return AreaA > AreaB;
			}
			return A < B;
		});

		TArray<uint8> Covered;
		Covered.Init(0, W * H);
		TArray<uint8> Keep;
		Keep.Init(0, Boxes.Num());

		for (const int32 Index : Order)
		{
			const FCalliGlyphBox& B = Boxes[Index];
			if (B.X1 <= B.X0 || B.Y1 <= B.Y0)
			{
				continue;
			}

			int32 Ink = 0;
			int32 Novel = 0;
			for (int32 Y = B.Y0; Y < B.Y1; ++Y)
			{
				const int32 Row = Y * W;
				for (int32 X = B.X0; X < B.X1; ++X)
				{
					if (Mask[Row + X])
					{
						++Ink;
						Novel += (Covered[Row + X] == 0) ? 1 : 0;
					}
				}
			}
			if (Ink == 0)
			{
				continue;
			}
			if (float(Novel) < Ratio * float(Ink))
			{
				continue;
			}

			Keep[Index] = 1;
			for (int32 Y = B.Y0; Y < B.Y1; ++Y)
			{
				const int32 Row = Y * W;
				for (int32 X = B.X0; X < B.X1; ++X)
				{
					if (Mask[Row + X])
					{
						Covered[Row + X] = 1;
					}
				}
			}
		}

		// 保持原阅读顺序（GlyphIndex 依赖它）
		TArray<FCalliGlyphBox> Kept;
		Kept.Reserve(Boxes.Num());
		for (int32 i = 0; i < Boxes.Num(); ++i)
		{
			if (Keep[i])
			{
				Kept.Add(Boxes[i]);
			}
		}
		Boxes = MoveTemp(Kept);
	}

	/**
	 * 同一字碎片合并：把「本来是一个字、只是笔画之间没连上」的几个框并回一个框。
	 *
	 * 连通域分字只看墨有没有连上，所以左右结构的字（明 / 好 / 静 …）经常被拆成两个框，
	 * 3D 化后就变成两个组件、两块互相重叠的遮挡面片，没法按「一个字」去交互。
	 *
	 * 判据全部挂在「同一列内字块尺寸的中位数」上，换图不用改数：
	 *   1) 先按列聚类（竖排看 X 区间重叠，横排看 Y 区间重叠）；
	 *   2) 同一列里只有「在字与字排开的方向上明显重叠」的两块才可能并（说明它们并排，不是上下两个字）；
	 *      特别小的碎笔（两个方向都远小于中位字块）允许贴到相邻字块上；
	 *   3) 并排方向的间隙 ≤ GapRatio × 中位字宽；
	 *   4) 并集框不超过 MaxSizeRatio × 中位字宽/字高 —— 这条同时挡住「把上下两个字并成一个」；
	 *   5) 每次挑代价最小的一对并，反复直到没有可并的（贪心）。
	 *
	 * 合并只改 bbox，笔迹照旧从遮罩/密度场里取，所以并完不会凭空多出墨。
	 */
	void MergeGlyphFragments(
		TArray<FCalliGlyphBox>& Boxes,
		bool bVertical,
		float GapRatio,
		float MaxSizeRatio)
	{
		const int32 N = Boxes.Num();
		if (N < 2)
		{
			return;
		}

		const float GapK = FMath::Max(GapRatio, 0.f);
		const float SizeK = FMath::Max(MaxSizeRatio, 1.f);

		// 竖排：字与字沿 Y 排开，并排方向是 X；横排反过来
		auto PerpLo = [bVertical](const FCalliGlyphBox& B) { return bVertical ? B.X0 : B.Y0; };
		auto PerpHi = [bVertical](const FCalliGlyphBox& B) { return bVertical ? B.X1 : B.Y1; };
		auto AlongLo = [bVertical](const FCalliGlyphBox& B) { return bVertical ? B.Y0 : B.X0; };
		auto AlongHi = [bVertical](const FCalliGlyphBox& B) { return bVertical ? B.Y1 : B.X1; };
		auto PerpSize = [&PerpLo, &PerpHi](const FCalliGlyphBox& B) { return PerpHi(B) - PerpLo(B); };
		auto AlongSize = [&AlongLo, &AlongHi](const FCalliGlyphBox& B) { return AlongHi(B) - AlongLo(B); };

		// 1) 聚列（并查集）
		TArray<int32> Parent;
		Parent.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Parent[i] = i;
		}
		auto FindRoot = [&Parent](int32 i)
		{
			while (Parent[i] != i)
			{
				Parent[i] = Parent[Parent[i]];
				i = Parent[i];
			}
			return i;
		};
		auto UnionRoot = [&Parent, &FindRoot](int32 A, int32 B)
		{
			const int32 RA = FindRoot(A);
			const int32 RB = FindRoot(B);
			if (RA != RB)
			{
				Parent[FMath::Max(RA, RB)] = FMath::Min(RA, RB);
			}
		};
		for (int32 i = 0; i < N; ++i)
		{
			for (int32 j = i + 1; j < N; ++j)
			{
				const int32 Overlap = FMath::Min(PerpHi(Boxes[i]), PerpHi(Boxes[j]))
					- FMath::Max(PerpLo(Boxes[i]), PerpLo(Boxes[j]));
				if (Overlap > 0)
				{
					UnionRoot(i, j);
				}
			}
		}

		// 2) 每列的中位/最大字块尺寸（中位数和 0.8×最大值取大：整列都被拆开时也不至于把参考尺度压小）
		TArray<int32> ClusterOf;
		ClusterOf.SetNumUninitialized(N);
		TMap<int32, TArray<int32>> ClusterMembers;
		for (int32 i = 0; i < N; ++i)
		{
			ClusterOf[i] = FindRoot(i);
			ClusterMembers.FindOrAdd(ClusterOf[i]).Add(i);
		}

		TMap<int32, float> RefPerpOf;
		TMap<int32, float> RefAlongOf;
		for (const auto& Pair : ClusterMembers)
		{
			TArray<int32> Perps;
			TArray<int32> Alongs;
			int32 MaxPerp = 1;
			int32 MaxAlong = 1;
			for (const int32 i : Pair.Value)
			{
				const int32 P = PerpSize(Boxes[i]);
				const int32 L = AlongSize(Boxes[i]);
				Perps.Add(P);
				Alongs.Add(L);
				MaxPerp = FMath::Max(MaxPerp, P);
				MaxAlong = FMath::Max(MaxAlong, L);
			}
			RefPerpOf.Add(Pair.Key, FMath::Max(MedianInt(Perps), 0.8f * float(MaxPerp)));
			RefAlongOf.Add(Pair.Key, FMath::Max(MedianInt(Alongs), 0.8f * float(MaxAlong)));
		}

		// 3) 贪心合并：每轮找代价最小且满足全部约束的一对
		TArray<uint8> Alive;
		Alive.Init(1, N);

		auto CanMerge = [&](int32 i, int32 j, float& OutCost) -> bool
		{
			if (!Alive[i] || !Alive[j] || ClusterOf[i] != ClusterOf[j])
			{
				return false;
			}
			const FCalliGlyphBox& A = Boxes[i];
			const FCalliGlyphBox& B = Boxes[j];
			const float RefPerp = FMath::Max(RefPerpOf[ClusterOf[i]], 1.f);
			const float RefAlong = FMath::Max(RefAlongOf[ClusterOf[i]], 1.f);

			// 并排方向的间隙
			const int32 PerpGap = FMath::Max(0,
				FMath::Max(PerpLo(A), PerpLo(B)) - FMath::Min(PerpHi(A), PerpHi(B)));
			if (float(PerpGap) > GapK * RefPerp)
			{
				return false;
			}

			// 排开方向：正常块必须明显重叠（说明是并排的两半）；碎笔允许贴上去
			const int32 AlongGap = FMath::Max(0,
				FMath::Max(AlongLo(A), AlongLo(B)) - FMath::Min(AlongHi(A), AlongHi(B)));
			const int32 AlongOverlap = FMath::Min(AlongHi(A), AlongHi(B)) - FMath::Max(AlongLo(A), AlongLo(B));
			const FCalliGlyphBox& Small = (A.Area() <= B.Area()) ? A : B;
			const bool bSmallBoth = float(PerpSize(Small)) < 0.6f * RefPerp
				&& float(AlongSize(Small)) < 0.6f * RefAlong;
			if (bSmallBoth)
			{
				if (float(AlongGap) > 0.35f * RefAlong)
				{
					return false;
				}
			}
			else
			{
				// 非碎笔需要在「排开方向」有重叠，确认是并排的两半而不是上下两个字。
				// 0.5 太严：左右结构（如「他」左低右高）垂直重叠常不到一半；0.35 更宽松。
				const float NeedOverlap = 0.35f * float(FMath::Min(AlongSize(A), AlongSize(B)));
				if (float(AlongOverlap) < NeedOverlap)
				{
					return false;
				}
			}

			// 并集尺寸上限：挡住「上下两个字并成一个」
			const int32 UnionPerp = FMath::Max(PerpHi(A), PerpHi(B)) - FMath::Min(PerpLo(A), PerpLo(B));
			const int32 UnionAlong = FMath::Max(AlongHi(A), AlongHi(B)) - FMath::Min(AlongLo(A), AlongLo(B));
			if (float(UnionPerp) > SizeK * RefPerp || float(UnionAlong) > SizeK * RefAlong)
			{
				return false;
			}

			OutCost = float(PerpGap) / RefPerp + float(AlongGap) / RefAlong;
			return true;
		};

		FCalliGlyphBox UnionBox;
		while (true)
		{
			int32 BestI = INDEX_NONE;
			int32 BestJ = INDEX_NONE;
			float BestCost = TNumericLimits<float>::Max();
			for (int32 i = 0; i < N; ++i)
			{
				for (int32 j = i + 1; j < N; ++j)
				{
					float Cost = 0.f;
					if (CanMerge(i, j, Cost) && Cost < BestCost)
					{
						BestCost = Cost;
						BestI = i;
						BestJ = j;
					}
				}
			}
			if (BestI == INDEX_NONE)
			{
				break;
			}

			UnionBox.X0 = FMath::Min(Boxes[BestI].X0, Boxes[BestJ].X0);
			UnionBox.Y0 = FMath::Min(Boxes[BestI].Y0, Boxes[BestJ].Y0);
			UnionBox.X1 = FMath::Max(Boxes[BestI].X1, Boxes[BestJ].X1);
			UnionBox.Y1 = FMath::Max(Boxes[BestI].Y1, Boxes[BestJ].Y1);
			Boxes[BestI] = UnionBox;
			Alive[BestJ] = 0;
		}

		// 4) 按原顺序压紧（GlyphIndex 依赖阅读顺序）
		TArray<FCalliGlyphBox> Kept;
		Kept.Reserve(N);
		for (int32 i = 0; i < N; ++i)
		{
			if (Alive[i])
			{
				Kept.Add(Boxes[i]);
			}
		}
		Boxes = MoveTemp(Kept);
	}

	// ------------------------------------------------------------------ 字数约束切字

	/** 一条「列带」= 并排方向上的一段连续墨迹（记真实墨迹范围，不含任何字块外接框） */
	struct FColumnBand
	{
		int32 P0 = 0;
		int32 P1 = 0;
		int32 Width() const { return P1 - P0; }
		int32 Center() const { return (P0 + P1) / 2; }
	};

	/**
	 * 沿「并排轴」统计墨量投影，用相对阈值切出列带。
	 *
	 * 为什么不再用字块 bbox 的重叠判据：bbox 会被「小笔画救回」「宽笔画」撑宽，
	 * 一个跨到隔壁列的字块就能把两列并成一列（11.png 就是这么从 8 列变成 7 列的）；
	 * 而墨量投影只看真实墨迹，两列之间只要有一条空白就一定能分开。
	 *
	 * 阈值全是「相对本图峰值」的比例，不写死像素数，所以对硬笔/毛笔/拓片都成立。
	 */
	void DetectColumnBands(
		const TArray<uint8>& Mask, int32 W, int32 H, bool bVertical,
		const TArray<FCalliGlyphBox>& Boxes,
		float GutterRatio, float DropBandRatio, float NoiseFloorRatio,
		TArray<float>& OutProfile, TArray<FColumnBand>& OutBands)
	{
		OutProfile.Reset();
		OutBands.Reset();

		const int64 Total = int64(W) * int64(H);
		if (Boxes.Num() == 0 || int64(Mask.Num()) != Total || W <= 0 || H <= 0)
		{
			return;
		}

		const int32 PerpLimit = bVertical ? W : H;
		const int32 AlongLimit = bVertical ? H : W;

		// 只统计字块覆盖的阅读轴范围：纸张上下留白、印章边框不参与，免得把噪声抬高
		int32 AlongLo = AlongLimit;
		int32 AlongHi = 0;
		for (const FCalliGlyphBox& B : Boxes)
		{
			AlongLo = FMath::Min(AlongLo, bVertical ? B.Y0 : B.X0);
			AlongHi = FMath::Max(AlongHi, bVertical ? B.Y1 : B.X1);
		}
		AlongLo = FMath::Clamp(AlongLo, 0, AlongLimit);
		AlongHi = FMath::Clamp(AlongHi, 0, AlongLimit);
		if (AlongHi - AlongLo < 2)
		{
			return;
		}

		// 1) 墨量投影
		OutProfile.Init(0.f, PerpLimit);
		for (int32 P = 0; P < PerpLimit; ++P)
		{
			int32 Sum = 0;
			if (bVertical)
			{
				for (int32 Y = AlongLo; Y < AlongHi; ++Y)
				{
					Sum += Mask[int64(Y) * int64(W) + P] ? 1 : 0;
				}
			}
			else
			{
				const uint8* Row = Mask.GetData() + int64(P) * int64(W);
				for (int32 X = AlongLo; X < AlongHi; ++X)
				{
					Sum += Row[X] ? 1 : 0;
				}
			}
			OutProfile[P] = float(Sum);
		}

		float Peak = 0.f;
		for (const float V : OutProfile)
		{
			Peak = FMath::Max(Peak, V);
		}
		if (Peak < 2.f)
		{
			return;
		}
		const float Floor = FMath::Max(2.f, NoiseFloorRatio * Peak);

		// 2) 连续墨迹段
		TArray<FColumnBand> Raw;
		for (int32 P = 0; P < PerpLimit;)
		{
			if (OutProfile[P] <= Floor)
			{
				++P;
				continue;
			}
			FColumnBand Band;
			Band.P0 = P;
			while (P < PerpLimit && OutProfile[P] > Floor)
			{
				++P;
			}
			Band.P1 = P;
			Raw.Add(Band);
		}
		if (Raw.Num() == 0)
		{
			return;
		}

		// 3) 段内空隙并回去：一列内部的笔画间隙远小于列间距，按「0.1 × 中位带宽」合并
		TArray<int32> RawWide;
		for (const FColumnBand& B : Raw)
		{
			if (B.Width() >= 8)
			{
				RawWide.Add(B.Width());
			}
		}
		const float MedianRaw = RawWide.Num() > 0 ? MedianInt(RawWide) : float(Raw[0].Width());
		const int32 MergeGap = FMath::Max(3, FMath::RoundToInt(FMath::Max(0.02f, GutterRatio) * MedianRaw));

		TArray<FColumnBand> Merged;
		for (const FColumnBand& B : Raw)
		{
			if (Merged.Num() > 0 && B.P0 - Merged.Last().P1 <= MergeGap)
			{
				Merged.Last().P1 = B.P1;
			}
			else
			{
				Merged.Add(B);
			}
		}

		// 4) 丢掉明显过窄的碎带（纸边、印章边、扫描噪点）
		TArray<int32> MergedW;
		for (const FColumnBand& B : Merged)
		{
			MergedW.Add(B.Width());
		}
		const float MedianMerged = MergedW.Num() > 0 ? MedianInt(MergedW) : 1.f;
		const int32 MinBand = FMath::Max(4, FMath::RoundToInt(FMath::Max(0.02f, DropBandRatio) * MedianMerged));

		OutBands.Reserve(Merged.Num());
		for (const FColumnBand& B : Merged)
		{
			if (B.Width() >= MinBand)
			{
				OutBands.Add(B);
			}
		}
	}

	/**
	 * 列带数与期望不符时的对账：少了就在最宽列带的墨量谷底处二分，多了就合并间隙最小的一对列带。
	 * 切点必须明显比该带自身的平均墨量薄，否则这一带本来就是正常的一列，不硬切。
	 */
	bool ReconcileColumnBands(
		const TArray<float>& Profile, TArray<FColumnBand>& Bands, int32 Target, float ValleyRatio)
	{
		if (Target <= 0)
		{
			return false;
		}

		for (int32 Guard = 0; Guard < 32 && Bands.Num() != Target; ++Guard)
		{
			if (Bands.Num() > Target)
			{
				// 优先丢掉「明显偏窄」的带（多数是标题/署名/印章这类附属列，不是正文的一列）。
				// 丢窄带只改列数，不把它的墨迹并进相邻带 —— 否则正文列的切字范围会被撑宽。
				TArray<int32> Widths;
				Widths.Reserve(Bands.Num());
				for (const FColumnBand& Band : Bands)
				{
					Widths.Add(Band.Width());
				}
				const float MedianW = FMath::Max(1.f, MedianInt(Widths));
				int32 NarrowI = INDEX_NONE;
				for (int32 i = 0; i < Bands.Num(); ++i)
				{
					if (float(Bands[i].Width()) < 0.6f * MedianW
						&& (NarrowI == INDEX_NONE || Bands[i].Width() < Bands[NarrowI].Width()))
					{
						NarrowI = i;
					}
				}
				if (NarrowI != INDEX_NONE)
				{
					Bands.RemoveAt(NarrowI);
					continue;
				}

				// 没有窄带：合并间隙最小的相邻两列
				int32 BestI = INDEX_NONE;
				int32 BestGap = TNumericLimits<int32>::Max();
				for (int32 i = 0; i + 1 < Bands.Num(); ++i)
				{
					const int32 Gap = Bands[i + 1].P0 - Bands[i].P1;
					if (Gap < BestGap)
					{
						BestGap = Gap;
						BestI = i;
					}
				}
				if (BestI == INDEX_NONE)
				{
					return false;
				}
				Bands[BestI].P1 = Bands[BestI + 1].P1;
				Bands.RemoveAt(BestI + 1);
				continue;
			}

			// 从最宽的带开始试切
			TArray<int32> Order;
			Order.SetNumUninitialized(Bands.Num());
			for (int32 i = 0; i < Bands.Num(); ++i)
			{
				Order[i] = i;
			}
			Order.Sort([&Bands](const int32 A, const int32 B) { return Bands[A].Width() > Bands[B].Width(); });

			bool bSplit = false;
			for (const int32 Index : Order)
			{
				const FColumnBand Band = Bands[Index];
				const int32 Half = FMath::RoundToInt(0.25f * float(Band.Width()));
				const int32 Lo = Band.P0 + Half;
				const int32 Hi = Band.P1 - Half;
				if (Hi - Lo < 2)
				{
					continue;
				}

				float Sum = 0.f;
				int32 Count = 0;
				int32 Cut = INDEX_NONE;
				float CutVal = TNumericLimits<float>::Max();
				for (int32 P = Lo; P <= Hi; ++P)
				{
					const float V = Profile.IsValidIndex(P) ? Profile[P] : 0.f;
					Sum += V;
					++Count;
					if (V < CutVal)
					{
						CutVal = V;
						Cut = P;
					}
				}
				const float Mean = Count > 0 ? Sum / float(Count) : 0.f;
				if (Cut == INDEX_NONE || Mean <= 0.f || CutVal > ValleyRatio * Mean)
				{
					continue;
				}

				FColumnBand Right = Band;
				Right.P0 = Cut;
				Bands[Index].P1 = Cut;
				Bands.Insert(Right, Index + 1);
				bSplit = true;
				break;
			}

			if (!bSplit)
			{
				return false;
			}
		}

		return Bands.Num() == Target;
	}

	/**
	 * 把一列（给定的并排/排开区间）强制切成 PerColumn 个字块。
	 *
	 * 做法：沿阅读轴统计每一行的墨量（列内像素数）→ ±2 行平滑（免得刀口落在笔画中间的细腰上）
	 * → 在「均匀分位附近」的窗口里挑墨最薄的一行下刀 → 每段再按实际墨迹收紧边界。
	 * 全程不要求字与字之间有空白，所以连笔的草书也能切。
	 */
	bool SplitColumnByKnownCount(
		const TArray<uint8>& Mask, int32 W, int32 H, bool bVertical,
		int32 PerpBegin, int32 PerpEnd, int32 AlongBegin, int32 AlongEnd,
		int32 PerColumn, TArray<FCalliGlyphBox>& OutBoxes)
	{
		OutBoxes.Reset();

		const int32 AlongLimit = bVertical ? H : W;
		const int32 PerpLimit = bVertical ? W : H;
		AlongBegin = FMath::Clamp(AlongBegin, 0, AlongLimit);
		AlongEnd = FMath::Clamp(AlongEnd, 0, AlongLimit);
		PerpBegin = FMath::Clamp(PerpBegin, 0, PerpLimit);
		PerpEnd = FMath::Clamp(PerpEnd, 0, PerpLimit);

		const int32 AlongLen = AlongEnd - AlongBegin;
		if (PerColumn <= 0 || AlongLen < PerColumn * 2 || PerpEnd - PerpBegin < 2)
		{
			return false;
		}

		// 1) 每行的墨量
		TArray<int32> Ink;
		Ink.SetNumUninitialized(AlongLen);
		for (int32 t = 0; t < AlongLen; ++t)
		{
			const int32 At = AlongBegin + t;
			int32 Sum = 0;
			if (bVertical)
			{
				const uint8* Row = Mask.GetData() + int64(At) * W;
				for (int32 P = PerpBegin; P < PerpEnd; ++P)
				{
					Sum += Row[P] ? 1 : 0;
				}
			}
			else
			{
				for (int32 P = PerpBegin; P < PerpEnd; ++P)
				{
					Sum += Mask[int64(P) * W + At] ? 1 : 0;
				}
			}
			Ink[t] = Sum;
		}

		// 2) ±2 行平滑
		TArray<float> Smooth;
		Smooth.SetNumUninitialized(AlongLen);
		for (int32 t = 0; t < AlongLen; ++t)
		{
			float Sum = 0.f;
			for (int32 D = -2; D <= 2; ++D)
			{
				Sum += float(Ink[FMath::Clamp(t + D, 0, AlongLen - 1)]);
			}
			Smooth[t] = Sum / 5.f;
		}

		// 3) 收紧到真实墨迹范围
		int32 InkFirst = INDEX_NONE;
		int32 InkLast = INDEX_NONE;
		for (int32 t = 0; t < AlongLen; ++t)
		{
			if (Ink[t] > 0)
			{
				if (InkFirst == INDEX_NONE)
				{
					InkFirst = t;
				}
				InkLast = t;
			}
		}
		if (InkFirst == INDEX_NONE)
		{
			return false;
		}
		const int32 Span = InkLast - InkFirst + 1;
		const float Avg = float(Span) / float(PerColumn);
		if (Avg < 2.f)
		{
			return false;
		}

		// 4) 下刀：第 k 刀的窗口 = 均匀分位 ± 0.55 个字高，取窗口内墨最薄、且离理想位置最近的行
		TArray<int32> Cuts;
		Cuts.Reserve(PerColumn - 1);
		int32 PrevCut = 0;
		for (int32 k = 1; k <= PerColumn - 1; ++k)
		{
			const float Target = float(k) * Avg;
			int32 Best = FMath::Clamp(FMath::RoundToInt(Target), PrevCut + 1, Span - 1);
			float BestInk = TNumericLimits<float>::Max();
			float BestDist = TNumericLimits<float>::Max();

			const int32 Lo = FMath::Max(PrevCut + 1, FMath::RoundToInt(Target - 0.55f * Avg));
			const int32 Hi = FMath::Min(Span - 1, FMath::RoundToInt(Target + 0.55f * Avg));
			for (int32 C = Lo; C <= Hi; ++C)
			{
				const float V = Smooth[InkFirst + C];
				const float Dist = FMath::Abs(float(C) - Target);
				if (V < BestInk - 0.5f || (FMath::Abs(V - BestInk) <= 0.5f && Dist < BestDist))
				{
					BestInk = V;
					BestDist = Dist;
					Best = C;
				}
			}
			Cuts.Add(Best);
			PrevCut = Best;
		}

		// 5) 按切点取段，段内收紧到实际墨迹
		TArray<int32> Bounds;
		Bounds.Reserve(PerColumn + 1);
		Bounds.Add(0);
		for (const int32 C : Cuts)
		{
			Bounds.Add(C);
		}
		Bounds.Add(Span);

		OutBoxes.Reserve(PerColumn);
		for (int32 Seg = 0; Seg < PerColumn; ++Seg)
		{
			int32 T0 = Bounds[Seg];
			int32 T1 = Bounds[Seg + 1];   // [T0, T1)
			if (T1 - T0 < 1)
			{
				continue;
			}

			// 段两端空行收掉（最多收 30%，避免把字压在段边上）
			const int32 MaxTrim = FMath::Max(1, int32(0.3f * float(T1 - T0)));
			int32 TrimLo = 0;
			while (TrimLo < MaxTrim && T0 + TrimLo < T1 && Ink[InkFirst + T0 + TrimLo] == 0)
			{
				++TrimLo;
			}
			int32 TrimHi = 0;
			while (TrimHi < MaxTrim && T1 - 1 - TrimHi >= T0 && Ink[InkFirst + T1 - 1 - TrimHi] == 0)
			{
				++TrimHi;
			}
			T0 += TrimLo;
			T1 -= TrimHi;

			// 段内墨迹在并排方向上的范围
			int32 P0 = PerpEnd;
			int32 P1 = PerpBegin;
			if (bVertical)
			{
				for (int32 Y = AlongBegin + InkFirst + T0; Y < AlongBegin + InkFirst + T1; ++Y)
				{
					const uint8* Row = Mask.GetData() + int64(Y) * W;
					for (int32 P = PerpBegin; P < PerpEnd; ++P)
					{
						if (Row[P])
						{
							P0 = FMath::Min(P0, P);
							P1 = FMath::Max(P1, P);
						}
					}
				}
			}
			else
			{
				for (int32 X = AlongBegin + InkFirst + T0; X < AlongBegin + InkFirst + T1; ++X)
				{
					for (int32 P = PerpBegin; P < PerpEnd; ++P)
					{
						if (Mask[int64(P) * W + X])
						{
							P0 = FMath::Min(P0, P);
							P1 = FMath::Max(P1, P);
						}
					}
				}
			}
			if (P0 > P1)
			{
				P0 = PerpBegin;
				P1 = PerpEnd - 1;
			}

			FCalliGlyphBox Box;
			if (bVertical)
			{
				Box.X0 = P0;
				Box.X1 = P1 + 1;
				Box.Y0 = AlongBegin + InkFirst + T0;
				Box.Y1 = AlongBegin + InkFirst + T1;
			}
			else
			{
				Box.Y0 = P0;
				Box.Y1 = P1 + 1;
				Box.X0 = AlongBegin + InkFirst + T0;
				Box.X1 = AlongBegin + InkFirst + T1;
			}
			OutBoxes.Add(Box);
		}

		return OutBoxes.Num() == PerColumn;
	}

	/**
	 * 非正文列（最右标题/作者列、最左署名列）按「沿阅读轴的行墨量谷底」自动切字。
	 *
	 * 这两列没有资产里填的字数可用，只能靠墨量：把列带内沿阅读轴的行墨量切成若干「有墨段」，
	 * 段与段之间的空白就是谷底，每段算一个字。
	 * 这样跨列的宽 bbox（淡墨/连笔把两列粘在一起，或两个字被同一连通域粘住）不会再整块端进来，
	 * 每段还会在并排方向上收紧到本列带内的真实墨迹范围。
	 */
	bool SplitColumnByValleys(
		const TArray<uint8>& Mask, int32 W, int32 H, bool bVertical,
		int32 PerpBegin, int32 PerpEnd, TArray<FCalliGlyphBox>& OutBoxes)
	{
		OutBoxes.Reset();

		const int32 AlongLimit = bVertical ? H : W;
		const int32 PerpLimit = bVertical ? W : H;
		PerpBegin = FMath::Clamp(PerpBegin, 0, PerpLimit);
		PerpEnd = FMath::Clamp(PerpEnd, 0, PerpLimit);
		if (PerpEnd - PerpBegin < 2)
		{
			return false;
		}

		// 1) 沿阅读轴的行墨量
		TArray<int32> Ink;
		Ink.SetNumUninitialized(AlongLimit);
		for (int32 At = 0; At < AlongLimit; ++At)
		{
			int32 Sum = 0;
			if (bVertical)
			{
				const uint8* Row = Mask.GetData() + int64(At) * W;
				for (int32 P = PerpBegin; P < PerpEnd; ++P)
				{
					Sum += Row[P] ? 1 : 0;
				}
			}
			else
			{
				for (int32 P = PerpBegin; P < PerpEnd; ++P)
				{
					Sum += Mask[int64(P) * W + At] ? 1 : 0;
				}
			}
			Ink[At] = Sum;
		}

		// 2) ±2 行平滑，阈值取相对峰值的比例（小字列的墨量本来就只有正文的几分之一）
		TArray<float> Smooth;
		Smooth.SetNumUninitialized(AlongLimit);
		float Peak = 0.f;
		for (int32 At = 0; At < AlongLimit; ++At)
		{
			float Sum = 0.f;
			for (int32 D = -2; D <= 2; ++D)
			{
				Sum += float(Ink[FMath::Clamp(At + D, 0, AlongLimit - 1)]);
			}
			Smooth[At] = Sum / 5.f;
			Peak = FMath::Max(Peak, Smooth[At]);
		}
		if (Peak < 1.f)
		{
			return false;
		}
		const float Thresh = FMath::Max(1.f, 0.12f * Peak);

		// 3) 找出所有「有墨段」[Start, End)
		TArray<FIntPoint> Runs;
		int32 At = 0;
		while (At < AlongLimit)
		{
			while (At < AlongLimit && Smooth[At] <= Thresh)
			{
				++At;
			}
			const int32 Start = At;
			while (At < AlongLimit && Smooth[At] > Thresh)
			{
				++At;
			}
			if (At > Start)
			{
				Runs.Add(FIntPoint(Start, At));
			}
		}
		if (Runs.Num() == 0)
		{
			return false;
		}

		// 4) 太窄的间隙是「同一个字内部的笔画空隙」，并掉：间隙 < 0.35 × 中位字高 就合并
		TArray<int32> Heights;
		Heights.Reserve(Runs.Num());
		for (const FIntPoint& Run : Runs)
		{
			Heights.Add(Run.Y - Run.X);
		}
		const float MedianH = FMath::Max(1.f, MedianInt(Heights));
		const int32 MergeGap = FMath::Max(1, int32(0.35f * MedianH));

		TArray<FIntPoint> Merged;
		for (const FIntPoint& Run : Runs)
		{
			if (Merged.Num() > 0 && Run.X - Merged.Last().Y < MergeGap)
			{
				Merged.Last().Y = Run.Y;
			}
			else
			{
				Merged.Add(Run);
			}
		}

		// 5) 每段 = 一个字：沿阅读轴用段的范围，并排方向收紧到本列带内的真实墨迹
		OutBoxes.Reserve(Merged.Num());
		for (const FIntPoint& Run : Merged)
		{
			int32 P0 = PerpEnd;
			int32 P1 = PerpBegin;
			for (int32 Index = Run.X; Index < Run.Y; ++Index)
			{
				if (bVertical)
				{
					const uint8* Row = Mask.GetData() + int64(Index) * W;
					for (int32 P = PerpBegin; P < PerpEnd; ++P)
					{
						if (Row[P])
						{
							P0 = FMath::Min(P0, P);
							P1 = FMath::Max(P1, P);
						}
					}
				}
				else
				{
					for (int32 P = PerpBegin; P < PerpEnd; ++P)
					{
						if (Mask[int64(P) * W + Index])
						{
							P0 = FMath::Min(P0, P);
							P1 = FMath::Max(P1, P);
						}
					}
				}
			}
			if (P0 > P1)
			{
				continue;
			}

			FCalliGlyphBox Box;
			if (bVertical)
			{
				Box.X0 = P0;
				Box.X1 = P1 + 1;
				Box.Y0 = Run.X;
				Box.Y1 = Run.Y;
			}
			else
			{
				Box.Y0 = P0;
				Box.Y1 = P1 + 1;
				Box.X0 = Run.X;
				Box.X1 = Run.Y;
			}
			OutBoxes.Add(Box);
		}

		return OutBoxes.Num() > 0;
	}

	/**
	 * 纯几何路径的列归属：用同一套墨量投影列带给每个字块标列号。
	 * 目的只有一个 —— 把「哪些字块属于同一列」在提取阶段定死，
	 * Actor 建列时不再按 bbox 重叠重聚（重聚会被宽 bbox 骗，把相邻两列并成一列）。
	 */
	TArray<int32> AssignColumnsByBands(
		const TArray<FCalliGlyphBox>& Boxes, const TArray<uint8>& Mask, int32 W, int32 H, bool bVertical)
	{
		TArray<int32> ColumnOf;
		if (Boxes.Num() == 0)
		{
			return ColumnOf;
		}

		TArray<float> Profile;
		TArray<FColumnBand> Bands;
		// DropBandRatio 取 0.10（比字数约束路径宽松）：标题/署名这类窄列也要留下，
		// 否则它们的字块会被算进隔壁正文列
		DetectColumnBands(Mask, W, H, bVertical, Boxes, 0.10f, 0.10f, 0.06f, Profile, Bands);
		if (Bands.Num() == 0)
		{
			return ColumnOf;
		}

		ColumnOf.Init(0, Boxes.Num());
		for (int32 i = 0; i < Boxes.Num(); ++i)
		{
			const int32 PerpCenter = bVertical ? Boxes[i].CenterX() : Boxes[i].CenterY();
			int32 Best = 0;
			int32 BestDist = TNumericLimits<int32>::Max();
			for (int32 Band = 0; Band < Bands.Num(); ++Band)
			{
				const int32 Dist = FMath::Abs(PerpCenter - Bands[Band].Center());
				if (Dist < BestDist)
				{
					BestDist = Dist;
					Best = Band;
				}
			}
			ColumnOf[i] = Best;
		}
		return ColumnOf;
	}

	/**
	 * 用「正文列数 + 每列字数」（来自数据资产）重排字块：
	 * 正文列强制按字数切，标题列/署名列保持几何结果。
	 *
	 * 列数不再由字块 bbox 的重叠关系决定（那个会被宽 bbox 骗），而是沿并排轴做墨量投影，
	 * 再用资产里的数字对账：数量不符就二分最宽的带 / 合并间隙最小的一对带。
	 * 这样只要填的列数对，就一定能分对列。
	 *
	 * 期望总列数 = 正文列数，或正文列数 + 2（最右标题列 + 最左署名列）。
	 */
	bool ApplyKnownCountLayout(
		TArray<FCalliGlyphBox>& Boxes, const TArray<uint8>& Mask, int32 W, int32 H,
		bool bVertical, int32 BodyColumnCount, int32 PerColumn,
		TArray<int32>& OutColumnOf)
	{
		OutColumnOf.Reset();

		if (BodyColumnCount <= 0 || PerColumn <= 0 || Boxes.Num() == 0)
		{
			return false;
		}

		const int32 PerpLimit = bVertical ? W : H;
		const int32 AlongLimit = bVertical ? H : W;

		// ---- 1) 列检测：沿并排轴的墨量投影（阈值都是相对本图峰值，不写死像素数）
		TArray<float> Profile;
		TArray<FColumnBand> Bands;
		DetectColumnBands(Mask, W, H, bVertical, Boxes,
			0.10f,  // GutterRatio：间隙 ≤ 0.10 × 中位带宽 视为「同一列内部的笔画空隙」
			0.20f,  // DropBandRatio：窄于 0.20 × 中位带宽 的碎带丢掉（纸边/印章/噪点）
			0.06f,  // NoiseFloorRatio：低于 0.06 × 峰值 的投影按空白处理
			Profile, Bands);

		if (Bands.Num() == 0)
		{
			UE_LOG(LogTemp, Warning, TEXT("[Calli3D] 字数约束未生效：墨量投影没找到任何列"));
			return false;
		}
		const int32 Detected = Bands.Num();

		// ---- 2) 与资产里填的正文列数对账：先确定期望的总列数
		int32 Target = BodyColumnCount;
		if (Detected == BodyColumnCount + 2)
		{
			Target = BodyColumnCount + 2;
		}
		else if (Detected != BodyColumnCount)
		{
			// 首尾两带都明显比中位带宽窄 → 那是小字标题列/署名列，期望总列数 = 正文 + 2；
			// 否则按「就等于正文列数」处理。最后再用「数量更接近哪个」兜一次底。
			TArray<int32> Widths;
			Widths.Reserve(Bands.Num());
			for (const FColumnBand& Band : Bands)
			{
				Widths.Add(Band.Width());
			}
			const float MedianW = FMath::Max(1.f, MedianInt(Widths));
			const bool bNarrowEnds =
				float(Bands[0].Width()) < 0.75f * MedianW &&
				float(Bands.Last().Width()) < 0.75f * MedianW;
			Target = bNarrowEnds ? BodyColumnCount + 2 : BodyColumnCount;

			const int32 DistBody = FMath::Abs(Detected - BodyColumnCount);
			const int32 DistBoth = FMath::Abs(Detected - (BodyColumnCount + 2));
			if (DistBody != DistBoth)
			{
				Target = (DistBody < DistBoth) ? BodyColumnCount : (BodyColumnCount + 2);
			}
		}

		// ---- 3) 数量对不上就修：少了在宽带的墨量谷底二分，多了合并间隙最小的一对
		if (Detected != Target)
		{
			const int32 Before = Bands.Num();
			const bool bFixed = ReconcileColumnBands(Profile, Bands, Target, 0.45f);
			UE_LOG(LogTemp, Log,
				TEXT("[Calli3D] 列带对账：墨量投影聚出 %d 列 → 修正为 %d 列（目标 %d 列，%s）"),
				Before, Bands.Num(), Target, bFixed ? TEXT("已对齐") : TEXT("修不动"));
		}

		if (Bands.Num() != BodyColumnCount && Bands.Num() != BodyColumnCount + 2)
		{
			UE_LOG(LogTemp, Warning,
				TEXT("[Calli3D] 字数约束未生效：墨量投影聚出 %d 列，资产里正文列数=%d（应为 %d 或 %d）"),
				Bands.Num(), BodyColumnCount, BodyColumnCount, BodyColumnCount + 2);
			return false;
		}

		// ---- 4) 按阅读顺序排：竖排右→左（X 从大到小），横排上→下（Y 从小到大）
		TArray<int32> Order;
		Order.SetNumUninitialized(Bands.Num());
		for (int32 i = 0; i < Bands.Num(); ++i)
		{
			Order[i] = i;
		}
		Order.Sort([&Bands, bVertical](const int32 A, const int32 B)
		{
			return bVertical ? (Bands[A].Center() > Bands[B].Center())
			                 : (Bands[A].Center() < Bands[B].Center());
		});

		const int32 TotalColumns = Bands.Num();
		int32 FirstBody = 0;
		int32 LastBody = TotalColumns - 1;
		if (TotalColumns == BodyColumnCount + 2)
		{
			// 惯例：最右列 = 标题/作者，最左列 = 署名，中间都是正文
			FirstBody = 1;
			LastBody = TotalColumns - 2;
		}

		// ---- 5) 字块按「并排方向的中心」归列：宽框即使越界到隔壁列，中心仍在它自己那一列
		TArray<TArray<int32>> ColumnMembers;
		ColumnMembers.SetNum(TotalColumns);
		for (int32 Index = 0; Index < Boxes.Num(); ++Index)
		{
			const FCalliGlyphBox& B = Boxes[Index];
			const int32 PerpCenter = bVertical ? B.CenterX() : B.CenterY();
			int32 BestCol = 0;
			int32 BestDist = TNumericLimits<int32>::Max();
			for (int32 Col = 0; Col < TotalColumns; ++Col)
			{
				const int32 Dist = FMath::Abs(PerpCenter - Bands[Order[Col]].Center());
				if (Dist < BestDist)
				{
					BestDist = Dist;
					BestCol = Col;
				}
			}
			ColumnMembers[BestCol].Add(Index);
		}

		TArray<FCalliGlyphBox> Result;
		Result.Reserve(TotalColumns * PerColumn);

		int32 BodySplitColumns = 0;
		for (int32 Col = 0; Col < TotalColumns; ++Col)
		{
			const TArray<int32>& Members = ColumnMembers[Col];
			const FColumnBand& Band = Bands[Order[Col]];
			const bool bBody = (Col >= FirstBody && Col <= LastBody);

			const int32 ColBegin = Result.Num();

			if (bBody)
			{
				// 切字范围直接取「列带的真实墨迹范围」：宽 bbox 越界的部分不会把隔壁列的墨带进来
				const int32 Margin = FMath::Max(2, int32(0.03f * float(FMath::Max(Band.Width(), 1))));
				const int32 P0 = FMath::Max(0, Band.P0 - Margin);
				const int32 P1 = FMath::Min(PerpLimit, Band.P1 + Margin);

				TArray<FCalliGlyphBox> CutBoxes;
				if (!SplitColumnByKnownCount(Mask, W, H, bVertical, P0, P1, 0, AlongLimit, PerColumn, CutBoxes))
				{
					UE_LOG(LogTemp, Warning,
						TEXT("[Calli3D] 字数约束未生效：第 %d 列（正文）切不出 %d 个字块"), Col + 1, PerColumn);
					return false;
				}
				Result.Append(CutBoxes);
				++BodySplitColumns;
			}
			else
			{
				// 非正文列：按墨量谷底自动切字，并且只在本列带内取墨。
				// 以前直接沿用几何 bbox：跨列的宽框（淡墨把两列粘住、两个字被同一连通域粘住）
				// 会整块端进来 —— 标题列的 3D 字块就变成一大块、位置也不对。
				const int32 Margin = FMath::Max(2, int32(0.03f * float(FMath::Max(Band.Width(), 1))));
				const int32 P0 = FMath::Max(0, Band.P0 - Margin);
				const int32 P1 = FMath::Min(PerpLimit, Band.P1 + Margin);

				TArray<FCalliGlyphBox> CutBoxes;
				if (SplitColumnByValleys(Mask, W, H, bVertical, P0, P1, CutBoxes))
				{
					Result.Append(CutBoxes);
				}
				else
				{
					// 兜底：切不出来就沿用几何字块（至少这一列不会整列消失）
					TArray<int32> Sorted = Members;
					Sorted.Sort([&Boxes, bVertical](const int32 A, const int32 B)
					{
						const FCalliGlyphBox& BA = Boxes[A];
						const FCalliGlyphBox& BB = Boxes[B];
						return bVertical ? (BA.Y0 < BB.Y0) : (BA.X0 < BB.X0);
					});
					for (const int32 Index : Sorted)
					{
						Result.Add(Boxes[Index]);
					}
				}
			}

			// 这一列产出的所有字块都记同一个列号（列号 = 本列序号，位置无意义）
			for (int32 Slice = ColBegin; Slice < Result.Num(); ++Slice)
			{
				OutColumnOf.Add(Col);
			}
		}

		Boxes = MoveTemp(Result);
		UE_LOG(LogTemp, Log,
			TEXT("[Calli3D] 字数约束切字：正文 %d 列 × %d 字（墨量投影聚出 %d 列，其中 %d 列按字数强制切）"),
			LastBody - FirstBody + 1, PerColumn, TotalColumns, BodySplitColumns);
		return true;
	}

	// ------------------------------------------------------------------ 极性竞速用的统计

	struct FPipelineStats
	{
		float Ratio = 0.f;
		int32 NRaw = 0;
		int32 N = 0;
		int32 Small = 0;
		int32 Big = 0;
		int32 BigCount = 0;
		float BBoxLong = 0.f;
		float Strength = 0.f;
	};

	float ScorePipeline(const FPipelineStats& S)
	{
		float Score = 0.f;
		if (S.Ratio >= 0.005f && S.Ratio <= 0.25f)
		{
			Score += 3.f;
		}
		else if (S.Ratio > 0.40f || S.Ratio < 0.002f)
		{
			Score -= 5.f;
		}
		Score += FMath::Min(S.BigCount, 80) * 0.06f;
		Score += FMath::Min(S.BBoxLong, 120.f) * 0.04f;
		Score += FMath::Min(S.Strength, 120.f) * 0.03f;
		if (S.N > 1500)
		{
			Score -= 2.f;
		}
		return Score;
	}

	void RunPipeline(
		const FCalliGrayImage& Gray,
		bool bInvert,
		int32 CloseK,
		int32 Win,
		float SauvolaK,
		float StrokeWidthPx,
		const FCalliExtractParams& Params,
		TArray<uint8>& OutMask,
		FPipelineStats& OutStats)
	{
		const int32 W = Gray.Width;
		const int32 H = Gray.Height;
		const int32 N = W * H;

		TArray<float> Work;
		Work.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Work[i] = bInvert ? (255.f - Gray.Data[i]) : Gray.Data[i];
		}

		// 双尺度背景估计：小核闭运算抹掉细笔画 + 大核模糊压平光照/污渍
		const float Sigma = FMath::Clamp(float(FMath::Min(W, H)) / 50.f, 8.f, 30.f);
		TArray<float> Closed = Work;
		GreyClosing(Closed, W, H, CloseK);

		TArray<float> Bg;
		GaussianBlurBox(Closed, Bg, W, H, Sigma);

		TArray<float> Norm;
		Norm.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Norm[i] = FMath::Clamp(Work[i] / FMath::Max(Bg[i], 1.f) * 170.f, 0.f, 255.f);
		}

		TArray<float> Mean;
		TArray<float> Std;
		BoxMeanStd(Norm, W, H, Win, Mean, Std);

		TArray<uint8> Mask;
		Mask.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			const float T = Mean[i] * (1.f + SauvolaK * (Std[i] / 128.f - 1.f));
			Mask[i] = (Norm[i] < T) ? 1 : 0;
		}

		Median3x3(Mask, W, H);
		OpeningByReconstruction(Mask, W, H, 1);
		float MinBlobPx = 0.f;
		float MaxBlobPx = 0.f;
		BlobAreaLimits(Params, W, H, StrokeWidthPx, MinBlobPx, MaxBlobPx);
		FilterComponents(Mask, W, H, MinBlobPx, MaxBlobPx,
			OutStats.NRaw, OutStats.Small, OutStats.Big, OutStats.N);

		// 统计：前景占比、大块数、平均 bbox 长边、对比强度
		FLabels Labels;
		LabelComponents(Mask, W, H, Labels);
		const float BigAreaPx = FMath::Max(8.f * FMath::Square(FMath::Max(StrokeWidthPx, 1.f)), 1.f);
		int64 FgCount = 0;
		double LongSum = 0.0;
		double StrengthSum = 0.0;
		for (int32 i = 0; i < Labels.Count; ++i)
		{
			if (float(Labels.Areas[i]) >= BigAreaPx)
			{
				++OutStats.BigCount;
			}
			LongSum += double(FMath::Max(Labels.Boxes[i].Width(), Labels.Boxes[i].Height()));
		}
		for (int32 i = 0; i < N; ++i)
		{
			if (Mask[i])
			{
				++FgCount;
				StrengthSum += FMath::Abs(Norm[i] - 170.f);
			}
		}

		OutStats.Ratio = float(double(FgCount) / double(N));
		OutStats.BBoxLong = (Labels.Count > 0) ? float(LongSum / Labels.Count) : 0.f;
		OutStats.Strength = (FgCount > 0) ? float(StrengthSum / double(FgCount)) : 0.f;

		OutMask = MoveTemp(Mask);
	}

	/** 面积平均缩小，长边不超过 MaxSide */
	void DownscaleMaxSide(TArray<float>& Data, int32& W, int32& H, int32 MaxSide)
	{
		const int32 MaxDim = FMath::Max(W, H);
		if (MaxSide <= 0 || MaxDim <= MaxSide)
		{
			return;
		}

		const float Scale = float(MaxSide) / float(MaxDim);
		const int32 NW = FMath::Max(1, FMath::RoundToInt(float(W) * Scale));
		const int32 NH = FMath::Max(1, FMath::RoundToInt(float(H) * Scale));

		TArray<float> Out;
		Out.SetNumUninitialized(NW * NH);

		for (int32 Y = 0; Y < NH; ++Y)
		{
			const int32 Y0 = int32((int64(Y) * H) / NH);
			const int32 Y1 = FMath::Max(Y0 + 1, int32((int64(Y + 1) * H) / NH));
			for (int32 X = 0; X < NW; ++X)
			{
				const int32 X0 = int32((int64(X) * W) / NW);
				const int32 X1 = FMath::Max(X0 + 1, int32((int64(X + 1) * W) / NW));
				double Sum = 0.0;
				int32 Count = 0;
				for (int32 SY = Y0; SY < Y1; ++SY)
				{
					const float* Row = Data.GetData() + SY * W;
					for (int32 SX = X0; SX < X1; ++SX)
					{
						Sum += Row[SX];
						++Count;
					}
				}
				Out[Y * NW + X] = (Count > 0) ? float(Sum / Count) : 0.f;
			}
		}

		Data = MoveTemp(Out);
		W = NW;
		H = NH;
	}

	/**
	 * 彩色图缩放：与 DownscaleMaxSide 用完全相同的 NW/NH 公式和分块边界，
	 * 保证彩色图与灰度图同尺寸、同像素坐标（字块 UV 才能对上）。
	 * 输入是解码后的 BGRA 原始像素。
	 */
	void DownscaleColorBgra(const uint8* Bgra, int32 SrcW, int32 SrcH, int32 MaxSide, FCalliColorImage& Out)
	{
		int32 NW = SrcW;
		int32 NH = SrcH;
		const int32 MaxDim = FMath::Max(SrcW, SrcH);
		if (MaxSide > 0 && MaxDim > MaxSide)
		{
			const float Scale = float(MaxSide) / float(MaxDim);
			NW = FMath::Max(1, FMath::RoundToInt(float(SrcW) * Scale));
			NH = FMath::Max(1, FMath::RoundToInt(float(SrcH) * Scale));
		}

		Out.Width = NW;
		Out.Height = NH;
		Out.Data.SetNumUninitialized(NW * NH);

		for (int32 Y = 0; Y < NH; ++Y)
		{
			const int32 Y0 = int32((int64(Y) * SrcH) / NH);
			const int32 Y1 = FMath::Max(Y0 + 1, int32((int64(Y + 1) * SrcH) / NH));
			for (int32 X = 0; X < NW; ++X)
			{
				const int32 X0 = int32((int64(X) * SrcW) / NW);
				const int32 X1 = FMath::Max(X0 + 1, int32((int64(X + 1) * SrcW) / NW));
				uint32 SumB = 0;
				uint32 SumG = 0;
				uint32 SumR = 0;
				uint32 SumA = 0;
				int32 Count = 0;
				for (int32 SY = Y0; SY < Y1; ++SY)
				{
					const uint8* Row = Bgra + int64(SY) * int64(SrcW) * 4;
					for (int32 SX = X0; SX < X1; ++SX)
					{
						SumB += Row[SX * 4 + 0];
						SumG += Row[SX * 4 + 1];
						SumR += Row[SX * 4 + 2];
						SumA += Row[SX * 4 + 3];
						++Count;
					}
				}
				if (Count > 0)
				{
					Out.Data[Y * NW + X] = FColor(
						uint8(SumR / Count), uint8(SumG / Count), uint8(SumB / Count), uint8(SumA / Count));
				}
				else
				{
					Out.Data[Y * NW + X] = FColor(0, 0, 0, 255);
				}
			}
		}
	}

	/** 密度场的可观测统计（写进日志/Diagnostic，用来判断「淡墨到底有没有被采到」） */
	struct FDensityStats
	{
		/** 遮罩外通过淡墨容差区的像素数 */
		int32 WeakPixels = 0;
		/** 这些淡墨像素里最高的密度 */
		float WeakMaxDensity = 0.f;
	};

	/**
	 * 墨迹密度场：0 = 纸，1 = 实墨。
	 *
	 * 背景归一：Norm = 灰度 / 局部纸面亮度 × 170，所以纸面恒为 170，墨越浓 Norm 越低。
	 * 密度就是「比纸暗了多少 / 本图实墨最多能暗多少」：
	 *
	 *   Depth    = 170 - 遮罩内 Norm 的 P10（本图实测的实墨深度，换图不用改数）
	 *   Density  = clamp((170 - Norm) / Depth, 0, 1)
	 *
	 * 与二值遮罩的区别：二值只有 0/1，且之后还要经过中值/开重建/连通域过滤，
	 * 一像素宽的飞白和笔锋尖会整段消失；密度是逐像素连续值，这些地方是 0.2~0.6 而不是 0，几何能接上。
	 *
	 * 遮罩已经被连通域过滤过，密度场却是逐像素算的，所以遮罩外只保留「淡墨容差区」：
	 * 密度 >= WeakDensityFloor 且离确认墨迹不超过 DensitySpillRatio × 笔画宽。
	 * 这样贴着字的枯笔、飞白、淡墨能接上，散落的纸纹噪点（密度够不到这条线）不会冒出来。
	 */
	void BuildDensityField(
		const FCalliGrayImage& Gray,
		bool bInvert,
		float StrokeWidthPx,
		const FCalliExtractParams& Params,
		const TArray<uint8>& Mask,
		TArray<float>& OutDensity,
		FDensityStats* OutStats)
	{
		const int32 W = Gray.Width;
		const int32 H = Gray.Height;
		const int32 N = W * H;

		OutDensity.SetNumUninitialized(N);
		if (Mask.Num() != N)
		{
			OutDensity.Init(0.f, N);
			return;
		}

		// 1) 先按极性摆正
		TArray<float> Work;
		Work.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Work[i] = bInvert ? (255.f - Gray.Data[i]) : Gray.Data[i];
		}

		// 背景核必须「比最粗的笔画还宽」，窗口里才总能摸到纸面。
		// 旧实现用 1.5×笔画宽的小核：粗墨团比核宽，闭运算把它原样留在背景里，
		// 再经大半径模糊扩散，贴着浓墨的淡墨就被归一化成「纸面」（Norm≈170），密度恒为 0 ——
		// 阈值调到多低都救不回来。所以核从 1.5w 提到 DensityBgKernelRatio×w（默认 8w）。
		const float BgKernelF = FMath::Max(3.f, Params.DensityBgKernelRatio * FMath::Max(StrokeWidthPx, 1.f));
		const int32 BgKernel = NearestOdd(BgKernelF);
		const float Sigma = FMath::Clamp(float(FMath::Min(W, H)) / 50.f, 8.f, 30.f);

		// 大核闭运算（先膨胀抹掉墨、再腐蚀把背景拉回纸面亮度）：比纯膨胀稳，
		// 纸面颗粒/高光不会被当成「比局部最亮处暗」而虚增密度。
		TArray<float> Closed = Work;
		GreyClosing(Closed, W, H, BgKernel);
		TArray<float> Bg;
		GaussianBlurBox(Closed, Bg, W, H, Sigma);

		TArray<float> Norm;
		Norm.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Norm[i] = FMath::Clamp(Work[i] / FMath::Max(Bg[i], 1.f) * 170.f, 0.f, 255.f);
		}

		// 2) 本图实测的「实墨深度」：遮罩内 Norm 的低分位（P10）。
		//    用图像自己量出来的墨色深度作分母，换图不用改数；遮罩为空时退回「纸面的半分位」。
		constexpr float PaperLevel = 170.f;   // Norm 的定义就把纸面归一到 170
		float InkLevel = 0.5f * PaperLevel;
		{
			TArray<float> Samples;
			Samples.Reserve(N / 4 + 16);
			for (int32 i = 0; i < N; ++i)
			{
				if (Mask[i])
				{
					Samples.Add(Norm[i]);
				}
			}
			if (Samples.Num() >= 16)
			{
				Samples.Sort();
				const int32 Idx = FMath::Clamp(
					FMath::RoundToInt(0.10f * float(Samples.Num() - 1)), 0, Samples.Num() - 1);
				InkLevel = Samples[Idx];
			}
		}
		const float Depth = FMath::Max(PaperLevel - InkLevel, 0.15f * PaperLevel);

		// 3) 淡墨容差区半径（像素）= 系数 × 本图实测笔画宽
		TArray<float> DistToMask;
		CalliMath::EDT2D(Mask, W, H, DistToMask);
		const float Reach = FMath::Max(Params.DensitySpillRatio * FMath::Max(StrokeWidthPx, 1.f), 0.f);
		const float WeakFloor = FMath::Clamp(Params.WeakDensityFloor, 0.f, 1.f);

		// 4) 逐像素连续密度：遮罩内全留；遮罩外只有「比纸暗得够多 且 离墨迹不太远」才算淡墨笔迹。
		//    不用距离硬衰减 —— 那会把贴着笔画的枯笔/飞白一起削掉（用户标注的淡墨就是这么丢的）。
		if (OutStats)
		{
			*OutStats = FDensityStats();
		}
		for (int32 i = 0; i < N; ++i)
		{
			const float D = FMath::Clamp((PaperLevel - Norm[i]) / Depth, 0.f, 1.f);
			const bool bWeakInk = !Mask[i] && D >= WeakFloor && DistToMask[i] <= Reach;
			OutDensity[i] = (Mask[i] || bWeakInk) ? D : 0.f;
			if (bWeakInk && OutStats)
			{
				++OutStats->WeakPixels;
				OutStats->WeakMaxDensity = FMath::Max(OutStats->WeakMaxDensity, D);
			}
		}
	}
}

// ---------------------------------------------------------------------- 公共接口

bool FCalliExtractor::LoadGrayImage(const FString& InPath, int32 MaxSide, FCalliGrayImage& Out, FString& OutError,
	FCalliColorImage* OutColor)
{
	Out = FCalliGrayImage();

	if (InPath.IsEmpty())
	{
		OutError = TEXT("图片路径为空");
		return false;
	}

	TArray<uint8> FileData;
	if (!FFileHelper::LoadFileToArray(FileData, *InPath))
	{
		OutError = FString::Printf(TEXT("读不到图片文件：%s"), *InPath);
		return false;
	}

	IImageWrapperModule& Module = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
	const EImageFormat Format = Module.DetectImageFormat(FileData.GetData(), FileData.Num());
	if (Format == EImageFormat::Invalid)
	{
		OutError = FString::Printf(TEXT("无法识别的图片格式：%s"), *InPath);
		return false;
	}

	TSharedPtr<IImageWrapper> Wrapper = Module.CreateImageWrapper(Format);
	if (!Wrapper.IsValid() || !Wrapper->SetCompressed(FileData.GetData(), FileData.Num()))
	{
		OutError = FString::Printf(TEXT("图片解码失败：%s"), *InPath);
		return false;
	}

	TArray64<uint8> Raw;
	if (!Wrapper->GetRaw(ERGBFormat::BGRA, 8, Raw))
	{
		OutError = FString::Printf(TEXT("图片转换为 BGRA 失败：%s"), *InPath);
		return false;
	}

	const int32 W = Wrapper->GetWidth();
	const int32 H = Wrapper->GetHeight();
	if (W <= 0 || H <= 0 || Raw.Num() < int64(W) * H * 4)
	{
		OutError = FString::Printf(TEXT("图片尺寸异常：%dx%d"), W, H);
		return false;
	}

	Out.Width = W;
	Out.Height = H;
	Out.Data.SetNumUninitialized(W * H);

	const uint8* Src = Raw.GetData();
	for (int32 i = 0; i < W * H; ++i)
	{
		const float B = Src[i * 4 + 0];
		const float G = Src[i * 4 + 1];
		const float R = Src[i * 4 + 2];
		Out.Data[i] = 0.114f * B + 0.587f * G + 0.299f * R;
	}

	// MaxSide <= 0 表示不按长边缩图（笔画宽原样保留）；只用总像素上限兜底，防止超大扫描件打爆内存
	int32 EffectiveMaxSide = MaxSide;
	if (EffectiveMaxSide <= 0)
	{
		constexpr int64 MaxPixels = 16ll * 1024 * 1024;
		const int64 Total = int64(W) * int64(H);
		if (Total > MaxPixels)
		{
			const double S = FMath::Sqrt(double(MaxPixels) / double(Total));
			EffectiveMaxSide = FMath::Max(1, FMath::RoundToInt(double(FMath::Max(W, H)) * S));
		}
	}

	CalliImpl::DownscaleMaxSide(Out.Data, Out.Width, Out.Height, EffectiveMaxSide);

	// 彩色副产物：和灰度图共用 EffectiveMaxSide，尺寸/像素坐标严格一致
	if (OutColor)
	{
		CalliImpl::DownscaleColorBgra(Raw.GetData(), W, H, EffectiveMaxSide, *OutColor);
	}
	return true;
}

bool FCalliExtractor::Extract(const FCalliGrayImage& In, const FCalliExtractParams& Params, FCalliExtractResult& Out)
{
	Out = FCalliExtractResult();
	if (!In.IsValid())
	{
		Out.Diagnostic = TEXT("灰度图无效");
		return false;
	}

	const int32 W = In.Width;
	const int32 H = In.Height;
	Out.Width = W;
	Out.Height = H;

	// 1) 粗估笔画宽（与极性无关）—— 全链路唯一的尺度参照
	Out.StrokeWidthPx = CalliImpl::EstimateStrokeWidth(In);
	const float StrokeW = FMath::Max(Out.StrokeWidthPx, 1.f);

	// 2) 由笔画宽推导核大小（§4.11：固定核在粗笔画上会把笔画内部判成背景）
	//    纯系数推导，没有绝对像素地板
	Out.ClosingKernel = Params.bAutoKernelSize
		? FMath::Max(3, CalliImpl::NearestOdd(1.5f * StrokeW))
		: FMath::Max(3, Params.ClosingKernel);
	Out.SauvolaWindow = Params.bAutoKernelSize
		? FMath::Max(3, CalliImpl::NearestOdd(8.f * StrokeW))
		: FMath::Max(3, Params.SauvolaWindow);

	const int32 MaxWin = FMath::Max(3, FMath::Min(W, H) / 2 * 2 + 1);
	Out.SauvolaWindow = FMath::Min(Out.SauvolaWindow, MaxWin);
	Out.ClosingKernel = FMath::Min(Out.ClosingKernel, MaxWin);

	// 3) 双极性竞速
	TArray<uint8> BestMask;
	bool bBestInvert = false;
	CalliImpl::FPipelineStats BestStats;
	float BestScore = -TNumericLimits<float>::Max();

	const bool bDoInvert = Params.bForcePolarity ? Params.bInvertImage : true;
	const bool bDoNormal = Params.bForcePolarity ? !Params.bInvertImage : true;

	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		const bool bInvert = (Pass == 1);
		if (bInvert && !bDoInvert)
		{
			continue;
		}
		if (!bInvert && !bDoNormal)
		{
			continue;
		}

		TArray<uint8> Mask;
		CalliImpl::FPipelineStats Stats;
		CalliImpl::RunPipeline(In, bInvert, Out.ClosingKernel, Out.SauvolaWindow, Params.SauvolaK, StrokeW, Params, Mask, Stats);

		const float Score = CalliImpl::ScorePipeline(Stats);
		UE_LOG(LogTemp, Log, TEXT("[Calli3D] 极性假设 %s：占比 %.2f%% 连通域 %d 大块 %d 平均bbox %.1f 评分 %+.1f"),
			bInvert ? TEXT("亮字暗底") : TEXT("暗字亮底"),
			Stats.Ratio * 100.f, Stats.N, Stats.BigCount, Stats.BBoxLong, Score);

		if (Score > BestScore)
		{
			BestScore = Score;
			bBestInvert = bInvert;
			BestMask = MoveTemp(Mask);
			BestStats = Stats;
		}
	}

	if (BestMask.Num() != W * H)
	{
		Out.Diagnostic = TEXT("两个极性都没有产出遮罩");
		return false;
	}

	Out.bInverted = bBestInvert;
	Out.Mask = MoveTemp(BestMask);

	// 用最终遮罩再量一次笔画宽：粗估阶段会被纸面亮度和纹理带偏（实测偏小到 1.5px），
	// 而这个值直接决定浮雕厚度和网格步长上限，必须准。
	{
		// 同上：EDT2D 必须传「背景=1」的取反遮罩，否则遮罩内部距离恒为 0，
		// 笔画宽会固定成 1px，进而把 Sauvola 窗口/闭运算核/密度背景核全部压到 9px 以下，
		// 粗笔画（毛笔）内部会被判成背景，只剩一圈描边 —— 3D 字块就是空心的。
		TArray<uint8> MaskBg;
		MaskBg.SetNumUninitialized(Out.Mask.Num());
		for (int32 i = 0; i < Out.Mask.Num(); ++i)
		{
			MaskBg[i] = Out.Mask[i] ? 0 : 1;
		}
		TArray<float> MaskDist;
		CalliMath::EDT2D(MaskBg, W, H, MaskDist);
		TArray<float> Samples;
		Samples.Reserve(Out.Mask.Num() / 4 + 16);
		for (int32 i = 0; i < Out.Mask.Num(); ++i)
		{
			if (Out.Mask[i])
			{
				Samples.Add(MaskDist[i]);
			}
		}
		if (Samples.Num() >= 16)
		{
			Samples.Sort();
			Out.StrokeWidthPx = FMath::Max(Samples[Samples.Num() / 2] * 2.f, 1.f);
		}
	}
	Out.Stats.ForegroundRatio = BestStats.Ratio;
	Out.Stats.ComponentCount = BestStats.N;
	Out.Stats.BigComponentCount = BestStats.BigCount;
	Out.Stats.MeanBBoxLongSide = BestStats.BBoxLong;
	Out.Stats.ContrastStrength = BestStats.Strength;
	Out.Stats.Score = BestScore;

	// 4.5) 连续墨迹密度场（几何用它取低阈值轮廓，笔锋/飞白才不会被切掉）
	CalliImpl::FDensityStats DensityStats;
	CalliImpl::BuildDensityField(In, Out.bInverted,
		Out.StrokeWidthPx, Params, Out.Mask, Out.Density, &DensityStats);

	// 淡墨到底采到没有：这行日志是判断「调参数没反应」的直接证据。
	// WeakPixels = 0 或 WeakMaxDensity 只比 WeakDensityFloor 高一点点，说明淡墨在背景归一那一步就被抹平了。
	UE_LOG(LogTemp, Log,
		TEXT("[Calli3D] 密度场：淡墨像素=%d 淡墨最高密度=%.3f（准入=%.3f 生长半径=%.1fpx 背景核=%dpx）"),
		DensityStats.WeakPixels, DensityStats.WeakMaxDensity,
		FMath::Clamp(Params.WeakDensityFloor, 0.f, 1.f),
		Params.DensitySpillRatio * FMath::Max(Out.StrokeWidthPx, 1.f),
		CalliImpl::NearestOdd(FMath::Max(3.f, Params.DensityBgKernelRatio * FMath::Max(Out.StrokeWidthPx, 1.f))));

	// 5) 分字
	TArray<FCalliGlyphBox> Boxes;
	if (Params.bUseConnectedCluster)
	{
		// 合并间隙 = 比例 × 连通域宽度中位数（相对量，自动适配字号），
		// 从 Params.ClusterMergeGapRatio 读取（原来硬编码 0.20，米字格相邻字间隙
		// 普遍 < 0.35 字宽，偏大时会把旁边的字一起吸进来）。
		CalliImpl::SplitByCluster(Out.Mask, W, H, Params.ClusterMergeGapRatio, Boxes);
	}
	if (Boxes.Num() == 0)
	{
		CalliImpl::SplitByXYCut(Out.Mask, W, H, Params.MinGapPixels, Boxes);
	}
	CalliImpl::CleanGlyphs(Boxes, Out.Mask, W, H, Params.MaxGlyphs, Out.StrokeWidthPx,
		Params.bVerticalTextLayout, Params.SmallStrokeAdoptPerpRatio);

	// 去重：去掉「笔迹已经被更大框完整包住」的重复块（独立偏旁有独有墨量，不会被删）
	const int32 GlyphsBeforeDedup = Boxes.Num();
	CalliImpl::DedupGlyphs(Boxes, Out.Mask, W, H, Params.GlyphDedupMinNovelRatio);
	if (Boxes.Num() != GlyphsBeforeDedup)
	{
		UE_LOG(LogTemp, Log, TEXT("[Calli3D] 字块去重：%d → %d（丢弃 %d 个重复块，独有墨量阈值=%.2f）"),
			GlyphsBeforeDedup, Boxes.Num(), GlyphsBeforeDedup - Boxes.Num(), Params.GlyphDedupMinNovelRatio);
	}

	// 字数约束切字（数据资产里填了正文列数 + 每列字数时启用）：
	// 不再靠「字内间隙 / 字间间隙」猜边界，而是按已知字数在墨最薄处强制下刀 —— 草书连笔也能切。
	bool bCountConstrained = false;
	TArray<int32> ColumnOf;
	if (Params.BodyColumnCount > 0 && Params.CharactersPerColumn > 0)
	{
		bCountConstrained = CalliImpl::ApplyKnownCountLayout(
			Boxes, Out.Mask, W, H, Params.bVerticalTextLayout,
			Params.BodyColumnCount, Params.CharactersPerColumn, ColumnOf);
	}

	// 纯几何兜底：同字碎片合并（把被拆成两半的字并回一个框）。
	// 字数约束生效时不需要它，而且会把刚切好的字再并回去。
	if (!bCountConstrained && Params.bMergeGlyphFragments)
	{
		const int32 GlyphsBeforeMerge = Boxes.Num();
		CalliImpl::MergeGlyphFragments(
			Boxes, Params.bVerticalTextLayout, Params.FragmentMergeGapRatio, Params.FragmentMergeMaxSizeRatio);
		if (Boxes.Num() != GlyphsBeforeMerge)
		{
			UE_LOG(LogTemp, Log, TEXT("[Calli3D] 碎片合并：%d → %d（并回 %d 个碎片，排版=%s 间隙阈值=%.2f 尺寸上限=%.2f）"),
				GlyphsBeforeMerge, Boxes.Num(), GlyphsBeforeMerge - Boxes.Num(),
				Params.bVerticalTextLayout ? TEXT("竖排") : TEXT("横排"),
				Params.FragmentMergeGapRatio, Params.FragmentMergeMaxSizeRatio);
		}
	}

	// 纯几何路径也要给出列归属（碎片合并之后重新算），否则 Actor 只能自己按 bbox 重叠聚类
	if (!bCountConstrained)
	{
		ColumnOf = CalliImpl::AssignColumnsByBands(
			Boxes, Out.Mask, W, H, Params.bVerticalTextLayout);
	}

	Out.Glyphs = MoveTemp(Boxes);

	if (ColumnOf.Num() == Out.Glyphs.Num())
	{
		Out.GlyphColumns = MoveTemp(ColumnOf);
	}

	// 字块框按密度外扩半径放宽：笔锋尾巴在二值遮罩里已经是背景（所以不在 bbox 内），
	// 但密度场里还有 0.1~0.3 的值；框不放宽的话，这些淡墨会被裁在框外、几何根本没机会长出来。
	{
		const int32 Expand = FMath::CeilToInt(Params.DensitySpillRatio * FMath::Max(Out.StrokeWidthPx, 1.f));
		if (Expand > 0)
		{
			for (FCalliGlyphBox& B : Out.Glyphs)
			{
				B.X0 = FMath::Max(0, B.X0 - Expand);
				B.Y0 = FMath::Max(0, B.Y0 - Expand);
				B.X1 = FMath::Min(W, B.X1 + Expand);
				B.Y1 = FMath::Min(H, B.Y1 + Expand);
			}
		}
	}

	Out.bSuccess = Out.Glyphs.Num() > 0;

	// 中位字高 = 所有字块 bbox 高度的中位数；ρ = 笔画宽 / 字高，是跨图可比的无量纲量
	{
		TArray<int32> Heights;
		Heights.Reserve(Out.Glyphs.Num());
		for (const FCalliGlyphBox& B : Out.Glyphs)
		{
			Heights.Add(B.Height());
		}
		Out.GlyphHeightPx = FMath::Max(CalliImpl::MedianInt(Heights), 1.f);
		Out.StrokeHeightRatio = FMath::Max(Out.StrokeWidthPx, 1.f) / Out.GlyphHeightPx;
	}

	Out.Diagnostic = FString::Printf(
		TEXT("极性=%s 笔画宽=%.1fpx 字高=%.0fpx ρ=%.3f 闭运算核=%d Sauvola窗口=%d 占比=%.2f%% 连通域=%d 字块=%d"),
		Out.bInverted ? TEXT("亮字暗底") : TEXT("暗字亮底"),
		Out.StrokeWidthPx, Out.GlyphHeightPx, Out.StrokeHeightRatio,
		Out.ClosingKernel, Out.SauvolaWindow,
		Out.Stats.ForegroundRatio * 100.f, Out.Stats.ComponentCount, Out.Glyphs.Num());

	return Out.bSuccess;
}

void FCalliExtractor::ExtractGlyphDensity(
	const FCalliExtractResult& Result,
	const FCalliGlyphBox& Box,
	int32 GlyphIndex,
	TArray<float>& OutDensity,
	int32& OutWidth,
	int32& OutHeight)
{
	OutWidth = FMath::Max(1, Box.Width());
	OutHeight = FMath::Max(1, Box.Height());
	OutDensity.Init(0.f, OutWidth * OutHeight);

	if (Result.Density.Num() != Result.Width * Result.Height)
	{
		return;
	}

	// 只有和别的字块 bbox 相交时才需要裁决像素归属；互不相交是快路径（不额外开销）
	TArray<int32> Others;
	if (Result.Glyphs.IsValidIndex(GlyphIndex))
	{
		for (int32 i = 0; i < Result.Glyphs.Num(); ++i)
		{
			if (i == GlyphIndex)
			{
				continue;
			}
			const FCalliGlyphBox& B = Result.Glyphs[i];
			if (B.X0 < Box.X1 && Box.X0 < B.X1 && B.Y0 < Box.Y1 && Box.Y0 < B.Y1)
			{
				Others.Add(i);
			}
		}
	}

	// 归一化中心距：用各自 bbox 宽高归一，避免大框凭尺寸优势吃掉小框的笔画
	auto NormDistSq = [](const FCalliGlyphBox& B, int32 X, int32 Y)
	{
		const float DX = (float(X) - B.CenterX()) / FMath::Max(float(B.Width()), 1.f);
		const float DY = (float(Y) - B.CenterY()) / FMath::Max(float(B.Height()), 1.f);
		return DX * DX + DY * DY;
	};

	for (int32 Y = 0; Y < OutHeight; ++Y)
	{
		const int32 SrcY = FMath::Clamp(Box.Y0 + Y, 0, Result.Height - 1);
		for (int32 X = 0; X < OutWidth; ++X)
		{
			const int32 SrcX = FMath::Clamp(Box.X0 + X, 0, Result.Width - 1);
			float Value = Result.Density[SrcY * Result.Width + SrcX];

			if (Value > 0.f && Others.Num() > 0)
			{
				int32 Owner = GlyphIndex;
				float Best = NormDistSq(Box, SrcX, SrcY);
				for (const int32 Other : Others)
				{
					const float Dist = NormDistSq(Result.Glyphs[Other], SrcX, SrcY);
					if (Dist < Best - 1e-6f || (FMath::Abs(Dist - Best) <= 1e-6f && Other < Owner))
					{
						Best = Dist;
						Owner = Other;
					}
				}
				if (Owner != GlyphIndex)
				{
					Value = 0.f;
				}
			}

			OutDensity[Y * OutWidth + X] = Value;
		}
	}
}
