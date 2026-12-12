#include "CalliStereoPaperSolver.h"

#include "Algo/Sort.h"
#include "HAL/PlatformTime.h"
#include "Math/RandomStream.h"
#include "Math/RotationMatrix.h"

namespace
{
	// 墨迹判定：只看「比局部亮暗多少」的相对量，不用固定灰度门槛。
	// 透视相机自动曝光导致同一张纸在不同帧灰度为 60~150 都能出现（左目右目还会差一截），
	// 固定门槛 105 会把整张暗纸判成背景（真机三帧实测就是全部失败）。
	constexpr float kInkScoreThreshold = 1.0f;   // (局部均值 - 灰度) / max(局部标准差, 8)
	constexpr float kInkLocalStdFloor = 8.0f;    // 标准差下限，避免平坦纸面被噪声刷成墨

	// 墨判据只和「同一幅图里的局部邻域」比，不再和整帧推出来的纸面亮度比：
	// 环境光强弱 / 自动曝光只是给整幅图乘一个增益，比值和「谁比谁暗」的序关系都不变；
	// 纸的一侧被照亮、另一侧落进阴影也不影响（每个像素只跟自己的窗口比）。
	constexpr float kInkMinDropGray = 10.0f;     // 比局部均值暗出的灰度下限（只为压噪声）
	constexpr float kInkMinDropRatio = 0.15f;    // 比局部均值暗出的相对量（黑墨约为纸的 20%~50%）

	// 工作分辨率长边：粗搜阶段 / 精修阶段（都是整数倍降采样，速度优先）
	constexpr int32 kCoarseLongSide = 320;
	constexpr int32 kFineLongSide = 640;

	// 采集区域内墨迹像素少于这个数就不值得求解（多半是没拍到字）。
	// 注意：这是 320 长边的粗掩膜计数，别按原分辨率来定（原分辨率是它的 4~16 倍）。
	// 具体数值走 FCalliPaperSolveOptions::MinInkSamples。

	/** 相机模型：像素 ↔ 相机系射线（+X 前 / +Y 右 / +Z 上，v 从图像上边缘算起） */
	struct FCamModel
	{
		FVector2D F = FVector2D(1.0f, 1.0f);
		FVector2D C = FVector2D::ZeroVector;
		int32 W = 0;
		int32 H = 0;

		/** 像素 → 射线方向（未归一化：X 恒为 1，便于直接用 t 表示深度） */
		FVector RayDir(float U, float V) const
		{
			return FVector(1.0f, (U - C.X) / F.X, (C.Y - V) / F.Y);
		}

		/** 相机系点 → 像素；点在相机后方时返回 (-1e9,-1e9) */
		FVector2D Project(const FVector& X) const
		{
			if (X.X <= 1e-3f)
			{
				return FVector2D(-1e9f, -1e9f);
			}
			return FVector2D(C.X + F.X * X.Y / X.X, C.Y - F.Y * X.Z / X.X);
		}
	};

	/** 降采样后的软墨迹掩膜（0~1），以及所有墨迹像素的下标（只在这些点上算匹配，省时间） */
	struct FWorkMask
	{
		int32 W = 0;
		int32 H = 0;
		float ScaleX = 1.0f;  // 原图像素 / 工作像素
		float ScaleY = 1.0f;
		TArray<float> Soft;
		TArray<int32> InkIdx;

		// 这一帧采集区域自己的亮度基准（每只眼各算各的，抵消左右目曝光差）
		float PaperLevel = 0.0f;   // 纸面亮度（ROI 的 75 分位灰度）
		float DarkLevel = 0.0f;    // 暗部水平（ROI 的 4 分位灰度）
		float Contrast = 25.0f;    // 纸-底对比度
		float RoiGrayMean = 0.0f;  // 采集区域平均灰度（诊断「画面是不是太暗」）
	};

	FCamModel MakeCam(const FCalliStereoEyeFrame& Frame)
	{
		FCamModel Cam;
		Cam.F = Frame.FocalLength;
		Cam.C = Frame.PrincipalPoint;
		Cam.W = Frame.Width;
		Cam.H = Frame.Height;
		return Cam;
	}

	/** 可分离盒式模糊（原地），给掩膜一点柔化，匹配时收敛域更宽 */
	void BoxBlurSoft(TArray<float>& Data, int32 W, int32 H, int32 Radius)
	{
		if (Radius <= 0)
		{
			return;
		}

		TArray<float> Temp;
		Temp.SetNumUninitialized(Data.Num());

		// 横向
		for (int32 Y = 0; Y < H; ++Y)
		{
			const int32 Row = Y * W;
			for (int32 X = 0; X < W; ++X)
			{
				float Sum = 0.0f;
				int32 Count = 0;
				const int32 X0 = FMath::Max(0, X - Radius);
				const int32 X1 = FMath::Min(W - 1, X + Radius);
				for (int32 K = X0; K <= X1; ++K)
				{
					Sum += Data[Row + K];
					++Count;
				}
				Temp[Row + X] = Sum / static_cast<float>(FMath::Max(1, Count));
			}
		}

		// 纵向
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				float Sum = 0.0f;
				int32 Count = 0;
				const int32 Y0 = FMath::Max(0, Y - Radius);
				const int32 Y1 = FMath::Min(H - 1, Y + Radius);
				for (int32 K = Y0; K <= Y1; ++K)
				{
					Sum += Temp[K * W + X];
					++Count;
				}
				Data[Y * W + X] = Sum / static_cast<float>(FMath::Max(1, Count));
			}
		}
	}

	/** 双线性采样（工作分辨率坐标） */
	float SampleSoft(const TArray<float>& Data, int32 W, int32 H, float X, float Y)
	{
		const int32 X0 = FMath::FloorToInt(X);
		const int32 Y0 = FMath::FloorToInt(Y);
		if (X0 < 0 || Y0 < 0 || X0 >= W - 1 || Y0 >= H - 1)
		{
			return 0.0f;
		}
		const float FX = X - X0;
		const float FY = Y - Y0;
		const float A = Data[Y0 * W + X0];
		const float B = Data[Y0 * W + X0 + 1];
		const float C = Data[(Y0 + 1) * W + X0];
		const float D = Data[(Y0 + 1) * W + X0 + 1];
		return (A * (1.0f - FX) + B * FX) * (1.0f - FY) + (C * (1.0f - FX) + D * FX) * FY;
	}

	/** 双线性采样颜色（原图坐标） */
	FColor SampleColor(const TArray<FColor>& Data, int32 W, int32 H, float X, float Y)
	{
		const int32 X0 = FMath::FloorToInt(X);
		const int32 Y0 = FMath::FloorToInt(Y);
		if (X0 < 0 || Y0 < 0 || X0 >= W - 1 || Y0 >= H - 1)
		{
			return FColor(0, 0, 0, 255);
		}
		const float FX = X - X0;
		const float FY = Y - Y0;
		const FColor A = Data[Y0 * W + X0];
		const FColor B = Data[Y0 * W + X0 + 1];
		const FColor C = Data[(Y0 + 1) * W + X0];
		const FColor D = Data[(Y0 + 1) * W + X0 + 1];

		const float R = (A.R * (1 - FX) + B.R * FX) * (1 - FY) + (C.R * (1 - FX) + D.R * FX) * FY;
		const float G = (A.G * (1 - FX) + B.G * FX) * (1 - FY) + (C.G * (1 - FX) + D.G * FX) * FY;
		const float Bl = (A.B * (1 - FX) + B.B * FX) * (1 - FY) + (C.B * (1 - FX) + D.B * FX) * FY;
		return FColor(
			static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(R), 0, 255)),
			static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(G), 0, 255)),
			static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(Bl), 0, 255)), 255);
	}

	/** 把一张图降采样 + 局部自适应二值化，得到软墨迹掩膜与墨迹点列表 */
	bool BuildWorkMask(const FCalliStereoEyeFrame& Src, int32 LongSide,
		const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV, FWorkMask& Out, FString& OutError)
	{
		const int32 Scale = FMath::Max(1,
			FMath::RoundToInt(static_cast<float>(FMath::Max(Src.Width, Src.Height)) / static_cast<float>(LongSide)));

		Out.W = Src.Width / Scale;
		Out.H = Src.Height / Scale;
		if (Out.W < 32 || Out.H < 32)
		{
			OutError = FString::Printf(TEXT("工作分辨率太小（%d × %d）"), Out.W, Out.H);
			return false;
		}
		Out.ScaleX = static_cast<float>(Src.Width) / static_cast<float>(Out.W);
		Out.ScaleY = static_cast<float>(Src.Height) / static_cast<float>(Out.H);

		// ---------- 灰度（块平均降采样） ----------
		TArray<uint8> Gray;
		Gray.SetNumUninitialized(Out.W * Out.H);
		for (int32 Y = 0; Y < Out.H; ++Y)
		{
			const int32 SrcY0 = FMath::FloorToInt(Y * Out.ScaleY);
			const int32 SrcY1 = FMath::Min(Src.Height, FMath::FloorToInt((Y + 1) * Out.ScaleY));
			for (int32 X = 0; X < Out.W; ++X)
			{
				const int32 SrcX0 = FMath::FloorToInt(X * Out.ScaleX);
				const int32 SrcX1 = FMath::Min(Src.Width, FMath::FloorToInt((X + 1) * Out.ScaleX));
				int32 Sum = 0;
				int32 Count = 0;
				for (int32 SY = SrcY0; SY < SrcY1; ++SY)
				{
					for (int32 SX = SrcX0; SX < SrcX1; ++SX)
					{
						const FColor& C = Src.Pixels[SY * Src.Width + SX];
						Sum += (3 * C.R + 6 * C.G + C.B) / 10;
						++Count;
					}
				}
				Gray[Y * Out.W + X] = static_cast<uint8>(Count > 0 ? (Sum / Count) : 0);
			}
		}

		// ---------- 采集区域的像素范围（只在框里判定墨迹） ----------
		const int32 RoiX0 = FMath::Clamp(FMath::FloorToInt(RoiMinUV.X * Out.W), 0, Out.W - 1);
		const int32 RoiY0 = FMath::Clamp(FMath::FloorToInt(RoiMinUV.Y * Out.H), 0, Out.H - 1);
		const int32 RoiX1 = FMath::Clamp(FMath::CeilToInt(RoiMaxUV.X * Out.W), RoiX0 + 1, Out.W);
		const int32 RoiY1 = FMath::Clamp(FMath::CeilToInt(RoiMaxUV.Y * Out.H), RoiY0 + 1, Out.H);
		if (RoiX1 - RoiX0 < 8 || RoiY1 - RoiY0 < 8)
		{
			OutError = FString::Printf(TEXT("采集区域在工作分辨率下只有 %d × %d 像素，太窄了（把框放大）"),
				RoiX1 - RoiX0, RoiY1 - RoiY0);
			return false;
		}

		// ---------- 这一帧自己的亮度基准（换掉原来的固定门槛 105） ----------
		{
			TArray<uint8> RoiValues;
			RoiValues.Reserve((RoiX1 - RoiX0) * (RoiY1 - RoiY0));
			double Sum = 0.0;
			for (int32 Y = RoiY0; Y < RoiY1; ++Y)
			{
				for (int32 X = RoiX0; X < RoiX1; ++X)
				{
					const uint8 Value = Gray[Y * Out.W + X];
					RoiValues.Add(Value);
					Sum += Value;
				}
			}

			Algo::Sort(RoiValues);

			auto Percentile = [&RoiValues](float Ratio)
			{
				const int32 Index = FMath::Clamp(FMath::FloorToInt(Ratio * (RoiValues.Num() - 1)),
					0, RoiValues.Num() - 1);
				return static_cast<float>(RoiValues[Index]);
			};

			// 纸面亮度取 75 分位（纸占多数时会落在纸上；桌面/键盘占多数时会偏亮，但相对阈值仍然可用）
			Out.PaperLevel = Percentile(0.75f);
			Out.DarkLevel = Percentile(0.04f);
			Out.Contrast = FMath::Max(Out.PaperLevel - Out.DarkLevel, 25.0f);
			Out.RoiGrayMean = static_cast<float>(Sum / static_cast<double>(RoiValues.Num()));
		}

		// ---------- 积分图：局部均值 + 局部方差 ----------
		const int32 Stride = Out.W + 1;
		TArray<int64> SumIntegral;
		SumIntegral.SetNumZeroed(Stride * (Out.H + 1));
		TArray<int64> SqIntegral;
		SqIntegral.SetNumZeroed(Stride * (Out.H + 1));
		for (int32 Y = 0; Y < Out.H; ++Y)
		{
			int64 RowSum = 0;
			int64 RowSq = 0;
			for (int32 X = 0; X < Out.W; ++X)
			{
				const int32 Value = Gray[Y * Out.W + X];
				RowSum += Value;
				RowSq += static_cast<int64>(Value) * Value;
				SumIntegral[(Y + 1) * Stride + (X + 1)] = SumIntegral[Y * Stride + (X + 1)] + RowSum;
				SqIntegral[(Y + 1) * Stride + (X + 1)] = SqIntegral[Y * Stride + (X + 1)] + RowSq;
			}
		}

		// ---------- 自适应阈值（Sauvola 思路的简化版：比局部均值暗多少个标准差） ----------
		const int32 Radius = FMath::Max(3, FMath::Min(Out.W, Out.H) / 20);

		TArray<uint8> Binary;
		Binary.SetNumZeroed(Out.W * Out.H);
		for (int32 Y = RoiY0; Y < RoiY1; ++Y)
		{
			for (int32 X = RoiX0; X < RoiX1; ++X)
			{
				const int32 X0 = FMath::Max(0, X - Radius);
				const int32 X1 = FMath::Min(Out.W, X + Radius + 1);
				const int32 Y0 = FMath::Max(0, Y - Radius);
				const int32 Y1 = FMath::Min(Out.H, Y + Radius + 1);

				const int64 Area = static_cast<int64>(X1 - X0) * static_cast<int64>(Y1 - Y0);
				const int64 LocalSum = SumIntegral[Y1 * Stride + X1] - SumIntegral[Y0 * Stride + X1]
					- SumIntegral[Y1 * Stride + X0] + SumIntegral[Y0 * Stride + X0];
				const int64 LocalSq = SqIntegral[Y1 * Stride + X1] - SqIntegral[Y0 * Stride + X1]
					- SqIntegral[Y1 * Stride + X0] + SqIntegral[Y0 * Stride + X0];

				const float Mean = static_cast<float>(LocalSum) / static_cast<float>(Area);
				const float MeanSq = static_cast<float>(LocalSq) / static_cast<float>(Area);
				const float Std = FMath::Sqrt(FMath::Max(0.0f, MeanSq - Mean * Mean));
				const float Value = static_cast<float>(Gray[Y * Out.W + X]);

				// 墨判据（三个条件都用「局部」，没有任何整帧绝对亮度门槛）：
				//   1) 比邻域均值暗出一个局部标准差以上 → 是笔画，不是平坦纸面；
				//   2) 比邻域均值暗出 max(10 级, 15%) → 比值判据，曝光怎么变都不影响；
				//   3) 被亮区夹住（横或竖两侧都比自己亮）→ 排除纸边/桌边这种「单向台阶」：
				//      台阶的另一侧是连续暗区，而笔画两侧都是纸。
				const float InkScore = (Mean - Value) / FMath::Max(Std, kInkLocalStdFloor);
				const float MinDrop = FMath::Max(kInkMinDropGray, kInkMinDropRatio * Mean);
				const int32 Probe = FMath::Max(2, Radius);
				auto IsBrighter = [&](int32 PX, int32 PY) -> bool
				{
					if (PX < RoiX0 || PX >= RoiX1 || PY < RoiY0 || PY >= RoiY1)
					{
						return false;
					}
					return static_cast<float>(Gray[PY * Out.W + PX]) > Value + MinDrop;
				};
				const bool bSandwiched =
					(IsBrighter(X - Probe, Y) && IsBrighter(X + Probe, Y))
					|| (IsBrighter(X, Y - Probe) && IsBrighter(X, Y + Probe));

				if (InkScore >= kInkScoreThreshold && (Mean - Value) >= MinDrop && bSandwiched)
				{
					Binary[Y * Out.W + X] = 1;
				}
			}
		}

		// ---------- 软掩膜 + 墨迹点 ----------
		Out.Soft.SetNumUninitialized(Out.W * Out.H);
		Out.InkIdx.Reset();
		for (int32 I = 0; I < Binary.Num(); ++I)
		{
			Out.Soft[I] = Binary[I] ? 1.0f : 0.0f;
			if (Binary[I])
			{
				Out.InkIdx.Add(I);
			}
		}
		BoxBlurSoft(Out.Soft, Out.W, Out.H, 2);

		return true;
	}

	/**
	 * A2：从一帧的全部墨点里挑出「最像字」的一块，并给出 0~1 的字迹性分数。
	 *
	 * 为什么必须挑：墨判据是局部的（比邻域暗），所以地砖缝、木桌纹理、键盘缝都会被判成墨。
	 * 对全部墨点求凸包，凸包等于整幅画面（真机实测解出 91×71 cm，比视场还大）。
	 *
	 * 三步：
	 *   1) 墨点密度峰（8 工作像素一格、3×3 求和）：写字处的墨最密；
	 *   2) 只保留峰周围「短边 20%」窗口内的墨点（一块字不会占满画面，也不该小到被切）；
	 *   3) 对这块打分（四项加权）：填充率、长宽比、物理尺寸、连通块数。
	 *      缝/木纹：连通块极少且极扁；实心色块：填充率过高；噪点：连通块爆炸。
	 *
	 * MinScore <= 0 时只挑不筛（用来关掉 A2 做 A/B 对比）。
	 * 返回 false = 没有可用的块（OutDetail 里是原因）。
	 */
	bool SelectGlyphCluster(const FWorkMask& Mask, float MmPerWorkPx, float MinScore,
		TArray<int32>& OutInkIdx, FString& OutDetail)
	{
		OutInkIdx.Reset();
		OutDetail.Empty();

		const int32 W = Mask.W;
		const int32 H = Mask.H;
		if (W < 16 || H < 16 || Mask.InkIdx.Num() < 60)
		{
			OutDetail = FString::Printf(TEXT("墨点太少（%d）"), Mask.InkIdx.Num());
			return false;
		}

		// ---------- 1) 密度峰 ----------
		constexpr int32 kCellPx = 8;
		const int32 GridW = FMath::Max(1, W / kCellPx);
		const int32 GridH = FMath::Max(1, H / kCellPx);
		TArray<int32> CellCount;
		CellCount.SetNumZeroed(GridW * GridH);
		for (int32 Idx : Mask.InkIdx)
		{
			const int32 CX = FMath::Clamp((Idx % W) / kCellPx, 0, GridW - 1);
			const int32 CY = FMath::Clamp((Idx / W) / kCellPx, 0, GridH - 1);
			++CellCount[CY * GridW + CX];
		}

		// 3×3 求和找峰，避免一条粗笔画把票全吸走
		int32 BestCell = 0;
		int32 BestScore = 0;
		for (int32 CY = 0; CY < GridH; ++CY)
		{
			for (int32 CX = 0; CX < GridW; ++CX)
			{
				int32 Score = 0;
				for (int32 DY = -1; DY <= 1; ++DY)
				{
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						const int32 NX = CX + DX;
						const int32 NY = CY + DY;
						if (NX >= 0 && NX < GridW && NY >= 0 && NY < GridH)
						{
							Score += CellCount[NY * GridW + NX];
						}
					}
				}
				if (Score > BestScore)
				{
					BestScore = Score;
					BestCell = CY * GridW + CX;
				}
			}
		}

		const float CenterX = (static_cast<float>(BestCell % GridW) + 0.5f) * kCellPx;
		const float CenterY = (static_cast<float>(BestCell / GridW) + 0.5f) * kCellPx;
		const float Radius = FMath::Max(8.0f,
			0.20f * FMath::Min(static_cast<float>(W), static_cast<float>(H)));
		const float RadiusSq = Radius * Radius;

		// ---------- 2) 窗口内的墨点 ----------
		int32 MinX = W;
		int32 MaxX = -1;
		int32 MinY = H;
		int32 MaxY = -1;
		for (int32 Idx : Mask.InkIdx)
		{
			const int32 PX = Idx % W;
			const int32 PY = Idx / W;
			const float DX = static_cast<float>(PX) + 0.5f - CenterX;
			const float DY = static_cast<float>(PY) + 0.5f - CenterY;
			if (DX * DX + DY * DY > RadiusSq)
			{
				continue;
			}
			OutInkIdx.Add(Idx);
			MinX = FMath::Min(MinX, PX);
			MaxX = FMath::Max(MaxX, PX);
			MinY = FMath::Min(MinY, PY);
			MaxY = FMath::Max(MaxY, PY);
		}

		if (OutInkIdx.Num() < 60 || MaxX <= MinX || MaxY <= MinY)
		{
			OutDetail = FString::Printf(TEXT("窗口内墨点太少（%d）"), OutInkIdx.Num());
			OutInkIdx.Reset();
			return false;
		}

		// ---------- 3) 字迹性打分 ----------
		const float BoxW = static_cast<float>(MaxX - MinX + 1);
		const float BoxH = static_cast<float>(MaxY - MinY + 1);
		const float Fill = static_cast<float>(OutInkIdx.Num()) / FMath::Max(1.0f, BoxW * BoxH);
		const float Aspect = FMath::Max(BoxW, BoxH) / FMath::Max(1.0f, FMath::Min(BoxW, BoxH));

		// 连通块数（8 邻域）：字有若干笔，缝/木纹通常是一条长的
		TArray<uint8> Mark;
		Mark.SetNumZeroed(W * H);
		for (int32 Idx : OutInkIdx)
		{
			Mark[Idx] = 1;
		}
		int32 Components = 0;
		TArray<int32> Stack;
		for (int32 Idx : OutInkIdx)
		{
			if (Mark[Idx] != 1)
			{
				continue;
			}
			++Components;
			Stack.Reset();
			Stack.Add(Idx);
			Mark[Idx] = 2;
			while (Stack.Num() > 0)
			{
				const int32 Cur = Stack.Pop();
				const int32 CX = Cur % W;
				const int32 CY = Cur / W;
				for (int32 DY = -1; DY <= 1; ++DY)
				{
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						const int32 NX = CX + DX;
						const int32 NY = CY + DY;
						if (NX < 0 || NX >= W || NY < 0 || NY >= H)
						{
							continue;
						}
						const int32 NIdx = NY * W + NX;
						if (Mark[NIdx] != 1)
						{
							continue;
						}
						Mark[NIdx] = 2;
						Stack.Add(NIdx);
					}
				}
			}
		}

		const float SizeWCm = BoxW * MmPerWorkPx * 0.1f;
		const float SizeHCm = BoxH * MmPerWorkPx * 0.1f;

		/** 平台函数：理想区间内 1，向硬边界线性衰减，硬边界外 0 */
		auto Plateau = [](float V, float SoftLo, float SoftHi, float HardLo, float HardHi) -> float
		{
			if (V < HardLo || V > HardHi)
			{
				return 0.0f;
			}
			if (V >= SoftLo && V <= SoftHi)
			{
				return 1.0f;
			}
			return V < SoftLo
				? (V - HardLo) / FMath::Max(1e-3f, SoftLo - HardLo)
				: (HardHi - V) / FMath::Max(1e-3f, HardHi - SoftHi);
		};

		// 填充率：字迹一般 5%~45%；缝/木纹 <2%，实心色块 >80%
		const float FillScore = Plateau(Fill, 0.05f, 0.45f, 0.005f, 0.90f);
		// 长宽比：单字/一行字一般 1:1 ~ 4:1
		const float AspectScore = Plateau(Aspect, 1.0f, 4.0f, 1.0f, 9.0f);
		// 物理尺寸：写字块单边 3~30 cm
		const float SizeScore = Plateau(SizeWCm, 3.0f, 30.0f, 1.0f, 45.0f)
			* Plateau(SizeHCm, 3.0f, 30.0f, 1.0f, 45.0f);
		// 连通块数：3~30 笔；只有 1 个往往是缝，>80 是噪点
		const float ComponentScore = Plateau(static_cast<float>(Components), 3.0f, 30.0f, 1.0f, 80.0f);

		const float Score = 0.30f * FillScore + 0.20f * AspectScore
			+ 0.20f * SizeScore + 0.30f * ComponentScore;

		OutDetail = FString::Printf(
			TEXT("墨点 %d，填充 %.2f，长宽比 %.2f，尺寸 %.1f×%.1f cm，连通 %d，分 %.2f"),
			OutInkIdx.Num(), Fill, Aspect, SizeWCm, SizeHCm, Components, Score);

		if (MinScore > 0.0f && Score < MinScore)
		{
			OutInkIdx.Reset();
			return false;
		}
		return true;
	}

	/** 匹配上下文：左右掩膜 + 相对位姿（把左相机系的点变到右相机系） */
	struct FMatchCtx
	{
		const FWorkMask* L = nullptr;
		const FWorkMask* R = nullptr;
		FCamModel CamL;
		FCamModel CamR;
		FQuat QRelInv = FQuat::Identity;
		FVector TRel = FVector::ZeroVector;
	};

	struct FMatchStats
	{
		float Score = 0.0f;
		float Coverage = 0.0f;
		double NCC = 0.0;
		int32 Samples = 0;
	};

	/**
	 * 给定平面（单位法线 N，沿 N 的距离 D，单位厘米），把左图墨迹投到右图，
	 * 算 NCC 与覆盖率。只在左图墨迹点上采样，速度主要花在右图的双线性取样上。
	 */
	FMatchStats Evaluate(const FMatchCtx& Ctx, const FVector& N, float D)
	{
		double AB = 0.0;
		double AA = 0.0;
		double BB = 0.0;
		double ATotal = 0.0;
		double AValid = 0.0;
		int32 Samples = 0;

		const FWorkMask& L = *Ctx.L;
		const FWorkMask& R = *Ctx.R;

		for (int32 Idx : L.InkIdx)
		{
			const int32 X = Idx % L.W;
			const int32 Y = Idx / L.W;
			const float U = (X + 0.5f) * L.ScaleX;
			const float V = (Y + 0.5f) * L.ScaleY;

			const FVector Dir = Ctx.CamL.RayDir(U, V);
			const float Den = FVector::DotProduct(N, Dir);
			if (FMath::Abs(Den) < 1e-4f)
			{
				continue;
			}
			const float T = D / Den;
			if (T <= 1.0f)
			{
				// 平面跑到相机身后 / 贴到镜头上了
				continue;
			}

			const FVector XLeft = Dir * T;
			const FVector XRight = Ctx.QRelInv.RotateVector(XLeft - Ctx.TRel);
			const FVector2D PixelRight = Ctx.CamR.Project(XRight);

			const float A = L.Soft[Idx];
			++Samples;
			ATotal += A;
			AA += A * A;

			// 越界判断必须用「原图尺寸」：PixelRight 是原图坐标，而 R.W/R.H 是降采样后的工作分辨率
			const float Rw = static_cast<float>(R.W) * R.ScaleX;
			const float Rh = static_cast<float>(R.H) * R.ScaleY;
			if (PixelRight.X < 0.0f || PixelRight.Y < 0.0f
				|| PixelRight.X >= Rw - 1.0f || PixelRight.Y >= Rh - 1.0f)
			{
				// 出界：A 有值但 B 记 0，等于惩罚「只对齐一小块」
				continue;
			}

			// 注意：PixelRight 是「右目原图坐标」，掩膜是降采样后的工作分辨率，取样前必须换算，
			// 否则坐标一超界就全取到 0（之前这里漏了换算，等于永远算不出分数）
			const float BR = SampleSoft(R.Soft, R.W, R.H,
				PixelRight.X / R.ScaleX, PixelRight.Y / R.ScaleY);
			AB += A * BR;
			BB += BR * BR;
			AValid += A;
		}

		FMatchStats Stats;
		Stats.Samples = Samples;
		Stats.Coverage = ATotal > 1e-3 ? static_cast<float>(AValid / ATotal) : 0.0f;
		Stats.NCC = AB / FMath::Sqrt(AA * BB + 1e-6);
		Stats.Score = static_cast<float>(Stats.NCC) * FMath::Sqrt(Stats.Coverage);
		return Stats;
	}

	/** 平面参数（以基准法线 + 两个倾角 + 距离表示，避免「法线≈相机前方」时的病态） */
	struct FPlaneSearch
	{
		FVector Base = FVector(1.0f, 0.0f, 0.0f);
		FVector U1 = FVector(0.0f, 0.0f, 1.0f);
		FVector U2 = FVector(0.0f, 1.0f, 0.0f);
		float Tx = 0.0f;   // 度
		float Ty = 0.0f;   // 度
		float D = 40.0f;   // 厘米

		FVector Normal() const
		{
			const FVector N = Base
				+ U1 * FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(Tx, -60.0f, 60.0f)))
				+ U2 * FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(Ty, -60.0f, 60.0f)));
			return N.GetSafeNormal();
		}
	};

	/** 给基准法线配一对正交扰动轴 */
	void MakeBasis(const FVector& Base, FVector& OutU1, FVector& OutU2)
	{
		const FVector Helper = (FMath::Abs(Base.X) < 0.9f) ? FVector(1.0f, 0.0f, 0.0f) : FVector(0.0f, 0.0f, 1.0f);
		OutU1 = FVector::CrossProduct(Base, Helper).GetSafeNormal();
		OutU2 = FVector::CrossProduct(Base, OutU1).GetSafeNormal();
	}

	/** 在 (Tx, Ty, D) 上做简单模式搜索（坐标轴试探 + 步长减半） */
	void RefinePlane(const FMatchCtx& Ctx, FPlaneSearch& InOut, FMatchStats& InOutStats,
		float StartStepTilt, float StartStepDepth, int32 Rounds)
	{
		float StepTilt = StartStepTilt;
		float StepDepth = StartStepDepth;

		for (int32 Round = 0; Round < Rounds; ++Round)
		{
			auto TryCandidate = [&](float Tx, float Ty, float D)
			{
				FPlaneSearch Cand = InOut;
				Cand.Tx = FMath::Clamp(Tx, -60.0f, 60.0f);
				Cand.Ty = FMath::Clamp(Ty, -60.0f, 60.0f);
				Cand.D = FMath::Clamp(D, 8.0f, 200.0f);
				const FMatchStats Stats = Evaluate(Ctx, Cand.Normal(), Cand.D);
				if (Stats.Score > InOutStats.Score)
				{
					InOut = Cand;
					InOutStats = Stats;
					return true;
				}
				return false;
			};

			bool bImproved = false;
			bImproved |= TryCandidate(InOut.Tx + StepTilt, InOut.Ty, InOut.D);
			bImproved |= TryCandidate(InOut.Tx - StepTilt, InOut.Ty, InOut.D);
			bImproved |= TryCandidate(InOut.Tx, InOut.Ty + StepTilt, InOut.D);
			bImproved |= TryCandidate(InOut.Tx, InOut.Ty - StepTilt, InOut.D);
			bImproved |= TryCandidate(InOut.Tx, InOut.Ty, InOut.D + StepDepth);
			bImproved |= TryCandidate(InOut.Tx, InOut.Ty, InOut.D - StepDepth);

			if (!bImproved)
			{
				StepTilt *= 0.5f;
				StepDepth *= 0.5f;
			}
		}
	}

	/**
	 * 在采集区域里找「最亮且连成一片」的那块区域，当作纸面，返回它外扩一点后的 UV 框。
	 * 只做兜底：采集框接近整幅画面时（摇杆没送达 / 没调框）才用，
	 * 因为整幅画面里桌面、键盘、背景的纹理都会被当成墨迹，对齐会解出「纸面几十米」的假结果。
	 */
	bool DetectPaperBox(const FCalliStereoEyeFrame& Frame, const FVector2D& InMin, const FVector2D& InMax,
		FVector2D& OutMin, FVector2D& OutMax)
	{
		constexpr int32 kLongSide = 160;

		const int32 Scale = FMath::Max(1, FMath::RoundToInt(
			static_cast<float>(FMath::Max(Frame.Width, Frame.Height)) / static_cast<float>(kLongSide)));
		const int32 W = Frame.Width / Scale;
		const int32 H = Frame.Height / Scale;
		if (W < 16 || H < 16)
		{
			return false;
		}

		// ---------- 灰度（块平均降采样） ----------
		TArray<uint8> Gray;
		Gray.SetNumUninitialized(W * H);
		for (int32 Y = 0; Y < H; ++Y)
		{
			const int32 SrcY0 = Y * Scale;
			const int32 SrcY1 = FMath::Min(Frame.Height, SrcY0 + Scale);
			for (int32 X = 0; X < W; ++X)
			{
				const int32 SrcX0 = X * Scale;
				const int32 SrcX1 = FMath::Min(Frame.Width, SrcX0 + Scale);
				int32 Sum = 0;
				int32 Count = 0;
				for (int32 SY = SrcY0; SY < SrcY1; ++SY)
				{
					const int32 Row = SY * Frame.Width;
					for (int32 SX = SrcX0; SX < SrcX1; ++SX)
					{
						const FColor& C = Frame.Pixels[Row + SX];
						Sum += (3 * C.R + 6 * C.G + C.B) / 10;
						++Count;
					}
				}
				Gray[Y * W + X] = static_cast<uint8>(Count > 0 ? (Sum / Count) : 0);
			}
		}

		// ---------- 采集区域（整型范围） ----------
		const int32 RoiX0 = FMath::Clamp(FMath::FloorToInt(InMin.X * W), 0, W - 1);
		const int32 RoiY0 = FMath::Clamp(FMath::FloorToInt(InMin.Y * H), 0, H - 1);
		const int32 RoiX1 = FMath::Clamp(FMath::CeilToInt(InMax.X * W), RoiX0 + 1, W);
		const int32 RoiY1 = FMath::Clamp(FMath::CeilToInt(InMax.Y * H), RoiY0 + 1, H);
		const int32 RoiW = RoiX1 - RoiX0;
		const int32 RoiH = RoiY1 - RoiY0;
		if (RoiW < 8 || RoiH < 8)
		{
			return false;
		}

		// ---------- 纸面亮度：区域 90 分位（纸一般是画面里最亮的一块） ----------
		TArray<uint8> Values;
		Values.Reserve(RoiW * RoiH);
		for (int32 Y = RoiY0; Y < RoiY1; ++Y)
		{
			for (int32 X = RoiX0; X < RoiX1; ++X)
			{
				Values.Add(Gray[Y * W + X]);
			}
		}
		Algo::Sort(Values);
		const float Level = static_cast<float>(Values[FMath::Clamp(
			FMath::FloorToInt(0.90f * (Values.Num() - 1)), 0, Values.Num() - 1)]);
		const uint8 Threshold = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(0.62f * Level), 30, 235));

		// ---------- 二值化（ROI 外一律算背景） ----------
		TArray<uint8> Binary;
		Binary.SetNumZeroed(W * H);
		for (int32 Y = RoiY0; Y < RoiY1; ++Y)
		{
			for (int32 X = RoiX0; X < RoiX1; ++X)
			{
				Binary[Y * W + X] = Gray[Y * W + X] >= Threshold ? 1 : 0;
			}
		}

		// ---------- 最大 4 邻域连通域 ----------
		TArray<uint8> Visited;
		Visited.SetNumZeroed(W * H);
		TArray<int32> Stack;
		int32 BestArea = 0;
		int32 BestX0 = 0, BestX1 = 0, BestY0 = 0, BestY1 = 0;
		for (int32 StartY = RoiY0; StartY < RoiY1; ++StartY)
		{
			for (int32 StartX = RoiX0; StartX < RoiX1; ++StartX)
			{
				const int32 StartIdx = StartY * W + StartX;
				if (!Binary[StartIdx] || Visited[StartIdx])
				{
					continue;
				}

				int32 Area = 0;
				int32 MinX = StartX, MaxX = StartX, MinY = StartY, MaxY = StartY;
				Stack.Reset();
				Stack.Push(StartIdx);
				Visited[StartIdx] = 1;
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

					auto TryPush = [&](int32 NX, int32 NY)
					{
						if (NX < RoiX0 || NX >= RoiX1 || NY < RoiY0 || NY >= RoiY1)
						{
							return;
						}
						const int32 NIdx = NY * W + NX;
						if (Binary[NIdx] && !Visited[NIdx])
						{
							Visited[NIdx] = 1;
							Stack.Push(NIdx);
						}
					};
					TryPush(X - 1, Y);
					TryPush(X + 1, Y);
					TryPush(X, Y - 1);
					TryPush(X, Y + 1);
				}

				if (Area > BestArea)
				{
					BestArea = Area;
					BestX0 = MinX; BestX1 = MaxX;
					BestY0 = MinY; BestY1 = MaxY;
				}
			}
		}

		// 最大块至少占采集区域 6%，否则说明画面里没有明确的「一块亮纸」
		if (BestArea < FMath::RoundToInt(0.06f * static_cast<float>(RoiW * RoiH)))
		{
			return false;
		}

		// ---------- 外扩 12%（把纸边、纸上边缘的墨迹都包进来） ----------
		const int32 BoxW = BestX1 - BestX0 + 1;
		const int32 BoxH = BestY1 - BestY0 + 1;
		const int32 PadX = FMath::Max(2, FMath::RoundToInt(0.12f * static_cast<float>(BoxW)));
		const int32 PadY = FMath::Max(2, FMath::RoundToInt(0.12f * static_cast<float>(BoxH)));
		const int32 NewX0 = FMath::Clamp(BestX0 - PadX, 0, W - 1);
		const int32 NewY0 = FMath::Clamp(BestY0 - PadY, 0, H - 1);
		const int32 NewX1 = FMath::Clamp(BestX1 + PadX + 1, NewX0 + 1, W);
		const int32 NewY1 = FMath::Clamp(BestY1 + PadY + 1, NewY0 + 1, H);

		// 收紧后的框不能缩得太小（各轴至少保留原采集区域 20%），否则等于把纸裁掉了
		if ((NewX1 - NewX0) < FMath::RoundToInt(0.20f * static_cast<float>(RoiW))
			|| (NewY1 - NewY0) < FMath::RoundToInt(0.20f * static_cast<float>(RoiH)))
		{
			return false;
		}

		OutMin = FVector2D(
			FMath::Max(InMin.X, static_cast<float>(NewX0) / static_cast<float>(W)),
			FMath::Max(InMin.Y, static_cast<float>(NewY0) / static_cast<float>(H)));
		OutMax = FVector2D(
			FMath::Min(InMax.X, static_cast<float>(NewX1) / static_cast<float>(W)),
			FMath::Min(InMax.Y, static_cast<float>(NewY1) / static_cast<float>(H)));

		return OutMax.X > OutMin.X && OutMax.Y > OutMin.Y;
	}

	/**
	 * 两个整数中心点的 (2*Half+1)² 窗口 NCC（灰度），返回 [-1,1]。
	 * -2 = 窗口越界；-1 = 某一侧完全平坦（纸面没有纹理，NCC 无意义）。
	 */
	float PatchNCC(const TArray<FColor>& P0, int32 W0, int32 H0, int32 Cx0, int32 Cy0,
		const TArray<FColor>& P1, int32 W1, int32 H1, int32 Cx1, int32 Cy1, int32 Half)
	{
		if (Cx0 - Half < 0 || Cy0 - Half < 0 || Cx0 + Half >= W0 || Cy0 + Half >= H0)
		{
			return -2.0f;
		}
		if (Cx1 - Half < 0 || Cy1 - Half < 0 || Cx1 + Half >= W1 || Cy1 + Half >= H1)
		{
			return -2.0f;
		}

		double Sum0 = 0.0, Sum1 = 0.0, Sq0 = 0.0, Sq1 = 0.0, Cross = 0.0;
		int32 Count = 0;
		for (int32 DY = -Half; DY <= Half; ++DY)
		{
			const int32 Row0 = (Cy0 + DY) * W0 + Cx0 - Half;
			const int32 Row1 = (Cy1 + DY) * W1 + Cx1 - Half;
			for (int32 DX = 0; DX < Half * 2 + 1; ++DX)
			{
				const FColor& CA = P0[Row0 + DX];
				const FColor& CB = P1[Row1 + DX];
				const double A = (3.0 * CA.R + 6.0 * CA.G + 1.0 * CA.B) / 10.0;
				const double B = (3.0 * CB.R + 6.0 * CB.G + 1.0 * CB.B) / 10.0;
				Sum0 += A;
				Sum1 += B;
				Sq0 += A * A;
				Sq1 += B * B;
				Cross += A * B;
				++Count;
			}
		}

		const double Mean0 = Sum0 / Count;
		const double Mean1 = Sum1 / Count;
		const double Var0 = Sq0 / Count - Mean0 * Mean0;
		const double Var1 = Sq1 / Count - Mean1 * Mean1;
		const double Cov = Cross / Count - Mean0 * Mean1;
		if (Var0 < 1.0e-4 || Var1 < 1.0e-4)
		{
			return -1.0f;
		}
		return static_cast<float>(Cov / FMath::Sqrt(Var0 * Var1));
	}

	/** 3×3 对称矩阵的 Jacobi 特征分解，取最小特征值对应的特征向量（= 点云法线） */
	bool SmallestEigenVector(const double M[3][3], FVector& OutNormal)
	{
		double A[3][3];
		double V[3][3] = { {1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0} };
		for (int32 R = 0; R < 3; ++R)
		{
			for (int32 C = 0; C < 3; ++C)
			{
				A[R][C] = M[R][C];
			}
		}

		for (int32 Sweep = 0; Sweep < 12; ++Sweep)
		{
			const double Off = FMath::Abs(A[0][1]) + FMath::Abs(A[0][2]) + FMath::Abs(A[1][2]);
			if (Off < 1.0e-14)
			{
				break;
			}

			for (int32 P = 0; P < 2; ++P)
			{
				for (int32 Q = P + 1; Q < 3; ++Q)
				{
					if (FMath::Abs(A[P][Q]) < 1.0e-18)
					{
						continue;
					}
					const double Theta = (A[Q][Q] - A[P][P]) / (2.0 * A[P][Q]);
					const double Sign = (Theta >= 0.0) ? 1.0 : -1.0;
					const double T = Sign / (FMath::Abs(Theta) + FMath::Sqrt(Theta * Theta + 1.0));
					const double Co = 1.0 / FMath::Sqrt(T * T + 1.0);
					const double Si = T * Co;

					A[P][P] -= T * A[P][Q];
					A[Q][Q] += T * A[P][Q];
					A[P][Q] = 0.0;
					A[Q][P] = 0.0;

					for (int32 K = 0; K < 3; ++K)
					{
						if (K != P && K != Q)
						{
							const double AKP = A[K][P];
							const double AKQ = A[K][Q];
							A[K][P] = Co * AKP - Si * AKQ;
							A[P][K] = A[K][P];
							A[K][Q] = Si * AKP + Co * AKQ;
							A[Q][K] = A[K][Q];
						}
						const double VKP = V[K][P];
						const double VKQ = V[K][Q];
						V[K][P] = Co * VKP - Si * VKQ;
						V[K][Q] = Si * VKP + Co * VKQ;
					}
				}
			}
		}

		int32 MinIdx = 0;
		if (A[1][1] < A[MinIdx][MinIdx]) { MinIdx = 1; }
		if (A[2][2] < A[MinIdx][MinIdx]) { MinIdx = 2; }

		OutNormal = FVector(
			static_cast<float>(V[0][MinIdx]),
			static_cast<float>(V[1][MinIdx]),
			static_cast<float>(V[2][MinIdx]));
		return OutNormal.SizeSquared() > 1.0e-8f;
	}

	/** 稠密双目拟合出来的平面（左相机系；法线背离相机，D 为相机到平面的垂直距离 cm） */
	struct FStereoPlaneRefine
	{
		bool bValid = false;
		FVector Normal = FVector(1.0f, 0.0f, 0.0f);
		float PlaneD = 0.0f;
		// 参与拟合的三维点均值（左相机系）：归正法线时的重锚点
		FVector Centroid = FVector::ZeroVector;
		int32 Points = 0;
		float MeanNCC = 0.0f;
		float ResidualCm = 0.0f;
		// 诊断：最优匹配相对「按输入平面投影」的横向偏移（原图像素）与输入平面预测的视差。
		// 两者中位数的比值就是这一帧的尺度偏差：D 真值 ≈ D 输入 × 预测视差 / 实际视差。
		// 正常应该只有零点几 px（搜索窗 ±10 px 的零头）；如果稳定在几 px 以上，
		// 说明投影用的几何（内参 / 相对旋转 / 基线）还有系统性偏差。
		float MedianDeltaPx = 0.0f;
		float MedianDispPx = 0.0f;
	};

	/**
	 * 精度核心：把左目墨迹点逐点在右目里做 NCC 匹配得到视差，三角化成 3D 点，
	 * 再用这些点最小二乘拟合平面。
	 *
	 * 为什么必须加这一步：靠「墨迹掩膜整体相关」解平面，未知量是法线 2 自由度 + 距离，
	 * 真机上同一张纸两次解出 172° 和 177°（差 5°），30cm 处纸边就偏 26mm，达不到 5mm。
	 * 改成用几百个墨迹点的视差直接拟合平面后，法线不再被单个信号的模糊宽度限制，
	 * 精度由「亚像素视差 × 点的数量」决定，纸边误差可进 1~2mm。
	 */
	FStereoPlaneRefine RefinePlaneByStereo(const FCalliStereoEyeFrame& L, const FCalliStereoEyeFrame& R,
		const FCamModel& CamL, const FCamModel& CamR, const FQuat& QRel, const FVector& TRel,
		const FWorkMask& MaskL, const FVector& NIn, float DIn)
	{
		FStereoPlaneRefine Result;
		if (MaskL.InkIdx.Num() < 4)
		{
			return Result;
		}

		const FQuat QRelInv = QRel.Inverse();
		const int32 MaxPoints = 900;
		const int32 Stride = FMath::Max(1, MaskL.InkIdx.Num() / MaxPoints);

		TArray<FVector> Points;
		Points.Reserve(MaxPoints);
		double NccSum = 0.0;
		int32 NccCount = 0;
		TArray<float> Deltas;      // 最优匹配相对预测位置的横向偏移（px）
		TArray<float> Disps;       // 预测视差（px）
		Deltas.Reserve(MaxPoints);
		Disps.Reserve(MaxPoints);

		for (int32 K = 0; K < MaskL.InkIdx.Num(); K += Stride)
		{
			// 工作分辨率下标 → 原图像素坐标
			const int32 Idx = MaskL.InkIdx[K];
			const float U = (static_cast<float>(Idx % MaskL.W) + 0.5f) * MaskL.ScaleX;
			const float V = (static_cast<float>(Idx / MaskL.W) + 0.5f) * MaskL.ScaleY;

			const FVector DirL = CamL.RayDir(U, V);
			const float Den = FVector::DotProduct(NIn, DirL);
			if (Den < 1.0e-3f)
			{
				continue;
			}
			const float TFromPlane = DIn / Den;
			if (TFromPlane < 10.0f || TFromPlane > 150.0f)
			{
				continue;
			}

			// 用当前平面把该点投到右目，作为搜索初值。
			// 这里是「左目系 → 右目系」，所以用 QRel 的逆（QRel = RotL⁻¹·RotR，方向是右→左）。
			const FVector XCam = DirL * TFromPlane;
			const FVector2D Proj = CamR.Project(QRelInv.RotateVector(XCam - TRel));
			if (Proj.X < 12.0f || Proj.Y < 12.0f || Proj.X >= R.Width - 12.0f || Proj.Y >= R.Height - 12.0f)
			{
				continue;
			}

			const int32 Cx0 = FMath::RoundToInt(U);
			const int32 Cy0 = FMath::RoundToInt(V);
			if (Cx0 < 5 || Cy0 < 5 || Cx0 >= L.Width - 5 || Cy0 >= L.Height - 5)
			{
				continue;
			}
			const int32 BaseX = FMath::RoundToInt(Proj.X);
			const int32 BaseY = FMath::RoundToInt(Proj.Y);

			// 搜索窗固定 ±10 px（横向）/ ±2 px（纵向）。
			// 试过按视差比例放大到 ±25%（上限 48 px），真机结果反而更差：
			// 7×7 的墨迹 patch 在中文笔画上到处都能找到「相似的横竖撇」，
			// 放大窗后 NCC 0.79~0.92 却错 2.5~6 cm、法线夹角 16~27°，19/19 帧被质量门控拒掉。
			// 初值本身是稠密视差平面投出来的，内参修正后误差只有几个百分点，±10 px 足够覆盖。
			float BestNCC = -2.0f;
			int32 BestX = BaseX;
			int32 BestY = BaseY;
			for (int32 DY = -2; DY <= 2; ++DY)
			{
				for (int32 DX = -10; DX <= 10; ++DX)
				{
					const float NCC = PatchNCC(L.Pixels, L.Width, L.Height, Cx0, Cy0,
						R.Pixels, R.Width, R.Height, BaseX + DX, BaseY + DY, 3);
					if (NCC > BestNCC)
					{
						BestNCC = NCC;
						BestX = BaseX + DX;
						BestY = BaseY + DY;
					}
				}
			}
			if (BestNCC < 0.55f)
			{
				continue;
			}
			Deltas.Add(static_cast<float>(BestX - BaseX));
			Disps.Add(U - static_cast<float>(BaseX));

			// 旋转方向必须是「右目系 → 左目系」= QRel（RotL⁻¹·RotR），不是它的逆。
			// 旧代码这里用了 QRelInv（左目系 → 右目系），等于把右目射线多转了 2 倍相对角：
			// 真机两目相对旋转 0.60°（来自每只眼的 LensOffsetOrientation），用逆矩阵时
			// 三角化深度会系统偏深 —— 实测 5.9%(20 cm) / 6.7%(23 cm) / 11.5%(40 cm)，
			// 正好是真机「准星/矩形框比纸低 1~2 cm、贴墙时陷进墙里、字迹对不准」的残余量，
			// 而且越远偏得越多，所以固定偏移补不了，只能在这里修正。
			const FVector DirR = CamR.RayDir(static_cast<float>(BestX), static_cast<float>(BestY));
			const FVector DirRinL = QRel.RotateVector(DirR);
			const float AA = static_cast<float>(DirL.SizeSquared());
			const float AB = static_cast<float>(FVector::DotProduct(DirL, DirRinL));
			const float BB = static_cast<float>(DirRinL.SizeSquared());
			const float AC = static_cast<float>(FVector::DotProduct(DirL, TRel));
			const float BC = static_cast<float>(FVector::DotProduct(DirRinL, TRel));
			const float Den2 = AB * AB - AA * BB;
			if (FMath::Abs(Den2) < 1.0e-9f)
			{
				continue;
			}
			const float S = (AA * BC - AB * AC) / Den2;
			const float TL = (AC + AB * S) / AA;
			if (TL < 10.0f || TL > 150.0f)
			{
				continue;
			}

			const FVector PointL = DirL * TL;
			const FVector Mid = 0.5f * (PointL + (DirRinL * S + TRel));
			if ((PointL - Mid).Size() > 0.8f)
			{
				continue;   // 两条射线对不上（错配）
			}

			Points.Add(PointL);
			NccSum += BestNCC;
			++NccCount;
		}

		// 诊断量：横向偏移用中位数（共模误差），不受个别错配影响
		if (Deltas.Num() > 0)
		{
			Algo::Sort(Deltas);
			Algo::Sort(Disps);
			Result.MedianDeltaPx = Deltas[Deltas.Num() / 2];
			Result.MedianDispPx = Disps[Disps.Num() / 2];
		}

		if (Points.Num() < 60)
		{
			return Result;
		}

		// ---------- 最小二乘拟合平面 ----------
		FVector Centroid = FVector::ZeroVector;
		for (const FVector& P : Points)
		{
			Centroid += P;
		}
		Centroid /= static_cast<float>(Points.Num());

		double Cov[3][3] = { {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0} };
		for (const FVector& P : Points)
		{
			const FVector Diff = P - Centroid;
			for (int32 Row = 0; Row < 3; ++Row)
			{
				for (int32 Col = 0; Col < 3; ++Col)
				{
					Cov[Row][Col] += static_cast<double>(Diff[Row]) * static_cast<double>(Diff[Col]);
				}
			}
		}

		FVector Normal;
		if (!SmallestEigenVector(Cov, Normal))
		{
			return Result;
		}
		Normal.Normalize();

		// 法线必须背离相机（与点的方向一致），否则 T = D/(N·Dir) 会解出负深度
		if (FVector::DotProduct(Normal, Centroid) < 0.0f)
		{
			Normal = -Normal;
		}

		Result.Normal = Normal;
		Result.PlaneD = FVector::DotProduct(Normal, Centroid);
		Result.Centroid = Centroid;
		Result.Points = Points.Num();
		Result.MeanNCC = static_cast<float>(NccSum / FMath::Max(1, NccCount));

		// 残差（点到平面的距离均方根），用来判断点是不是真的共面
		double Sq = 0.0;
		for (const FVector& P : Points)
		{
			const double Dist = static_cast<double>(FVector::DotProduct(P - Centroid, Normal));
			Sq += Dist * Dist;
		}
		Result.ResidualCm = static_cast<float>(FMath::Sqrt(Sq / static_cast<double>(Points.Num())));
		Result.bValid = Result.PlaneD > 10.0f && Result.ResidualCm <= 1.5f;
		return Result;
	}

	// ==========================================================================
	// 角点双目平面求解（主路径）
	//
	// 离线复算结论（真机 5 帧）：掩膜整体相关解出的法线帧间差 3~25°，纸边偏 1~3 cm；
	// 改成「角点 NCC 匹配 + 视差三角化 + 3 点 RANSAC 平面」后帧间差 0.5~1.8°、
	// 平面残差 0.12~0.2 cm，世界系下 5 帧解出的纸面几乎重合。
	// 所以姿态一律先走这条，掩膜解只在角点不足时兜底。
	// ==========================================================================

	/** 局部对比度归一化后的工作分辨率灰度图（均值≈0、标准差≈1，抵消左右目曝光差） */
	struct FNormGray
	{
		int32 W = 0;
		int32 H = 0;
		float ScaleX = 1.0f;   // 原图像素 / 工作像素
		float ScaleY = 1.0f;
		TArray<float> Data;

		float At(int32 X, int32 Y) const
		{
			return Data[Y * W + X];
		}
	};

	/** 全分辨率灰度 → 局部均值/标准差归一化 → 块平均到工作分辨率 */
	bool BuildNormGray(const FCalliStereoEyeFrame& Src, int32 LongSide, FNormGray& Out)
	{
		const int32 Scale = FMath::Max(1, FMath::RoundToInt(
			static_cast<float>(FMath::Max(Src.Width, Src.Height)) / static_cast<float>(LongSide)));
		const int32 FullW = Src.Width;
		const int32 FullH = Src.Height;

		Out.W = FullW / Scale;
		Out.H = FullH / Scale;
		if (Out.W < 32 || Out.H < 32)
		{
			return false;
		}
		Out.ScaleX = static_cast<float>(FullW) / static_cast<float>(Out.W);
		Out.ScaleY = static_cast<float>(FullH) / static_cast<float>(Out.H);

		TArray<uint8> Gray;
		Gray.SetNumUninitialized(FullW * FullH);
		for (int32 I = 0; I < Gray.Num(); ++I)
		{
			const FColor& C = Src.Pixels[I];
			Gray[I] = static_cast<uint8>((3 * static_cast<int32>(C.R) + 6 * static_cast<int32>(C.G)
				+ static_cast<int32>(C.B)) / 10);
		}

		// 积分图：局部均值 + 局部标准差（窗口 9×9）
		const int32 Stride = FullW + 1;
		TArray<int64> SumI;
		SumI.SetNumZeroed(Stride * (FullH + 1));
		TArray<int64> SqI;
		SqI.SetNumZeroed(Stride * (FullH + 1));
		for (int32 Y = 0; Y < FullH; ++Y)
		{
			int64 RowSum = 0;
			int64 RowSq = 0;
			for (int32 X = 0; X < FullW; ++X)
			{
				const int32 Value = Gray[Y * FullW + X];
				RowSum += Value;
				RowSq += static_cast<int64>(Value) * Value;
				SumI[(Y + 1) * Stride + (X + 1)] = SumI[Y * Stride + (X + 1)] + RowSum;
				SqI[(Y + 1) * Stride + (X + 1)] = SqI[Y * Stride + (X + 1)] + RowSq;
			}
		}

		const int32 Radius = 4;
		TArray<float> Norm;
		Norm.SetNumUninitialized(FullW * FullH);
		for (int32 Y = 0; Y < FullH; ++Y)
		{
			const int32 Y0 = FMath::Max(0, Y - Radius);
			const int32 Y1 = FMath::Min(FullH, Y + Radius + 1);
			for (int32 X = 0; X < FullW; ++X)
			{
				const int32 X0 = FMath::Max(0, X - Radius);
				const int32 X1 = FMath::Min(FullW, X + Radius + 1);
				const double Area = static_cast<double>(X1 - X0) * static_cast<double>(Y1 - Y0);
				const int64 Sum = SumI[Y1 * Stride + X1] - SumI[Y0 * Stride + X1]
					- SumI[Y1 * Stride + X0] + SumI[Y0 * Stride + X0];
				const int64 Sq = SqI[Y1 * Stride + X1] - SqI[Y0 * Stride + X1]
					- SqI[Y1 * Stride + X0] + SqI[Y0 * Stride + X0];
				const double Mean = static_cast<double>(Sum) / Area;
				const double Var = FMath::Max(0.0, static_cast<double>(Sq) / Area - Mean * Mean);
				const double Std = FMath::Max(FMath::Sqrt(Var), 3.0);
				Norm[Y * FullW + X] = static_cast<float>((static_cast<double>(Gray[Y * FullW + X]) - Mean) / Std);
			}
		}

		Out.Data.SetNumUninitialized(Out.W * Out.H);
		for (int32 Y = 0; Y < Out.H; ++Y)
		{
			const int32 SY0 = FMath::FloorToInt(static_cast<float>(Y) * Out.ScaleY);
			const int32 SY1 = FMath::Min(FullH, FMath::FloorToInt(static_cast<float>(Y + 1) * Out.ScaleY));
			for (int32 X = 0; X < Out.W; ++X)
			{
				const int32 SX0 = FMath::FloorToInt(static_cast<float>(X) * Out.ScaleX);
				const int32 SX1 = FMath::Min(FullW, FMath::FloorToInt(static_cast<float>(X + 1) * Out.ScaleX));
				double Acc = 0.0;
				int32 Count = 0;
				for (int32 SY = SY0; SY < SY1; ++SY)
				{
					for (int32 SX = SX0; SX < SX1; ++SX)
					{
						Acc += Norm[SY * FullW + SX];
						++Count;
					}
				}
				Out.Data[Y * Out.W + X] = Count > 0 ? static_cast<float>(Acc / Count) : 0.0f;
			}
		}
		return true;
	}

	/** 原始灰度（块平均降采样）工作图：视差 SAD 匹配用。
	 *  不能用局部归一化（BuildNormGray）：归一化会把纸纤维的绝对灰度差抹掉，
	 *  实测归一化后 15×15 窗口的 SAD 极小值不再唯一，匹配成功率从 66% 掉到 20% 以下。 */
	struct FGrayWork
	{
		int32 W = 0;
		int32 H = 0;
		float ScaleX = 1.0f;
		float ScaleY = 1.0f;
		TArray<float> Data;
	};

	bool BuildGrayWork(const FCalliStereoEyeFrame& Src, int32 LongSide, FGrayWork& Out)
	{
		const int32 Scale = FMath::Max(1, FMath::RoundToInt(
			static_cast<float>(FMath::Max(Src.Width, Src.Height)) / static_cast<float>(LongSide)));
		Out.W = Src.Width / Scale;
		Out.H = Src.Height / Scale;
		if (Out.W < 32 || Out.H < 32)
		{
			return false;
		}
		Out.ScaleX = static_cast<float>(Src.Width) / static_cast<float>(Out.W);
		Out.ScaleY = static_cast<float>(Src.Height) / static_cast<float>(Out.H);

		Out.Data.SetNumUninitialized(Out.W * Out.H);
		for (int32 Y = 0; Y < Out.H; ++Y)
		{
			const int32 SY0 = FMath::FloorToInt(static_cast<float>(Y) * Out.ScaleY);
			const int32 SY1 = FMath::Min(Src.Height, FMath::FloorToInt(static_cast<float>(Y + 1) * Out.ScaleY));
			for (int32 X = 0; X < Out.W; ++X)
			{
				const int32 SX0 = FMath::FloorToInt(static_cast<float>(X) * Out.ScaleX);
				const int32 SX1 = FMath::Min(Src.Width, FMath::FloorToInt(static_cast<float>(X + 1) * Out.ScaleX));
				int32 Sum = 0;
				int32 Count = 0;
				for (int32 SY = SY0; SY < SY1; ++SY)
				{
					const int32 Row = SY * Src.Width;
					for (int32 SX = SX0; SX < SX1; ++SX)
					{
						const FColor& C = Src.Pixels[Row + SX];
						Sum += (3 * static_cast<int32>(C.R) + 6 * static_cast<int32>(C.G)
							+ static_cast<int32>(C.B)) / 10;
						++Count;
					}
				}
				Out.Data[Y * Out.W + X] = Count > 0 ? static_cast<float>(Sum) / static_cast<float>(Count) : 0.0f;
			}
		}
		return true;
	}

	struct FCornerSpot
	{
		float U = 0.0f;   // 工作分辨率坐标（像素索引）
		float V = 0.0f;
		float Response = 0.0f;
	};

	/** Shi-Tomasi 角点（5×5 结构张量最小特征值），只在采集区域内找，带最小间距抑制 */
	void DetectCorners(const FNormGray& G, const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV,
		int32 MaxCorners, int32 MinDist, float Quality, TArray<FCornerSpot>& Out)
	{
		Out.Reset();
		const int32 W = G.W;
		const int32 H = G.H;
		const int32 RoiX0 = FMath::Clamp(FMath::FloorToInt(static_cast<float>(RoiMinUV.X) * W), 3, W - 4);
		const int32 RoiY0 = FMath::Clamp(FMath::FloorToInt(static_cast<float>(RoiMinUV.Y) * H), 3, H - 4);
		const int32 RoiX1 = FMath::Clamp(FMath::CeilToInt(static_cast<float>(RoiMaxUV.X) * W), RoiX0 + 2, W - 3);
		const int32 RoiY1 = FMath::Clamp(FMath::CeilToInt(static_cast<float>(RoiMaxUV.Y) * H), RoiY0 + 2, H - 3);

		// 结构张量积分图（5×5 窗口）
		const int32 Stride = W + 1;
		TArray<double> Sxx;
		TArray<double> Sxy;
		TArray<double> Syy;
		Sxx.SetNumZeroed(Stride * (H + 1));
		Sxy.SetNumZeroed(Stride * (H + 1));
		Syy.SetNumZeroed(Stride * (H + 1));
		for (int32 Y = 0; Y < H; ++Y)
		{
			double RowX = 0.0;
			double RowXY = 0.0;
			double RowY = 0.0;
			for (int32 X = 0; X < W; ++X)
			{
				double Gx = 0.0;
				double Gy = 0.0;
				if (X > 0 && X < W - 1 && Y > 0 && Y < H - 1)
				{
					Gx = 0.5 * (G.At(X + 1, Y) - G.At(X - 1, Y));
					Gy = 0.5 * (G.At(X, Y + 1) - G.At(X, Y - 1));
				}
				RowX += Gx * Gx;
				RowXY += Gx * Gy;
				RowY += Gy * Gy;
				Sxx[(Y + 1) * Stride + X + 1] = Sxx[Y * Stride + X + 1] + RowX;
				Sxy[(Y + 1) * Stride + X + 1] = Sxy[Y * Stride + X + 1] + RowXY;
				Syy[(Y + 1) * Stride + X + 1] = Syy[Y * Stride + X + 1] + RowY;
			}
		}

		TArray<float> Resp;
		Resp.SetNumZeroed(W * H);
		float MaxResp = 0.0f;
		for (int32 Y = RoiY0; Y < RoiY1; ++Y)
		{
			for (int32 X = RoiX0; X < RoiX1; ++X)
			{
				const int32 WX0 = FMath::Max(0, X - 2);
				const int32 WX1 = FMath::Min(W, X + 3);
				const int32 WY0 = FMath::Max(0, Y - 2);
				const int32 WY1 = FMath::Min(H, Y + 3);
				const double A = Sxx[WY1 * Stride + WX1] - Sxx[WY0 * Stride + WX1]
					- Sxx[WY1 * Stride + WX0] + Sxx[WY0 * Stride + WX0];
				const double C = Syy[WY1 * Stride + WX1] - Syy[WY0 * Stride + WX1]
					- Syy[WY1 * Stride + WX0] + Syy[WY0 * Stride + WX0];
				const double B = Sxy[WY1 * Stride + WX1] - Sxy[WY0 * Stride + WX1]
					- Sxy[WY1 * Stride + WX0] + Sxy[WY0 * Stride + WX0];
				const double HalfDiff = 0.5 * (A - C);
				const double Value = 0.5 * (A + C) - FMath::Sqrt(HalfDiff * HalfDiff + B * B);
				Resp[Y * W + X] = static_cast<float>(FMath::Max(0.0, Value));
				MaxResp = FMath::Max(MaxResp, Resp[Y * W + X]);
			}
		}
		if (MaxResp <= 1.0e-6f)
		{
			return;
		}
		const float Threshold = Quality * MaxResp;

		TArray<FCornerSpot> Candidates;
		for (int32 Y = RoiY0 + 1; Y < RoiY1 - 1; ++Y)
		{
			for (int32 X = RoiX0 + 1; X < RoiX1 - 1; ++X)
			{
				const float R0 = Resp[Y * W + X];
				if (R0 < Threshold)
				{
					continue;
				}
				bool bLocalMax = true;
				for (int32 DY = -1; DY <= 1 && bLocalMax; ++DY)
				{
					for (int32 DX = -1; DX <= 1; ++DX)
					{
						if (DX == 0 && DY == 0)
						{
							continue;
						}
						if (Resp[(Y + DY) * W + (X + DX)] > R0)
						{
							bLocalMax = false;
							break;
						}
					}
				}
				if (!bLocalMax)
				{
					continue;
				}
				FCornerSpot Spot;
				Spot.U = static_cast<float>(X);
				Spot.V = static_cast<float>(Y);
				Spot.Response = R0;
				Candidates.Add(Spot);
			}
		}
		Candidates.Sort([](const FCornerSpot& A, const FCornerSpot& B)
		{
			return A.Response > B.Response;
		});

		TArray<uint8> Blocked;
		Blocked.SetNumZeroed(W * H);
		for (const FCornerSpot& Spot : Candidates)
		{
			const int32 X = static_cast<int32>(Spot.U);
			const int32 Y = static_cast<int32>(Spot.V);
			if (Blocked[Y * W + X])
			{
				continue;
			}
			Out.Add(Spot);
			for (int32 DY = -MinDist; DY <= MinDist; ++DY)
			{
				for (int32 DX = -MinDist; DX <= MinDist; ++DX)
				{
					const int32 BX = X + DX;
					const int32 BY = Y + DY;
					if (BX >= 0 && BY >= 0 && BX < W && BY < H)
					{
						Blocked[BY * W + BX] = 1;
					}
				}
			}
			if (Out.Num() >= MaxCorners)
			{
				break;
			}
		}
	}

	/** 方形窗口归一化互相关（两端都太平坦时返回 -2） */
	float NormPatchNCC(const FNormGray& A, int32 Ax, int32 Ay, const FNormGray& B, int32 Bx, int32 By, int32 Half)
	{
		double SA = 0.0;
		double SB = 0.0;
		double SAA = 0.0;
		double SBB = 0.0;
		double SAB = 0.0;
		for (int32 DY = -Half; DY <= Half; ++DY)
		{
			for (int32 DX = -Half; DX <= Half; ++DX)
			{
				const double a = A.Data[(Ay + DY) * A.W + (Ax + DX)];
				const double b = B.Data[(By + DY) * B.W + (Bx + DX)];
				SA += a;
				SB += b;
				SAA += a * a;
				SBB += b * b;
				SAB += a * b;
			}
		}
		const double Count = static_cast<double>((2 * Half + 1) * (2 * Half + 1));
		const double Va = SAA - SA * SA / Count;
		const double Vb = SBB - SB * SB / Count;
		if (Va < 0.3 || Vb < 0.3)
		{
			return -2.0f;
		}
		return static_cast<float>((SAB - SA * SB / Count) / FMath::Sqrt(Va * Vb));
	}

	struct FCornerPlaneFit
	{
		bool bValid = false;
		FVector Normal = FVector(1.0f, 0.0f, 0.0f);
		float PlaneD = 0.0f;
		// RANSAC 内点的三维均值（左相机系）。它是「实际量到的纸面点」的中心，
		// 比「采集框中心射线∩平面」更接近纸的真实位置：法线归正绕它旋转，纸才不会被挪走。
		FVector Centroid = FVector::ZeroVector;
		int32 Corners = 0;
		int32 Matched = 0;
		int32 Triangulated = 0;
		int32 Inliers = 0;
		float ResidualCm = 99.0f;
		float MeanNCC = 0.0f;
	};

	/** 两条射线三角化（左相机系），OutGap 是两条射线最近点距离（cm），大 = 错配 */
	bool TriangulatePoint(const FVector& DirL, const FVector& DirRinL, const FVector& TRel,
		FVector& OutPoint, double& OutDepth, double& OutGap)
	{
		const double AA = DirL.SizeSquared();
		const double AB = FVector::DotProduct(DirL, DirRinL);
		const double BB = DirRinL.SizeSquared();
		const double AC = FVector::DotProduct(DirL, TRel);
		const double BC = FVector::DotProduct(DirRinL, TRel);
		const double Den = AB * AB - AA * BB;
		if (FMath::Abs(Den) < 1.0e-9)
		{
			return false;
		}
		const double S = (AA * BC - AB * AC) / Den;
		const double TL = (AC + AB * S) / AA;
		OutPoint = DirL * TL;
		OutDepth = TL;
		OutGap = (OutPoint - (DirRinL * S + TRel)).Size();
		return TL > 0.0;
	}

	/** 3 点 RANSAC 拟合平面（左相机系），内点重拟合后出法线 */
	bool RansacPlane(const TArray<FVector>& Points, double ThresholdCm, int32 Iterations,
		FVector& OutNormal, float& OutPlaneD, int32& OutInliers, float& OutResidualCm)
	{
		OutInliers = 0;
		OutResidualCm = 99.0f;
		if (Points.Num() < 10)
		{
			return false;
		}

		FRandomStream Rng(20161108);
		TArray<uint8> Mask;
		Mask.SetNumZeroed(Points.Num());
		TArray<uint8> BestMask;
		BestMask.SetNumZeroed(Points.Num());
		int32 BestCount = 0;

		for (int32 It = 0; It < Iterations; ++It)
		{
			const int32 I0 = Rng.RandRange(0, Points.Num() - 1);
			const int32 I1 = Rng.RandRange(0, Points.Num() - 1);
			const int32 I2 = Rng.RandRange(0, Points.Num() - 1);
			const FVector Candidate = FVector::CrossProduct(Points[I1] - Points[I0], Points[I2] - Points[I0]);
			if (Candidate.SizeSquared() < 1.0e-6)
			{
				continue;
			}
			const FVector N = Candidate.GetSafeNormal();
			int32 Count = 0;
			for (int32 K = 0; K < Points.Num(); ++K)
			{
				const bool bInlier = FMath::Abs(FVector::DotProduct(Points[K] - Points[I0], N)) < ThresholdCm;
				Mask[K] = bInlier ? 1 : 0;
				if (bInlier)
				{
					++Count;
				}
			}
			if (Count > BestCount)
			{
				BestCount = Count;
				for (int32 K = 0; K < Points.Num(); ++K)
				{
					BestMask[K] = Mask[K];
				}
			}
		}

		if (BestCount < 10)
		{
			return false;
		}

		FVector Centroid = FVector::ZeroVector;
		for (int32 K = 0; K < Points.Num(); ++K)
		{
			if (BestMask[K])
			{
				Centroid += Points[K];
			}
		}
		Centroid /= static_cast<double>(BestCount);

		double Cov[3][3] = { {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0} };
		for (int32 K = 0; K < Points.Num(); ++K)
		{
			if (!BestMask[K])
			{
				continue;
			}
			const FVector Diff = Points[K] - Centroid;
			for (int32 Row = 0; Row < 3; ++Row)
			{
				for (int32 Col = 0; Col < 3; ++Col)
				{
					Cov[Row][Col] += static_cast<double>(Diff[Row]) * static_cast<double>(Diff[Col]);
				}
			}
		}

		FVector Normal;
		if (!SmallestEigenVector(Cov, Normal))
		{
			return false;
		}
		Normal.Normalize();
		if (FVector::DotProduct(Normal, Centroid) < 0.0f)
		{
			Normal = -Normal;
		}

		double Sq = 0.0;
		for (int32 K = 0; K < Points.Num(); ++K)
		{
			if (!BestMask[K])
			{
				continue;
			}
			const double Dist = FVector::DotProduct(Points[K] - Centroid, Normal);
			Sq += Dist * Dist;
		}

		OutNormal = Normal;
		OutPlaneD = static_cast<float>(FVector::DotProduct(Normal, Centroid));
		OutInliers = BestCount;
		OutResidualCm = static_cast<float>(FMath::Sqrt(Sq / static_cast<double>(BestCount)));
		return true;
	}

	/** 主路径：角点匹配 → 视差三角化 → RANSAC 平面 */
	FCornerPlaneFit FitPlaneByCorners(const FNormGray& GL, const FNormGray& GR,
		const FCamModel& CamL, const FCamModel& CamR, const FQuat& QRel, const FVector& TRel,
		const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV,
		const FCalliPaperSolveOptions& Options)
	{
		FCornerPlaneFit Fit;

		TArray<FCornerSpot> Corners;
		DetectCorners(GL, RoiMinUV, RoiMaxUV, 700, 4, 0.01f, Corners);
		Fit.Corners = Corners.Num();
		if (Corners.Num() < 24)
		{
			return Fit;
		}

		const float FxWork = static_cast<float>(CamL.F.X) / GL.ScaleX;
		const float BaselineCm = static_cast<float>(TRel.Size());
		// 视差搜索范围直接由「原始深度有效区间」换算，不写死 130/12：
		// 本函数下方就是用 MinRawDepthCm/MaxRawDepthCm 过滤三角化点，两处必须同一个区间，
		// 否则相机装得高或纸放得远时，搜索窗口和有效深度对不上，角点会成片丢。
		const int32 DispMin = FMath::Max(1, FMath::RoundToInt(
			FxWork * BaselineCm / FMath::Max(1.0f, Options.MaxRawDepthCm)));
		const int32 DispMax = FMath::RoundToInt(
			FxWork * BaselineCm / FMath::Max(1.0f, Options.MinRawDepthCm));

		constexpr int32 kHalf = 3;
		constexpr float kMinNCC = 0.55f;
		constexpr float kMinRatio = 0.08f;

		TArray<FVector> Points;
		Points.Reserve(Corners.Num());
		double NccSum = 0.0;

		for (const FCornerSpot& Spot : Corners)
		{
			const int32 UX = FMath::RoundToInt(Spot.U);
			const int32 UY = FMath::RoundToInt(Spot.V);
			if (UX < kHalf || UY < kHalf || UX >= GL.W - kHalf || UY >= GL.H - kHalf)
			{
				continue;
			}

			float BestNCC = -2.0f;
			float SecondNCC = -2.0f;
			int32 BestU = UX;
			int32 BestV = UY;
			int32 BestDisp = DispMin;
			int32 BestDY = 0;
			for (int32 DY = -2; DY <= 2; ++DY)
			{
				const int32 VY = UY + DY;
				if (VY < kHalf || VY >= GR.H - kHalf)
				{
					continue;
				}
				for (int32 Disp = DispMin; Disp <= DispMax; ++Disp)
				{
					const int32 VX = UX - Disp;
					if (VX < kHalf || VX >= GR.W - kHalf)
					{
						continue;
					}
					const float NCC = NormPatchNCC(GL, UX, UY, GR, VX, VY, kHalf);
					if (NCC > BestNCC)
					{
						SecondNCC = FMath::Max(SecondNCC, BestNCC);
						BestNCC = NCC;
						BestU = VX;
						BestV = VY;
						BestDisp = Disp;
						BestDY = DY;
					}
					else if (FMath::Abs(Disp - BestDisp) > 3 || FMath::Abs(DY - BestDY) > 1)
					{
						SecondNCC = FMath::Max(SecondNCC, NCC);
					}
				}
			}

			if (BestNCC < kMinNCC || BestNCC - SecondNCC < kMinRatio)
			{
				continue;
			}
			++Fit.Matched;

			const float UL = (Spot.U + 0.5f) * GL.ScaleX;
			const float VL = (Spot.V + 0.5f) * GL.ScaleY;
			const float UR = (static_cast<float>(BestU) + 0.5f) * GR.ScaleX;
			const float VR = (static_cast<float>(BestV) + 0.5f) * GR.ScaleY;

			FVector Point;
			double Depth = 0.0;
			double Gap = 0.0;
			if (!TriangulatePoint(CamL.RayDir(UL, VL),
				QRel.RotateVector(CamR.RayDir(UR, VR)), TRel, Point, Depth, Gap))
			{
				continue;
			}
			if (Depth < Options.MinRawDepthCm || Depth > Options.MaxRawDepthCm || Gap > 0.8)
			{
				continue;
			}
			Points.Add(Point);
			NccSum += BestNCC;
		}

		Fit.Triangulated = Points.Num();
		Fit.MeanNCC = Points.Num() > 0 ? static_cast<float>(NccSum / Points.Num()) : 0.0f;
		if (Points.Num() < 25)
		{
			return Fit;
		}

		FVector Normal;
		float PlaneD = 0.0f;
		int32 Inliers = 0;
		float Residual = 99.0f;
		if (!RansacPlane(Points, 0.3, 2500, Normal, PlaneD, Inliers, Residual))
		{
			return Fit;
		}

		Fit.Normal = Normal;
		Fit.PlaneD = PlaneD;
		Fit.Inliers = Inliers;
		Fit.ResidualCm = Residual;

		// 内点均值：法线归正（扳到水平/竖直）时的重锚点。
		// 用采集框中心的射线求交当锚点时，框一旦比纸大、或者偏到桌面一侧，锚点就不在纸上，
		// 归正把平面绕这个错误的点旋转 → 整张纸的高度被抬降几厘米（准星/框沉到纸面下方）。
		{
			FVector Centroid = FVector::ZeroVector;
			int32 Count = 0;
			for (const FVector& P : Points)
			{
				if (FMath::Abs(static_cast<float>(FVector::DotProduct(P, Normal)) - PlaneD) <= 0.3f)
				{
					Centroid += P;
					++Count;
				}
			}
			if (Count > 0)
			{
				Fit.Centroid = Centroid / static_cast<float>(Count);
			}
		}
		// 内点 20 就够用：真机实测 38/77、23/45 这种解残差都只有 0.15 cm，
		// 门槛定到 40 会把好解误判成失败，退回掩膜相关解反而歪到 20°~34°
			Fit.bValid = Inliers >= 20 && Residual <= 0.35f
				&& PlaneD >= Options.MinPlaneDistanceCm && PlaneD <= Options.MaxPlaneDistanceCm;
		return Fit;
	}

	// ====================================================================
	// 纸面矩形 + 稠密视差平面（2026-11 起的主路径）
	//
	// 离线在真机 5 帧上验证过两件事：
	//   1) 宣纸的 HSV 特征和木桌分得很开（S≈45 vs S≈160），单张图就能把纸的四边形取出来；
	//   2) 纸和桌共面，稠密视差三角化的点云做 RANSAC，平面残差 0.25~0.32 cm、法线与世界下方差 <2.5°。
	// 两者相乘 → 「纸在图里的四角 + 纸所在平面」，射线求交后纸的尺寸/朝向/位置全部封闭。
	// 关键：不再依赖「采集框中心射线」（框拉到整屏时那条射线会指到脚下，面板就跑到身后）。
	// ====================================================================

	/** RGB → HSV（H 0~360，S/V 0~1） */
	void RgbToHsv(uint8 R8, uint8 G8, uint8 B8, float& OutH, float& OutS, float& OutV)
	{
		const float R = static_cast<float>(R8) / 255.0f;
		const float G = static_cast<float>(G8) / 255.0f;
		const float B = static_cast<float>(B8) / 255.0f;
		const float MaxC = FMath::Max3(R, G, B);
		const float MinC = FMath::Min3(R, G, B);
		const float Delta = MaxC - MinC;

		OutV = MaxC;
		OutS = (MaxC > 1.0e-4f) ? (Delta / MaxC) : 0.0f;

		float H = 0.0f;
		if (Delta > 1.0e-4f)
		{
			if (MaxC == R)
			{
				H = 60.0f * FMath::Fmod((G - B) / Delta + 6.0f, 6.0f);
			}
			else if (MaxC == G)
			{
				H = 60.0f * ((B - R) / Delta + 2.0f);
			}
			else
			{
				H = 60.0f * ((R - G) / Delta + 4.0f);
			}
		}
		OutH = H;
	}

	/** 二值形态学（方形结构元，可分离：先横后纵） */
	void MorphBinary(TArray<uint8>& Mask, int32 W, int32 H, int32 Radius, bool bDilate)
	{
		if (Radius <= 0 || W <= 0 || H <= 0)
		{
			return;
		}

		TArray<uint8> Temp;
		Temp.SetNumUninitialized(Mask.Num());

		for (int32 Y = 0; Y < H; ++Y)
		{
			const int32 Row = Y * W;
			for (int32 X = 0; X < W; ++X)
			{
				const int32 X0 = FMath::Max(0, X - Radius);
				const int32 X1 = FMath::Min(W - 1, X + Radius);
				uint8 Value = bDilate ? 0 : 255;
				for (int32 K = X0; K <= X1; ++K)
				{
					Value = bDilate ? FMath::Max(Value, Mask[Row + K]) : FMath::Min(Value, Mask[Row + K]);
				}
				Temp[Row + X] = Value;
			}
		}

		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				const int32 Y0 = FMath::Max(0, Y - Radius);
				const int32 Y1 = FMath::Min(H - 1, Y + Radius);
				uint8 Value = bDilate ? 0 : 255;
				for (int32 K = Y0; K <= Y1; ++K)
				{
					Value = bDilate ? FMath::Max(Value, Temp[K * W + X]) : FMath::Min(Value, Temp[K * W + X]);
				}
				Mask[Y * W + X] = Value;
			}
		}
	}

	/** 纸面在左目图里的四边形（原图像素坐标） */
	struct FPaperQuadImage
	{
		FVector2D Corners[4] = {
			FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector
		};
		float LenA = 0.0f;   // 0→1 / 2→3 两条边的平均像素长度
		float LenB = 0.0f;   // 1→2 / 3→0 两条边的平均像素长度
		FVector2D Center = FVector2D::ZeroVector;
		int32 Pixels = 0;    // 纸掩膜连通域像素数（工作分辨率）
		float V95 = 0.0f;
		float VGate = 0.0f;
		// 纸掩膜的凸包（原图像素坐标）。
		// 注意：图里的最小外接矩形 ≠ 纸上真实矩形——透视投影下矩形的像是一般四边形，
		// 所以这里只导出凸包，由 Solve 反投影到纸面后，在纸面二维坐标里再做最小外接矩形（实测 5 帧边长稳定在 30.5×20.3 cm）。
		TArray<FVector2D> Hull;
		// 硬裁剪多边形（原图像素坐标）：纸掩膜再腐蚀几像素后取的凸包，裁剪线落在纸内侧。
		// Solve 把它投到纸面栅格化，纸外像素填纸面平均色，桌面/键盘就不会被当成墨迹。
		TArray<FVector2D> ClipHull;
		// 纸掩膜用了哪套门限（诊断用；空 = 严格门限就够了）
		FString GateNote;
		// 纸已经把采集框铺满（掩膜触到框边且覆盖率 ≥40%）：这时「纸出框」是用户把框收紧到纸边上的
		// 正常结果，不是失败——直接拿采集框本身当纸面（footprint 路径），且允许出字。
		bool bFillsRoi = false;
		// 纸面平均色（在纸掩膜像素上回采原图得到）。重采样时纸外区域填这个颜色，
		// 而不是填固定纸白——填黑会被当墨、填纯白在暖光下又比纸更亮，都会在纸边上造出假笔画。
		FColor PaperRgb = FColor(245, 245, 245, 255);
	};

	/**
	 * 在左目图里找「亮而低饱和」的最大连通域（宣纸），取它的凸包最小外接矩形当纸。
	 * 离线实测：宣纸 S≈43~58（/255）、V≈127~154；木桌 S≈141~195，用 V>0.72*V95 && S<85 能干净分开。
	 */
	bool BuildPaperQuad(const FCalliStereoEyeFrame& Src, const FVector2D& RoiMinUVIn, const FVector2D& RoiMaxUVIn,
		const FCalliPaperSolveOptions& Options, FPaperQuadImage& Out, FString& OutError)
	{
		const int32 Scale = FMath::Max(1, FMath::RoundToInt(
			static_cast<float>(FMath::Max(Src.Width, Src.Height)) / static_cast<float>(kCoarseLongSide)));
		const int32 W = Src.Width / Scale;
		const int32 H = Src.Height / Scale;
		if (W < 64 || H < 48)
		{
			OutError = FString::Printf(TEXT("工作分辨率太小（%d × %d）"), W, H);
			return false;
		}
		const float ScaleX = static_cast<float>(Src.Width) / static_cast<float>(W);
		const float ScaleY = static_cast<float>(Src.Height) / static_cast<float>(H);

		// 采集框往外扩 20%：框一般正好压在纸边上，纸的外轮廓常常落在框线上
		const float ExpandU = 0.2f * (RoiMaxUVIn.X - RoiMinUVIn.X);
		const float ExpandV = 0.2f * (RoiMaxUVIn.Y - RoiMinUVIn.Y);
		const int32 X0 = FMath::Clamp(FMath::FloorToInt((RoiMinUVIn.X - ExpandU) * W), 0, W - 1);
		const int32 Y0 = FMath::Clamp(FMath::FloorToInt((RoiMinUVIn.Y - ExpandV) * H), 0, H - 1);
		const int32 X1 = FMath::Clamp(FMath::CeilToInt((RoiMaxUVIn.X + ExpandU) * W), X0 + 2, W);
		const int32 Y1 = FMath::Clamp(FMath::CeilToInt((RoiMaxUVIn.Y + ExpandV) * H), Y0 + 2, H);

		// ---------- HSV（块平均降采样到工作分辨率） ----------
		TArray<float> ValArr;
		TArray<float> SatArr;
		ValArr.SetNumUninitialized(W * H);
		SatArr.SetNumUninitialized(W * H);

		for (int32 Y = 0; Y < H; ++Y)
		{
			const int32 SY0 = FMath::FloorToInt(static_cast<float>(Y) * ScaleY);
			const int32 SY1 = FMath::Min(Src.Height, FMath::FloorToInt(static_cast<float>(Y + 1) * ScaleY));
			for (int32 X = 0; X < W; ++X)
			{
				const int32 SX0 = FMath::FloorToInt(static_cast<float>(X) * ScaleX);
				const int32 SX1 = FMath::Min(Src.Width, FMath::FloorToInt(static_cast<float>(X + 1) * ScaleX));
				int32 AccR = 0;
				int32 AccG = 0;
				int32 AccB = 0;
				int32 Count = 0;
				for (int32 SY = SY0; SY < SY1; ++SY)
				{
					const int32 Row = SY * Src.Width;
					for (int32 SX = SX0; SX < SX1; ++SX)
					{
						const FColor& C = Src.Pixels[Row + SX];
						AccR += C.R;
						AccG += C.G;
						AccB += C.B;
						++Count;
					}
				}

				float Hue = 0.0f;
				float Sat = 0.0f;
				float Val = 0.0f;
				if (Count > 0)
				{
					RgbToHsv(static_cast<uint8>(AccR / Count), static_cast<uint8>(AccG / Count),
						static_cast<uint8>(AccB / Count), Hue, Sat, Val);
				}
				ValArr[Y * W + X] = Val;
				SatArr[Y * W + X] = Sat;
			}
		}

		// ---------- 这一帧自己的亮度基准（V 的 95 分位 ≈ 纸面亮度） ----------
		TArray<float> Probe;
		Probe.Reserve(((X1 - X0) * (Y1 - Y0)) / 4 + 16);
		for (int32 Y = Y0; Y < Y1; Y += 2)
		{
			for (int32 X = X0; X < X1; X += 2)
			{
				Probe.Add(ValArr[Y * W + X]);
			}
		}
		if (Probe.Num() < 64)
		{
			OutError = TEXT("采集区域太小，无法判定纸面亮度");
			return false;
		}
		Algo::Sort(Probe);
		const float V95 = Probe[FMath::Clamp(FMath::FloorToInt(0.95f * (Probe.Num() - 1)), 0, Probe.Num() - 1)];
		Out.V95 = V95;
		if (V95 < 0.30f)
		{
			OutError = FString::Printf(TEXT("画面太暗（亮度 95 分位只有 %.2f），把灯打开或让纸更亮一些"), V95);
			return false;
		}

		const float V75 = Probe[FMath::Clamp(FMath::FloorToInt(0.75f * (Probe.Num() - 1)), 0, Probe.Num() - 1)];

		// 主门限沿用离线实测值（宣纸 S≈0.17~0.23 时最稳）。
		// 放宽门限是为真机暖光准备的：宣纸会被整片染黄（21:54 实测中心像素 R=101 G=82 B=56 → S≈0.45、V≈0.40），
		// 主门限一个像素都认不出（那一次 38 帧全卡在这里，扫描直接不再出字）。
		// 只放宽饱和度、亮度门限保持原样：一起放宽会把暗桌面也收进纸掩膜，框边的桌面纹理又会被当成字。
		const float VGateStrict = 0.72f * V95;
		const float SGateStrict = 85.0f / 255.0f;
		const float VGateRelaxed = VGateStrict;
		const float SGateRelaxed = 0.58f;
		Out.VGate = VGateStrict;

		// ---------- 纸面掩膜（严格 → 放宽）+ 形态学 ----------
		TArray<uint8> Mask;
		Mask.SetNumZeroed(W * H);

		auto FillMask = [&](float VGate, float SGate) -> int32
		{
			int32 Count = 0;
			for (int32 Y = Y0; Y < Y1; ++Y)
			{
				for (int32 X = X0; X < X1; ++X)
				{
					const int32 I = Y * W + X;
					const bool bPaper = ValArr[I] > VGate && ValArr[I] > 0.25f && SatArr[I] < SGate;
					Mask[I] = bPaper ? 1 : 0;
					if (bPaper)
					{
						++Count;
					}
				}
			}
			return Count;
		};

		int32 MaskCount = FillMask(VGateStrict, SGateStrict);
		if (MaskCount < 800)
		{
			MaskCount = FillMask(VGateRelaxed, SGateRelaxed);
			Out.VGate = VGateRelaxed;
			Out.GateNote = FString::Printf(TEXT("放宽纸掩膜门限（V>%.2f S<%.2f）认出 %d 像素"),
				VGateRelaxed, SGateRelaxed, MaskCount);
		}

		MorphBinary(Mask, W, H, 2, false);   // 开：去掉零星亮点
		MorphBinary(Mask, W, H, 7, true);    // 闭：把字、折痕填进纸面

		// ---------- 纸候选：所有够大的连通域 ----------
		// 只取「最大连通域」有个隐患：键盘、桌垫这类亮色物体常常连成比纸还大的连通域，
		// 纸于是被整个丢掉、识别区域跑到桌面上去（这正是「键盘和桌边被 3D 化」的根因）。
		// 这里先收集所有够大的候选，再按「面积大、不贴画面边界、长宽比合理」打分选优。
		TArray<int32> Label;
		Label.SetNumZeroed(W * H);
		TArray<TArray<int32>> AllComponents;
		TArray<int32> BestPixels;   // 选优后的纸候选像素（工作图索引）
		TArray<int32> Stack;
		{
			int32 MinX = W - 1;
			int32 MaxX = 0;
			int32 MinY = H - 1;
			int32 MaxY = 0;

			for (int32 Start = 0; Start < W * H; ++Start)
			{
				if (Mask[Start] == 0 || Label[Start] != 0)
				{
					continue;
				}

				TArray<int32> Component;
				Stack.Reset();
				Stack.Add(Start);
				Label[Start] = 1;
				while (Stack.Num() > 0)
				{
					const int32 I = Stack.Pop();
					Component.Add(I);
					const int32 CX = I % W;
					const int32 CY = I / W;
					if (CX > 0)
					{
						const int32 J = I - 1;
						if (Mask[J] != 0 && Label[J] == 0)
						{
							Label[J] = 1;
							Stack.Add(J);
						}
					}
					if (CX + 1 < W)
					{
						const int32 J = I + 1;
						if (Mask[J] != 0 && Label[J] == 0)
						{
							Label[J] = 1;
							Stack.Add(J);
						}
					}
					if (CY > 0)
					{
						const int32 J = I - W;
						if (Mask[J] != 0 && Label[J] == 0)
						{
							Label[J] = 1;
							Stack.Add(J);
						}
					}
					if (CY + 1 < H)
					{
						const int32 J = I + W;
						if (Mask[J] != 0 && Label[J] == 0)
						{
							Label[J] = 1;
							Stack.Add(J);
						}
					}
				}

				if (Component.Num() >= Options.PaperMinComponentPixels)
				{
					AllComponents.Add(MoveTemp(Component));
				}
			}

			// ---------- 候选打分选优 ----------
			if (AllComponents.Num() > 0)
			{
				int32 BestIdx = 0;
				float BestScore = -1.0f;
				FString CandidateNote;
				for (int32 CI = 0; CI < AllComponents.Num(); ++CI)
				{
					const TArray<int32>& Comp = AllComponents[CI];
					int32 CMinX = W - 1;
					int32 CMaxX = 0;
					int32 CMinY = H - 1;
					int32 CMaxY = 0;
					for (int32 I : Comp)
					{
						const int32 CX = I % W;
						const int32 CY = I / W;
						CMinX = FMath::Min(CMinX, CX);
						CMaxX = FMath::Max(CMaxX, CX);
						CMinY = FMath::Min(CMinY, CY);
						CMaxY = FMath::Max(CMaxY, CY);
					}
					const float BW = static_cast<float>(CMaxX - CMinX + 1);
					const float BH = static_cast<float>(CMaxY - CMinY + 1);
					const float Aspect = (BW > 0.0f && BH > 0.0f)
						? FMath::Max(BW, BH) / FMath::Min(BW, BH)
						: 99.0f;
					// 贴的是画面边界（不是搜索框边界）= 候选被画面切掉了，形状不可信
					const bool bTouchesImageBorder =
						(CMinX <= 1) || (CMaxX >= W - 2) || (CMinY <= 1) || (CMaxY >= H - 2);

					// 纸是「上面有墨」的亮块：桌面、键盘、桌边通常是纯亮块，墨量≈0；
					// 反过来整块都暗说明抓到的不是纸（纸本身是亮的，掩膜才把它连成一块）。
					// 面积占比也要合理：太小 = 只抓到纸的一角，太大 = 把桌面并进来了。
					int32 InkCount = 0;
					for (int32 I : Comp)
					{
						const int32 CX = I % W;
						const int32 CY = I / W;
						const int32 SX = FMath::Clamp(FMath::FloorToInt((static_cast<float>(CX) + 0.5f) * ScaleX),
							0, Src.Width - 1);
						const int32 SY = FMath::Clamp(FMath::FloorToInt((static_cast<float>(CY) + 0.5f) * ScaleY),
							0, Src.Height - 1);
						const FColor& C = Src.Pixels[SY * Src.Width + SX];
						if (FMath::Max3(C.R, C.G, C.B) < V95 * 0.55f * 255.0f)
						{
							++InkCount;
						}
					}
					const float InkRatio = static_cast<float>(InkCount) / static_cast<float>(FMath::Max(1, Comp.Num()));
					const float AreaRatio = static_cast<float>(Comp.Num()) /
						static_cast<float>(FMath::Max(1, W * H));

					float Score = static_cast<float>(Comp.Num());
					if (Options.bPreferInnerComponent)
					{
						if (bTouchesImageBorder)
						{
							Score *= 0.15f;
						}
						if (Aspect > Options.PaperMaxAspect)
						{
							Score *= 0.05f;
						}
						else if (Aspect > 2.5f)
						{
							Score *= 0.70f;
						}
						if (InkRatio < 0.001f || InkRatio > 0.45f)
						{
							Score *= 0.05f;
						}
						if (AreaRatio < 0.02f)
						{
							Score *= 0.10f;
						}
						else if (AreaRatio > 0.80f)
						{
							Score *= 0.20f;
						}
					}

					if (Options.bLogPaperCandidates)
					{
						CandidateNote += FString::Printf(
							TEXT("#%d %dpx %.0f×%.0f 比例%.2f 墨%.1f%% 面积%.1f%%%s 分%.0f；"),
							CI, Comp.Num(), BW, BH, Aspect, InkRatio * 100.0f, AreaRatio * 100.0f,
							bTouchesImageBorder ? TEXT(" 贴边") : TEXT(""), Score);
					}
					if (Score > BestScore)
					{
						BestScore = Score;
						BestIdx = CI;
					}
				}

				if (Options.bLogPaperCandidates && AllComponents.Num() > 1)
				{
					if (!Out.GateNote.IsEmpty())
					{
						Out.GateNote += TEXT("；");
					}
					Out.GateNote += FString::Printf(TEXT("纸候选 %d 个：%s取 #%d"), AllComponents.Num(),
						*CandidateNote, BestIdx);
				}

				BestPixels = MoveTemp(AllComponents[BestIdx]);
			}

			for (int32 I : BestPixels)
			{
				const int32 CX = I % W;
				const int32 CY = I / W;
				MinX = FMath::Min(MinX, CX);
				MaxX = FMath::Max(MaxX, CX);
				MinY = FMath::Min(MinY, CY);
				MaxY = FMath::Max(MaxY, CY);
			}

			// 连通域顶到采集框边（而框边不是画面边界）= 纸出框了，取出来的四边形不可信
			const bool bTouchBorder =
				(MinX <= X0 + 1 && X0 > 0) || (MaxX >= X1 - 2 && X1 < W) ||
				(MinY <= Y0 + 1 && Y0 > 0) || (MaxY >= Y1 - 2 && Y1 < H);
			if (bTouchBorder && BestPixels.Num() > 0)
			{
				const float RoiArea = static_cast<float>((X1 - X0) * (Y1 - Y0));
				const float RoiCoverage = RoiArea > 1.0f
					? static_cast<float>(BestPixels.Num()) / RoiArea
					: 0.0f;
				Out.Pixels = BestPixels.Num();
				Out.bFillsRoi = RoiCoverage >= 0.40f;
				OutError = FString::Printf(
					TEXT("纸的外轮廓压到了搜索窗口边（连通域 %d px，占搜索框 %.0f%%，工作图 x[%d,%d] y[%d,%d]，搜索框 x[%d,%d] y[%d,%d]，V95 %.2f V75 %.2f %s）：镜头往后退一点，让整张纸都落在指点头周围"),
					BestPixels.Num(), RoiCoverage * 100.0f, MinX, MaxX, MinY, MaxY, X0, X1, Y0, Y1, V95, V75,
					*Out.GateNote);
				return false;
			}
		}

		Out.Pixels = BestPixels.Num();
		if (BestPixels.Num() < Options.PaperMinComponentPixels)
		{
			const FString GateDesc = Out.GateNote.IsEmpty()
				? FString(TEXT("严格门限"))
				: Out.GateNote;
			OutError = FString::Printf(
				TEXT("纸掩膜候选像素 %d，没有一个连通域达到 %d px；%s；V95 %.2f V75 %.2f，严格门限 V>%.2f S<%.2f，放宽门限 V>%.2f S<%.2f（工作图 %d×%d，搜索框 x[%d,%d] y[%d,%d]）：找不到纸，把纸放到颜色反差大的桌面，或让框只框住纸和字"),
				MaskCount, Options.PaperMinComponentPixels, *GateDesc, V95, V75,
				VGateStrict, SGateStrict, VGateRelaxed, SGateRelaxed,
				W, H, X0, X1, Y0, Y1);
			return false;
		}

		// ---------- 纸面平均色（重采样时纸外区域的填充色） ----------
		{
			int64 AccR = 0;
			int64 AccG = 0;
			int64 AccB = 0;
			int32 Count = 0;
			for (int32 I : BestPixels)
			{
				const int32 CX = I % W;
				const int32 CY = I / W;
				const int32 SX = FMath::Clamp(FMath::FloorToInt((static_cast<float>(CX) + 0.5f) * ScaleX), 0, Src.Width - 1);
				const int32 SY = FMath::Clamp(FMath::FloorToInt((static_cast<float>(CY) + 0.5f) * ScaleY), 0, Src.Height - 1);
				const FColor& C = Src.Pixels[SY * Src.Width + SX];
				AccR += C.R;
				AccG += C.G;
				AccB += C.B;
				++Count;
			}
			if (Count > 0)
			{
				Out.PaperRgb = FColor(static_cast<uint8>(AccR / Count), static_cast<uint8>(AccG / Count),
					static_cast<uint8>(AccB / Count), 255);
			}
		}

		// ---------- 凸包（Andrew monotone chain） ----------
		auto Cross = [](const FVector2D& O, const FVector2D& A, const FVector2D& B) -> float
		{
			return (A.X - O.X) * (B.Y - O.Y) - (A.Y - O.Y) * (B.X - O.X);
		};

		// 工作图像素索引 → 凸包（工作图像素坐标）
		auto BuildHull = [&](const TArray<int32>& Pixels) -> TArray<FVector2D>
		{
			TArray<FVector2D> Pts;
			Pts.Reserve(Pixels.Num());
			for (int32 I : Pixels)
			{
				Pts.Add(FVector2D(static_cast<float>(I % W), static_cast<float>(I / W)));
			}
			Algo::Sort(Pts, [](const FVector2D& A, const FVector2D& B)
			{
				return (A.X < B.X) || (A.X == B.X && A.Y < B.Y);
			});

			TArray<FVector2D> Result;
			Result.Reserve(Pts.Num() < 8 ? Pts.Num() * 2 : 16);
			for (int32 I = 0; I < Pts.Num(); ++I)
			{
				while (Result.Num() >= 2 && Cross(Result[Result.Num() - 2], Result[Result.Num() - 1], Pts[I]) <= 0.0f)
				{
					Result.Pop();
				}
				Result.Add(Pts[I]);
			}
			if (Pts.Num() > 0)
			{
				const int32 LowerCount = Result.Num() + 1;
				for (int32 I = Pts.Num() - 2; I >= 0; --I)
				{
					while (Result.Num() >= LowerCount
						&& Cross(Result[Result.Num() - 2], Result[Result.Num() - 1], Pts[I]) <= 0.0f)
					{
						Result.Pop();
					}
					Result.Add(Pts[I]);
				}
				if (Result.Num() > 1)
				{
					Result.Pop();
				}
			}
			return Result;
		};

		const TArray<FVector2D> Hull = BuildHull(BestPixels);
		if (Hull.Num() < 3)
		{
			OutError = TEXT("纸面轮廓退化成一个点/线，重扫");
			return false;
		}

		// ---------- 最小外接矩形（枚举凸包每条边做旋转卡壳） ----------
		double BestArea = 1.0e30;
		FVector2D BestDir(1.0f, 0.0f);
		FVector2D BestNor(0.0f, 1.0f);
		double BestMinD = 0.0;
		double BestMaxD = 0.0;
		double BestMinN = 0.0;
		double BestMaxN = 0.0;

		for (int32 I = 0; I < Hull.Num(); ++I)
		{
			const FVector2D P0 = Hull[I];
			const FVector2D P1 = Hull[(I + 1) % Hull.Num()];
			const FVector2D Edge = P1 - P0;
			const double Len = Edge.Size();
			if (Len < 1.0e-3)
			{
				continue;
			}

			const FVector2D Dir(static_cast<float>(Edge.X / Len), static_cast<float>(Edge.Y / Len));
			const FVector2D Nor(-Dir.Y, Dir.X);

			double MinD = TNumericLimits<double>::Max();
			double MaxD = TNumericLimits<double>::Lowest();
			double MinN = TNumericLimits<double>::Max();
			double MaxN = TNumericLimits<double>::Lowest();
			for (const FVector2D& P : Hull)
			{
				const double Pd = static_cast<double>(P.X) * Dir.X + static_cast<double>(P.Y) * Dir.Y;
				const double Pn = static_cast<double>(P.X) * Nor.X + static_cast<double>(P.Y) * Nor.Y;
				MinD = FMath::Min(MinD, Pd);
				MaxD = FMath::Max(MaxD, Pd);
				MinN = FMath::Min(MinN, Pn);
				MaxN = FMath::Max(MaxN, Pn);
			}

			const double Area = (MaxD - MinD) * (MaxN - MinN);
			if (Area < BestArea)
			{
				BestArea = Area;
				BestDir = Dir;
				BestNor = Nor;
				BestMinD = MinD;
				BestMaxD = MaxD;
				BestMinN = MinN;
				BestMaxN = MaxN;
			}
		}

		// 连通域在矩形里的填充率：太小说明认到的不是一整张纸
		if (BestArea < 400.0 || static_cast<double>(BestPixels.Num()) / BestArea < 0.45)
		{
			OutError = FString::Printf(TEXT("纸面轮廓不像一整块矩形（填充率 %.0f%%），把框收紧到只框住纸"),
				BestArea > 1.0 ? static_cast<double>(BestPixels.Num()) / BestArea * 100.0 : 0.0);
			return false;
		}

		auto RectPoint = [&](double Pd, double Pn) -> FVector2D
		{
			return FVector2D(BestDir.X * static_cast<float>(Pd) + BestNor.X * static_cast<float>(Pn),
				BestDir.Y * static_cast<float>(Pd) + BestNor.Y * static_cast<float>(Pn));
		};

		FVector2D Quad[4];
		Quad[0] = RectPoint(BestMinD, BestMinN);
		Quad[1] = RectPoint(BestMaxD, BestMinN);
		Quad[2] = RectPoint(BestMaxD, BestMaxN);
		Quad[3] = RectPoint(BestMinD, BestMaxN);

		for (int32 I = 0; I < 4; ++I)
		{
			Out.Corners[I] = FVector2D((Quad[I].X + 0.5f) * ScaleX - 0.5f, (Quad[I].Y + 0.5f) * ScaleY - 0.5f);
		}

		// 凸包（同样换到原图像素坐标）——Solve 要用它做纸面二维最小外接矩形
		Out.Hull.Reset(Hull.Num());
		for (const FVector2D& P : Hull)
		{
			Out.Hull.Add(FVector2D((P.X + 0.5f) * ScaleX - 0.5f, (P.Y + 0.5f) * ScaleY - 0.5f));
		}

		// ---------- 硬裁剪多边形 ----------
		// 掩膜经过「闭（半径 7）」会把纸边外侧一圈也并进来，凸包又比纸多包一点，
		// 而认定区域是凸包的最小外接矩形——矩形四角必然伸出纸外，那一小块桌面/键盘
		// 纹理只要偏暗就会被当成墨迹。这里把掩膜再腐蚀 2 像素后取凸包当裁剪线：
		// 裁剪线落在纸内侧 1~2 mm，代价可接受，换来「纸外一律不识别」。
		{
			TArray<uint8> Inner = Mask;
			MorphBinary(Inner, W, H, 2, false);
			TArray<int32> InnerPixels;
			for (int32 Y = 0; Y < H; ++Y)
			{
				for (int32 X = 0; X < W; ++X)
				{
					if (Inner[Y * W + X] != 0)
					{
						InnerPixels.Add(Y * W + X);
					}
				}
			}
			const TArray<FVector2D> InnerHull = BuildHull(InnerPixels);
			if (InnerHull.Num() >= 3)
			{
				Out.ClipHull.Reset(InnerHull.Num());
				for (const FVector2D& P : InnerHull)
				{
					Out.ClipHull.Add(FVector2D((P.X + 0.5f) * ScaleX - 0.5f, (P.Y + 0.5f) * ScaleY - 0.5f));
				}
			}
			else
			{
				// 腐蚀过头（纸很薄/很小）：退回未腐蚀的凸包，宁可多留一点也不切掉笔画
				Out.ClipHull = Out.Hull;
			}
		}

		Out.LenA = 0.5f * ((Out.Corners[1] - Out.Corners[0]).Size() + (Out.Corners[2] - Out.Corners[3]).Size());
		Out.LenB = 0.5f * ((Out.Corners[2] - Out.Corners[1]).Size() + (Out.Corners[3] - Out.Corners[0]).Size());
		Out.Center = 0.25f * (Out.Corners[0] + Out.Corners[1] + Out.Corners[2] + Out.Corners[3]);

		if (Out.LenA < 12.0f || Out.LenB < 12.0f)
		{
			OutError = FString::Printf(TEXT("纸在图里只有 %.0f × %.0f 像素，太小了：走近一点或把框放大"),
				Out.LenA, Out.LenB);
			return false;
		}

		return true;
	}

	/** 稠密视差拟合出的纸面平面（左相机系；法线背离相机） */
	struct FDisparityPlane
	{
		bool bValid = false;
		FVector Normal = FVector(1.0f, 0.0f, 0.0f);
		float PlaneD = 0.0f;               // 相机到平面的垂直距离（cm）
		FVector Centroid = FVector::ZeroVector;  // 内点均值（重锚点）
		int32 Samples = 0;
		int32 Inliers = 0;
		float InlierRatio = 0.0f;
		/** 内点里落在墨迹掩膜上的比例（排除手/桌沿/键盘纹理被拟合成平面） */
		float InkInlierRatio = 0.0f;
		float ResidualCm = 99.0f;
		float MeanNCC = 0.0f;
		float MeanRatio = 0.0f;            // 次优/最优代价比的平均值（唯一性，越大越可信）
		int32 DispMin = 0;
		int32 DispMax = 0;
	};

	/**
	 * 稠密视差（块匹配）→ 三角化成左相机系点云 → RANSAC 平面。
	 *
	 * 参数是离线在真机 5 帧上量化出来的（与 OpenCV SGBM 参考结果逐点对比）：
	 *   - 320 长边 + **15×15 窗口**：7×7 太小，纸纤维上有强歧义；
	 *   - 代价 = **去均值 SAD**（两窗各自减去自己均值），不是 NCC；
	 *   - 判据 = **次优/最优 ≥ 1.6**（不是 best-second 的绝对值差）；
	 *   这样逐点与 SGBM 的一致率 66%，5 帧解出 D=25.2~38.9 cm（SGBM 25.4~37.2），
	 *   残差 0.21~0.28 cm，内点率 63~97%。旧配置（7×7 NCC + best-second>0.12）只有 13~23% 一致率。
	 */
	bool EstimatePlaneByDisparity(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
		const FCamModel& CamL, const FVector& TRel,
		const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV,
		const FCalliPaperSolveOptions& Options, const FWorkMask* InkMask,
		FDisparityPlane& Out, FString& OutError)
	{
		FGrayWork GL;
		FGrayWork GR;
		if (!BuildGrayWork(Left, kCoarseLongSide, GL) || !BuildGrayWork(Right, kCoarseLongSide, GR))
		{
			OutError = TEXT("灰度工作图建立失败（工作分辨率太小）");
			return false;
		}
		if (GL.W != GR.W || GL.H != GR.H || GL.W < 64 || GL.H < 48)
		{
			OutError = TEXT("左右目工作分辨率不一致");
			return false;
		}

		const float FxWork = static_cast<float>(CamL.F.X) / GL.ScaleX;
		const float BaselineCm = static_cast<float>(TRel.Size());
		// 视差里的主点差：disp = (cxL − cxR) + fx·B/Z，两目主点并不重合。
		// 真机 1728 尺度下 cxL−cxR = 1.98 px（换算到 320 工作尺度是 0.5 px），
		// 旧公式直接 Z = fx·B/disp 把这 1.98 px 也当成视差，深度会系统性偏小 0.8%（23 cm 时约 2 mm）。
		// 量不大，但是可证明的常数项，先减掉再算深度。
		const float DispOffset = (CamL.C.X - Right.PrincipalPoint.X) / GL.ScaleX;
		const int32 DispMin = FMath::Max(2, FMath::RoundToInt(
			FxWork * BaselineCm / Options.DisparityMaxDepthCm));
		const int32 DispMax = FMath::RoundToInt(
			FxWork * BaselineCm / Options.DisparityMinDepthCm);
		Out.DispMin = DispMin;
		Out.DispMax = DispMax;
		if (DispMax <= DispMin + 2)
		{
			OutError = FString::Printf(TEXT("视差范围退化（%d~%d px）：基线 %.1f cm / 焦距 %.0f px 不正常"),
				DispMin, DispMax, BaselineCm, FxWork);
			return false;
		}

		const int32 Half = 7;          // 15×15 窗口
		const int32 WinSize = 2 * Half + 1;
		const int32 Stride = 4;        // 采样步长：320 长边 + 采集框外扩 15% 下约 3000 个样点（与离线验证一致）
		const int32 DispCount = DispMax - DispMin + 1;

		// 采集区域外扩 15%（平面拟合不需要精确边界，点多一些更稳）
		const float ExpandU = 0.15f * (RoiMaxUV.X - RoiMinUV.X);
		const float ExpandV = 0.15f * (RoiMaxUV.Y - RoiMinUV.Y);
		const int32 X0 = FMath::Clamp(FMath::FloorToInt((RoiMinUV.X - ExpandU) * GL.W), Half, GL.W - Half - 1);
		const int32 Y0 = FMath::Clamp(FMath::FloorToInt((RoiMinUV.Y - ExpandV) * GL.H), Half, GL.H - Half - 1);
		const int32 X1 = FMath::Clamp(FMath::CeilToInt((RoiMaxUV.X + ExpandU) * GL.W), X0 + 4, GL.W - Half);
		const int32 Y1 = FMath::Clamp(FMath::CeilToInt((RoiMaxUV.Y + ExpandV) * GL.H), Y0 + 4, GL.H - Half);
		if (X1 - X0 < 16 || Y1 - Y0 < 16)
		{
			OutError = TEXT("采集区域在工作分辨率下太窄，无法做稠密视差");
			return false;
		}

		TArray<float> Patch;
		Patch.SetNumUninitialized(WinSize * WinSize);
		TArray<uint8> CostValid;
		CostValid.SetNumUninitialized(DispCount);
		TArray<float> Costs;
		Costs.SetNumUninitialized(DispCount);

		TArray<FVector> Points;
		Points.Reserve(1200);
		// 与 Points 一一对应的左目工作像素下标：RANSAC 后用来问「这个内点是不是落在墨迹上」
		TArray<int32> PointIdx;
		PointIdx.Reserve(1200);
		double RatioSum = 0.0;
		int32 Tested = 0;
		int32 Flat = 0;

		for (int32 Y = Y0; Y < Y1; Y += Stride)
		{
			for (int32 X = X0; X < X1; X += Stride)
			{
				++Tested;

				// ---- 左窗：去均值 SAD 的模板 ----
				double Sum = 0.0;
				int32 Index = 0;
				for (int32 DY = -Half; DY <= Half; ++DY)
				{
					const int32 Row = (Y + DY) * GL.W + X;
					for (int32 DX = -Half; DX <= Half; ++DX)
					{
						const float Value = GL.Data[Row + DX];
						Patch[Index++] = Value;
						Sum += Value;
					}
				}
				const float AMean = static_cast<float>(Sum / static_cast<double>(WinSize * WinSize));
				double AbsSum = 0.0;
				for (int32 I = 0; I < Patch.Num(); ++I)
				{
					Patch[I] -= AMean;
					AbsSum += FMath::Abs(Patch[I]);
				}
				// 平坦窗口没有可匹配的纹理，代价曲线到处是噪声，直接跳过
				if (AbsSum / static_cast<double>(WinSize * WinSize) < 0.5)
				{
					++Flat;
					continue;
				}

				// ---- 右窗：在 ±半窗偏移范围内扫视差 ----
				float BestCost = 1.0e9f;
				int32 BestDisp = 0;
				for (int32 Disp = DispMin; Disp <= DispMax; ++Disp)
				{
					const int32 RX = X - Disp;
					const int32 CostIndex = Disp - DispMin;
					if (RX - Half < 0 || RX + Half >= GR.W)
					{
						CostValid[CostIndex] = 0;
						Costs[CostIndex] = 1.0e9f;
						continue;
					}

					double BSum = 0.0;
					for (int32 DY = -Half; DY <= Half; ++DY)
					{
						const int32 Row = (Y + DY) * GR.W + RX;
						for (int32 DX = -Half; DX <= Half; ++DX)
						{
							BSum += GR.Data[Row + DX];
						}
					}
					const float BMean = static_cast<float>(BSum / static_cast<double>(WinSize * WinSize));

					double Cost = 0.0;
					Index = 0;
					for (int32 DY = -Half; DY <= Half; ++DY)
					{
						const int32 Row = (Y + DY) * GR.W + RX;
						for (int32 DX = -Half; DX <= Half; ++DX)
						{
							Cost += FMath::Abs(GR.Data[Row + DX] - BMean - Patch[Index++]);
						}
					}
					const float MeanCost = static_cast<float>(Cost / static_cast<double>(WinSize * WinSize));
					CostValid[CostIndex] = 1;
					Costs[CostIndex] = MeanCost;
					if (MeanCost < BestCost)
					{
						BestCost = MeanCost;
						BestDisp = Disp;
					}
				}

				if (BestCost >= 1.0e8f)
				{
					continue;
				}

				// 次优峰（离最优峰的视差 > 2 px 才算另一个峰）
				float SecondCost = 1.0e9f;
				for (int32 Disp = DispMin; Disp <= DispMax; ++Disp)
				{
					if (FMath::Abs(Disp - BestDisp) <= 2 || !CostValid[Disp - DispMin])
					{
						continue;
					}
					SecondCost = FMath::Min(SecondCost, Costs[Disp - DispMin]);
				}
				const float Ratio = SecondCost / FMath::Max(BestCost, 1.0e-6f);
				if (Ratio < 1.6f)
				{
					continue;   // 另一个视差同样能解释这块纹理 → 不可信
				}

				const float TrueDisp = static_cast<float>(BestDisp) - DispOffset;
				if (TrueDisp < 1.0f)
				{
					continue;
				}
				const float DepthCm = FxWork * BaselineCm / TrueDisp;
				if (DepthCm < Options.MinRawDepthCm || DepthCm > Options.MaxRawDepthCm)
				{
					continue;
				}

				const float U = (static_cast<float>(X) + 0.5f) * GL.ScaleX;
				const float V = (static_cast<float>(Y) + 0.5f) * GL.ScaleY;
				Points.Add(CamL.RayDir(U, V) * DepthCm);
				PointIdx.Add(Y * GL.W + X);
				RatioSum += Ratio;
			}
		}

		Out.Samples = Points.Num();
		Out.MeanRatio = Points.Num() > 0 ? static_cast<float>(RatioSum / Points.Num()) : 0.0f;
		if (Points.Num() < 70)
		{
			OutError = FString::Printf(
				TEXT("%d 个采样点里只有 %d 个匹配可信（下限 70）：画面太糊/太暗，或缺纹理（纯白纸没有纤维就匹配不了）"),
				Tested, Points.Num());
			return false;
		}

		FVector Normal;
		float PlaneD = 0.0f;
		int32 Inliers = 0;
		float Residual = 99.0f;
		if (!RansacPlane(Points, 1.2f, 2500, Normal, PlaneD, Inliers, Residual))
		{
			OutError = TEXT("视差点云 RANSAC 找不到平面");
			return false;
		}

		FVector Centroid = FVector::ZeroVector;
		int32 Count = 0;
		int32 InkInliers = 0;
		const bool bInkMaskUsable = InkMask && InkMask->W == GL.W && InkMask->H == GL.H
			&& InkMask->Soft.Num() == GL.W * GL.H;
		for (int32 I = 0; I < Points.Num(); ++I)
		{
			const FVector& P = Points[I];
			if (FMath::Abs(FVector::DotProduct(P, Normal) - PlaneD) <= 1.2f)
			{
				Centroid += P;
				++Count;
				if (bInkMaskUsable && InkMask->Soft[PointIdx[I]] >= 0.5f)
				{
					++InkInliers;
				}
			}
		}
		if (Count < 50)
		{
			OutError = FString::Printf(TEXT("平面内点只有 %d（下限 50），视差匹配不可信"), Count);
			return false;
		}
		Centroid /= static_cast<double>(Count);
		Out.InkInlierRatio = static_cast<float>(InkInliers) / static_cast<float>(Count);

		Out.Normal = Normal;
		Out.PlaneD = static_cast<float>(FVector::DotProduct(Normal, Centroid));
		Out.Centroid = Centroid;
		Out.Inliers = Count;
		Out.InlierRatio = static_cast<float>(Count) / static_cast<float>(Points.Num());
		Out.ResidualCm = Residual;
		Out.bValid = true;

		if (Out.InlierRatio < 0.55f || Residual > 1.2f
			|| Out.PlaneD < Options.MinPlaneDistanceCm || Out.PlaneD > Options.MaxPlaneDistanceCm)
		{
			Out.bValid = false;
			OutError = FString::Printf(
				TEXT("视差平面不合格：内点率 %.0f%%（下限 55%%），残差 %.2f cm，距离 %.1f cm"),
				Out.InlierRatio * 100.0f, Residual, Out.PlaneD);
			return false;
		}

		// 内点必须落在墨迹上：手/桌沿/键盘缝也能拟合出低残差平面，但它们不是纸。
		// 纸面大片空白没关系，只要这一帧里有字，内点里就会有一部分压在墨迹上。
		if (Options.MinInkInlierRatio > 0.0f && Out.InkInlierRatio < Options.MinInkInlierRatio)
		{
			Out.bValid = false;
			OutError = FString::Printf(
				TEXT("平面内点落在墨迹上的只有 %.0f%%（下限 %.0f%%）：这一帧的平面多半拟合在手/桌沿/键盘等非纸面纹理上"),
				Out.InkInlierRatio * 100.0f, Options.MinInkInlierRatio * 100.0f);
			return false;
		}

		UE_LOG(LogTemp, Log, TEXT("[CalliStereo] 稠密视差：%d 采样（平坦 %d）→ %d 点，内点 %d（%.0f%%，其中墨迹 %.0f%%），残差 %.2f cm，D %.1f cm，唯一性比 %.2f"),
			Tested, Flat, Points.Num(), Count, Out.InlierRatio * 100.0f, Out.InkInlierRatio * 100.0f,
			Residual, Out.PlaneD, Out.MeanRatio);

		return true;
	}
}

bool CalliStereoPaper::Solve(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
	const FVector2D& RoiMinUVIn, const FVector2D& RoiMaxUVIn, FCalliPaperSolution& Out,
	const FCalliPaperSolveOptions& Options)
{
	const double StartSeconds = FPlatformTime::Seconds();
	const bool bUseGravityPrior = Options.bUseGravityPrior;
	Out = FCalliPaperSolution();

	if (!Left.IsValid() || !Right.IsValid())
	{
		Out.Error = TEXT("左右目帧无效（尺寸/像素数不匹配）");
		return false;
	}
	if (Left.Width == 0 || Right.Width == 0)
	{
		Out.Error = TEXT("左右目尺寸为 0");
		return false;
	}

	const FCamModel CamL = MakeCam(Left);
	const FCamModel CamR = MakeCam(Right);

	// ---------- 相对位姿：左相机系 → 右相机系 ----------
	const FQuat QRel = Left.CameraRotationWorld.Inverse() * Right.CameraRotationWorld;
	const FVector TRel = Left.CameraRotationWorld.Inverse().RotateVector(
		Right.CameraPositionWorld - Left.CameraPositionWorld);

	Out.BaselineCm = static_cast<float>(TRel.Size());
	Out.TimestampDeltaMs = static_cast<float>(FMath::Abs(Right.TimestampSeconds - Left.TimestampSeconds) * 1000.0);

	if (Out.BaselineCm < 1.0f)
	{
		Out.Error = FString::Printf(TEXT("两目基线过小（%.2f cm），无法三角化"), Out.BaselineCm);
		return false;
	}

	// ---------- 实际使用的采集区域 ----------
	// 采集框接近整幅画面时（摇杆没送达 / 没调框），先自动收紧到画面里那块亮纸，
	// 否则背景纹理也会被当成墨迹，对齐会把桌面纹理解成平面（真机出现过「纸面 47 米」）。
	FVector2D RoiMinUV = RoiMinUVIn;
	FVector2D RoiMaxUV = RoiMaxUVIn;
	bool bAutoTightened = false;
	{
		const float RoiArea = (RoiMaxUVIn.X - RoiMinUVIn.X) * (RoiMaxUVIn.Y - RoiMinUVIn.Y);
		FVector2D AutoMin, AutoMax;
		if (RoiArea >= 0.6f && DetectPaperBox(Left, RoiMinUVIn, RoiMaxUVIn, AutoMin, AutoMax))
		{
			RoiMinUV = AutoMin;
			RoiMaxUV = AutoMax;
			bAutoTightened = true;
		}
	}

	// ---------- 两级掩膜 ----------
	FWorkMask MaskLC;
	FWorkMask MaskRC;
	FWorkMask MaskLF;
	FWorkMask MaskRF;

	FString MaskError;
	if (!BuildWorkMask(Left, kCoarseLongSide, RoiMinUV, RoiMaxUV, MaskLC, MaskError))
	{
		Out.Error = FString::Printf(TEXT("左目掩膜失败：%s"), *MaskError);
		return false;
	}
	if (!BuildWorkMask(Right, kCoarseLongSide, RoiMinUV, RoiMaxUV, MaskRC, MaskError))
	{
		Out.Error = FString::Printf(TEXT("右目掩膜失败：%s"), *MaskError);
		return false;
	}

	Out.InkPixelsLeft = MaskLC.InkIdx.Num();
	Out.InkPixelsRight = MaskRC.InkIdx.Num();
	Out.RoiGrayMean = MaskLC.RoiGrayMean;
	Out.InkPaperLevel = MaskLC.PaperLevel;

	// 墨迹够不够：所有路径都要求「这一帧确实拍到了字」。
	// 以前只在兜底路径检查，于是「对准空白桌面/键盘」也能靠稠密视差解出平面并发布成功
	// （真机录屏 1:11 的「没有字迹的地方也识别成功」就是这么来的）。
	const bool bMasksUsable = MaskLC.InkIdx.Num() >= Options.MinInkSamples && MaskRC.InkIdx.Num() >= Options.MinInkSamples;
	if (Options.bRequireInkForDisparitySolve && !bMasksUsable)
	{
		Out.Error = FString::Printf(
			TEXT("两目墨迹太少（左 %d / 右 %d，下限 %d，采集区域平均灰度 %.0f / 纸面基准 %.0f）：这一帧没有可识别的字迹，不发布纸面"),
			MaskLC.InkIdx.Num(), MaskRC.InkIdx.Num(), Options.MinInkSamples,
			MaskLC.RoiGrayMean, MaskLC.PaperLevel);
		Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
		Out.Diagnostic = Out.Error;
		return false;
	}

	// ---------- 主路径：稠密视差 → RANSAC 平面 ----------
	// 离线在真机 5 帧上验证：纸和桌共面，稠密视差点云 RANSAC 的平面残差 0.25~0.32 cm，
	// 法线与世界下方差 <2.5°，帧间几乎重合。旧的「角点 / 掩膜相关」只在它失败时兜底。
	FVector FinalN = FVector(1.0f, 0.0f, 0.0f);
	float FinalD = 40.0f;
	FMatchStats FinalStats;
	FString PlaneNote;
	bool bCornerSolved = false;

	// 深度自检（墨迹三角化 vs 稠密视差）：只有主路径能量到，兜底路径记「不可用」
	bool bDepthCheckAvailable = false;
	float DepthCheckRatio = 0.0f;
	float DepthCheckDepthCm = 0.0f;
	float DepthCheckDeltaPx = 0.0f;
	float DepthCheckDispPx = 0.0f;

	// 平面锚点（左相机系）：优先用「真实量到的表面点均值」，一条路径都没量到时才退回采集框中心射线。
	// 它决定了法线归正时平面绕哪个点旋转 —— 锚点必须落在纸上，否则归正会把整张纸抬降几厘米。
	FVector FinalAnchorCam = FVector::ZeroVector;
	bool bHasFinalAnchor = false;

	FDisparityPlane DispPlane;
	FString DispError;
	const bool bDispSolved = EstimatePlaneByDisparity(Left, Right, CamL, TRel,
		RoiMinUV, RoiMaxUV, Options, &MaskLC, DispPlane, DispError);
	// 主路径成败与失败原因都带出去：成功路径的 Diagnostic 之后会被重写，落盘 meta 需要这两个字段
	Out.bDenseDisparitySolved = bDispSolved;
	Out.DenseDisparityError = DispError;

	if (bDispSolved)
	{
		FinalN = DispPlane.Normal;
		FinalD = DispPlane.PlaneD;
		FinalAnchorCam = DispPlane.Centroid;
		bHasFinalAnchor = true;
		PlaneNote = FString::Printf(
			TEXT("；稠密视差：%d 样点 → %d 内点（%.0f%%），平面残差 %.2f cm，平均唯一性比 %.2f，基线 %.2f cm / 两目相对旋转 %.2f°"),
			DispPlane.Samples, DispPlane.Inliers, DispPlane.InlierRatio * 100.0f,
			DispPlane.ResidualCm, DispPlane.MeanRatio,
			Out.BaselineCm, FMath::RadiansToDegrees(QRel.GetAngle()));

		// ---------- 用真实双目位姿复核 / 替换距离 D ----------
		// 这一版的精确度来源是「每目各自内参 + 真实相对位姿」的三角化（RefinePlaneByStereo），
		// 前提是两处都已修正：
		//   1) 内参换算：focal/principal 必须和交付图像处于同一坐标系（PICO 直接给图像坐标；
		//      若相机给的是传感器坐标，则要按裁切+缩放换算到实际分辨率）；漏乘缩放会让深度偏深 35%。
		//   2) 相对旋转方向：QRel = RotL⁻¹·RotR 是「右目系 → 左目系」，三角化右射线必须用它；
		//      用成 QRelInv 会多转 2 倍相对角（真机 0.60°），深度随距离系统偏深 5.9%~11.5%，
		//      这正是过去「准星/矩形框比纸低 1~2 cm、贴墙时陷进墙里、3D 字和纸上字对不齐」的根因。
		// 修完之后稠密视差（f·B/disp）与三角化是两条独立估计，应当互相印证：
		// 日志里正常应看到「D 22.81 → 约 22.9 cm」，而不是旧版那样每帧 +5~6%。
		// 若两者仍差得多、或「匹配偏移中位」稳定偏离 0（搜索窗只有 ±10 px），
		// 说明投影几何还有系统偏差（内参 / 相对旋转 / 基线），先别信 D，回去查几何。
		//
		// 法线：稠密视差的法线更稳（与重力自洽、整体缩放不改变法线），保留；
		// 距离：只把 D 换成三角化墨迹点的均值在稠密法线上的投影。
		// 三角化残差 0.16~0.5 cm 时，D 的误差就落到亚厘米级。
		const FVector DispNormal = FinalN;
		const FStereoPlaneRefine StereoRefine =
			RefinePlaneByStereo(Left, Right, CamL, CamR, QRel, TRel, MaskLC, FinalN, FinalD);

		// 三角化法线与稠密视差法线差太多（>15°）说明这批墨迹点没落在纸上（并进了桌面纹理/背景），
		// 这时宁可用旧的 D，也不要拿一个歪掉的平面去对「准星贴纸面」。
		const float NormalCos = static_cast<float>(FVector::DotProduct(StereoRefine.Normal, DispNormal));
		const float StereoD = StereoRefine.Centroid.IsNearlyZero()
			? 0.0f
			: static_cast<float>(FVector::DotProduct(DispNormal, StereoRefine.Centroid));

		if (StereoRefine.bValid && StereoRefine.Points >= 60 && NormalCos >= 0.966f
			&& StereoD >= 10.0f && StereoD <= 130.0f)
		{
			FinalD = StereoD;
			FinalAnchorCam = StereoRefine.Centroid;
			bHasFinalAnchor = true;
			PlaneNote += FString::Printf(
				TEXT("；真位姿三角化 %d 点（NCC %.2f，残差 %.2f cm，匹配偏移中位 %+.1f px / 预测视差 %.1f px）：D %.2f → %.2f cm"),
				StereoRefine.Points, StereoRefine.MeanNCC, StereoRefine.ResidualCm,
				StereoRefine.MedianDeltaPx, StereoRefine.MedianDispPx,
				DispPlane.PlaneD, StereoD);
		}
		else
		{
			PlaneNote += FString::Printf(
				TEXT("；真位姿三角化未采用（%d 点，NCC %.2f，残差 %.2f cm，法线夹角 %.1f°，D 候选 %.2f cm，匹配偏移中位 %+.1f px / 预测视差 %.1f px），沿用稠密视差 D"),
				StereoRefine.Points, StereoRefine.MeanNCC, StereoRefine.ResidualCm,
				FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(NormalCos, -1.0f, 1.0f))), StereoD,
				StereoRefine.MedianDeltaPx, StereoRefine.MedianDispPx);
		}

		// ---------- 深度自检：两条独立估计必须互相印证 ----------
		// 稠密视差是块匹配（f·B/disp），墨迹三角化是逐点 NCC + 真实双目位姿；
		// MedianDeltaPx 是「实际最佳匹配相对按 D 投影位置的横向偏移」，实际视差 ≈ 预测视差 + 偏移，
		// 所以两路深度的相对差 ≈ |偏移| / 预测视差。正常只有零点几 px；
		// 超过 MaxDepthDisagreementRatio 说明内参/基线/相对旋转或平面本身有系统性误差 ——
		// 继续发布就会让准星、识别圈、3D 字整体浮空（真机 53s 的现象）。
		if (StereoRefine.bValid && StereoRefine.Points >= 60 && StereoRefine.MedianDispPx > 5.0f)
		{
			bDepthCheckAvailable = true;
			DepthCheckDepthCm = DispPlane.PlaneD;
			DepthCheckDeltaPx = StereoRefine.MedianDeltaPx;
			DepthCheckDispPx = StereoRefine.MedianDispPx;
			DepthCheckRatio = FMath::Abs(StereoRefine.MedianDeltaPx) / StereoRefine.MedianDispPx;
		}
		else
		{
			PlaneNote += TEXT("；深度自检不可用（墨迹三角化点不够）");
		}

		// ---------- 主路径也要算定案分数 ----------
		// 「定案分数」的计算代码在下面的兜底 lambda（RunLegacySolve）里，主路径从来不会走到，
		// 于是 FinalStats 永远是默认值（样本 0 / NCC 0 / 覆盖 0）——而后面新增的「假成功闸门」
		// 无条件检查它，结果每一条稠密视差解出的帧都被「两目墨迹没有对齐」无差别拦掉
		// （真机 19:18 实录：17 帧稠密解全部被拒，16 帧死在这条上）。这里用已有的粗掩膜
		// 补算一次：平面刚被 RANSAC/三角化双重验证过，分数必然远超闸门下限。
		FMatchCtx DenseStatsCtx;
		DenseStatsCtx.CamL = CamL;
		DenseStatsCtx.CamR = CamR;
		DenseStatsCtx.QRelInv = QRel.Inverse();
		DenseStatsCtx.TRel = TRel;
		DenseStatsCtx.L = &MaskLC;
		DenseStatsCtx.R = &MaskRC;
		FinalStats = Evaluate(DenseStatsCtx, FinalN, FinalD);
	}
	else
	{
		PlaneNote = FString::Printf(TEXT("；稠密视差失败（%s），退回角点/掩膜解"), *DispError);

		// 旧路径（角点双目 → 掩膜相关网格搜索）：原样保留作兜底，缩进沿用原来的层级
		auto RunLegacySolve = [&]() -> bool
		{
		FCornerPlaneFit CornerFit;
		{
			FNormGray NormL;
			FNormGray NormR;
			if (BuildNormGray(Left, kCoarseLongSide, NormL) && BuildNormGray(Right, kCoarseLongSide, NormR))
			{
				CornerFit = FitPlaneByCorners(NormL, NormR, CamL, CamR, QRel, TRel, RoiMinUV, RoiMaxUV, Options);
			}
		}

		if (CornerFit.bValid)
		{
			bCornerSolved = true;
			FinalN = CornerFit.Normal;
			FinalD = CornerFit.PlaneD;
			if (!CornerFit.Centroid.IsNearlyZero())
			{
				FinalAnchorCam = CornerFit.Centroid;
				bHasFinalAnchor = true;
			}
			PlaneNote += FString::Printf(
				TEXT("；角点双目：%d 角点 → %d 匹配 → %d 三角化，RANSAC 内点 %d，平面残差 %.2f cm，NCC %.2f"),
				CornerFit.Corners, CornerFit.Matched, CornerFit.Triangulated, CornerFit.Inliers,
				CornerFit.ResidualCm, CornerFit.MeanNCC);
		}

	// ---------- 高分辨率掩膜（兜底路径要用；主路径只拿来算诊断分数） ----------
	if (!BuildWorkMask(Left, kFineLongSide, RoiMinUV, RoiMaxUV, MaskLF, MaskError)
		|| !BuildWorkMask(Right, kFineLongSide, RoiMinUV, RoiMaxUV, MaskRF, MaskError))
	{
		MaskLF.W = 0;
	}

	FMatchCtx Ctx;
	Ctx.CamL = CamL;
	Ctx.CamR = CamR;
	Ctx.QRelInv = QRel.Inverse();
	Ctx.TRel = TRel;
	Ctx.L = &MaskLC;
	Ctx.R = &MaskRC;

	if (!bCornerSolved)
	{
		PlaneNote += FString::Printf(
			TEXT("；角点双目失败（%d 角点 / %d 匹配 / %d 三角化，内点 %d，残差 %.2f cm），退回掩膜相关解"),
			CornerFit.Corners, CornerFit.Matched, CornerFit.Triangulated, CornerFit.Inliers,
			CornerFit.ResidualCm);

		if (!bMasksUsable)
		{
			Out.Error = FString::Printf(
				TEXT("角点太少（%d），墨迹也太少（左 %d / 右 %d，下限 %d；采集区域平均灰度 %.0f，纸面基准 %.0f）：靠近纸、正对纸面，让纸和字占满画面中指点头周围"),
				CornerFit.Corners, MaskLC.InkIdx.Num(), MaskRC.InkIdx.Num(), Options.MinInkSamples,
				MaskLC.RoiGrayMean, MaskLC.PaperLevel);
			return false;
		}

		// ---------- 粗搜：两个先验基准 + 倾角 × 距离网格 ----------
		//
		// 关键约束：T = D / (N · Dir)，因为 Dir 的 X 分量为 +1（相机朝前），
		// 只有 N · Dir > 0 时 T 才为正、平面才在相机前方。也就是说 **N 必须背离相机**。
		// 之前的基准写成了 +UpInCam / -X（都是朝相机的方向），导致所有候选 T<0 被直接跳过，
		// 唯一能出结果的都是歪打正着覆盖到画面角落背景的候选 —— 真机那帧「纸面 47 米」假成功就是这么来的。
		const FVector UpInCam = Left.CameraRotationWorld.Inverse().RotateVector(FVector(0.0f, 0.0f, 1.0f));

		TArray<FVector> Bases;
		Bases.Add((-UpInCam).GetSafeNormal());   // 纸平放在桌面：背离相机的法线就是世界下方
		Bases.Add(FVector(1.0f, 0.0f, 0.0f));    // 纸竖着举在眼前：背离相机的法线是相机前方

		FPlaneSearch BestPlane;
		FMatchStats BestStats;
		BestStats.Score = -1.0f;

		for (const FVector& Base : Bases)
		{
			FPlaneSearch Seed;
			Seed.Base = Base;
			MakeBasis(Base, Seed.U1, Seed.U2);

			for (float Tx = -30.0f; Tx <= 30.1f; Tx += 20.0f)
			{
				for (float Ty = -30.0f; Ty <= 30.1f; Ty += 20.0f)
				{
					for (float D = 20.0f; D <= 80.1f; D += 10.0f)
					{
						FPlaneSearch Cand = Seed;
						Cand.Tx = Tx;
						Cand.Ty = Ty;
						Cand.D = D;
						const FMatchStats Stats = Evaluate(Ctx, Cand.Normal(), Cand.D);
						if (Stats.Score > BestStats.Score)
						{
							BestStats = Stats;
							BestPlane = Cand;
						}
					}
				}
			}
		}

		if (BestStats.Score <= 0.0f)
		{
			Out.Error = TEXT("粗搜没有得到任何有效平面（所有候选都退化），检查内参/位姿是否正常");
			return false;
		}

		// 粗搜阶段精修
		RefinePlane(Ctx, BestPlane, BestStats, 8.0f, 5.0f, 6);

		// ---------- 精修：换高分辨率掩膜，从粗解出发继续收敛 ----------
		FPlaneSearch FinalPlane = BestPlane;
		if (MaskLF.W > 0 && MaskRF.W > 0 && MaskLF.InkIdx.Num() >= Options.MinInkSamples && MaskRF.InkIdx.Num() >= Options.MinInkSamples)
		{
			FMatchCtx FineCtx;
			FineCtx.CamL = CamL;
			FineCtx.CamR = CamR;
			FineCtx.QRelInv = Ctx.QRelInv;
			FineCtx.TRel = Ctx.TRel;
			FineCtx.L = &MaskLF;
			FineCtx.R = &MaskRF;

			FMatchStats FineStats = Evaluate(FineCtx, FinalPlane.Normal(), FinalPlane.D);
			RefinePlane(FineCtx, FinalPlane, FineStats, 3.0f, 2.0f, 8);

			Out.InkPixelsLeft = MaskLF.InkIdx.Num();
			Out.InkPixelsRight = MaskRF.InkIdx.Num();
		}

		FinalN = FinalPlane.Normal();
		FinalD = FinalPlane.D;

		// 再用掩膜点的视差三角化小步收紧（法线能再收一点，聊胜于无）
		const FWorkMask& RefMask = (MaskLF.W > 0 && MaskLF.InkIdx.Num() >= Options.MinInkSamples) ? MaskLF : MaskLC;
		// 自检的输入深度要取「收紧之前」的相关解，才能和三角化结果构成两路独立估计
		const float DispInputD = FinalD;
		FStereoPlaneRefine StereoRefine = RefinePlaneByStereo(Left, Right, CamL, CamR, QRel, TRel, RefMask, FinalN, FinalD);
		if (StereoRefine.bValid && StereoRefine.Points >= 60)
		{
			FinalN = StereoRefine.Normal;
			FinalD = StereoRefine.PlaneD;
			if (!StereoRefine.Centroid.IsNearlyZero())
			{
				FinalAnchorCam = StereoRefine.Centroid;
				bHasFinalAnchor = true;
			}
			PlaneNote += FString::Printf(TEXT("；稠密双目 %d 点，NCC %.2f，残差 %.2f cm"),
				StereoRefine.Points, StereoRefine.MeanNCC, StereoRefine.ResidualCm);
		}

		// 兜底路径也做深度自检：掩膜相关解 vs 墨迹逐点三角化也是两条独立估计。
		// 以前只在主路径做，兜底解永远「未验证」，准星贴不贴纸全靠运气。
		if (StereoRefine.bValid && StereoRefine.Points >= 60 && StereoRefine.MedianDispPx > 5.0f)
		{
			bDepthCheckAvailable = true;
			DepthCheckDepthCm = DispInputD;
			DepthCheckDeltaPx = StereoRefine.MedianDeltaPx;
			DepthCheckDispPx = StereoRefine.MedianDispPx;
			DepthCheckRatio = FMath::Abs(StereoRefine.MedianDeltaPx) / StereoRefine.MedianDispPx;
		}
		else
		{
			PlaneNote += TEXT("；深度自检不可用（墨迹三角化点不够）");
		}
	}

	// ---------- 定案分数（只作诊断；只有兜底路径靠它把关） ----------
	{
		FMatchCtx StatsCtx = Ctx;
		if (MaskLF.W > 0 && MaskRF.W > 0 && MaskLF.InkIdx.Num() >= Options.MinInkSamples && MaskRF.InkIdx.Num() >= Options.MinInkSamples)
		{
			StatsCtx.L = &MaskLF;
			StatsCtx.R = &MaskRF;
			Out.InkPixelsLeft = MaskLF.InkIdx.Num();
			Out.InkPixelsRight = MaskRF.InkIdx.Num();
		}
		FinalStats = Evaluate(StatsCtx, FinalN, FinalD);
	}

	if (!bCornerSolved && FinalStats.Score < Options.MinMatchScore)
	{
		Out.Error = FString::Printf(TEXT("对齐分数过低（%.2f < %.2f，NCC %.2f，覆盖 %.0f%%）：两目可能没看到同一块纸，或画面太糊%s"),
			FinalStats.Score, Options.MinMatchScore, FinalStats.NCC, FinalStats.Coverage * 100.0f, *PlaneNote);
		return false;
	}

			return true;
		};

		if (!RunLegacySolve())
		{
			return false;
		}
	}

	Out.MatchScore = FinalStats.Score;
	Out.MatchCoverage = FinalStats.Coverage;
	Out.MatchNCC = FinalStats.NCC;
	Out.MatchSamples = FinalStats.Samples;
	Out.InkInlierRatio = DispPlane.InkInlierRatio;
	Out.DepthDisagreementRatio = bDepthCheckAvailable ? DepthCheckRatio : -1.0f;
	Out.bDepthSelfCheckPassed = !bDepthCheckAvailable || DepthCheckRatio <= Options.MaxDepthDisagreementRatio;

	// ---------- 假成功闸门：两目墨迹必须真的对齐 ----------
	// 分数/覆盖率/NCC ≈ 0 说明掩膜里没有墨，或两目完全对不上。旧代码在主路径（稠密视差）上
	// 跳过了这一步，于是「对准空白桌面」也能靠几何量发布成功（真机录屏 1:11）。
	if (FinalStats.Samples <= 0
		|| FinalStats.NCC < Options.MinMatchNCC
		|| FinalStats.Coverage < Options.MinMatchCoverage)
	{
		Out.Error = FString::Printf(
			TEXT("两目墨迹没有对齐（样本 %d，NCC %.2f，覆盖 %.0f%%；下限 NCC %.2f / 覆盖 %.0f%%）：这一帧没有可信的墨迹对应，不发布纸面%s"),
			FinalStats.Samples, FinalStats.NCC, FinalStats.Coverage * 100.0f,
			Options.MinMatchNCC, Options.MinMatchCoverage * 100.0f, *PlaneNote);
		Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
		Out.Diagnostic = Out.Error;
		return false;
	}

	// 兜底路径仍然用「对齐分数」这把更严的尺子
	if (!bDispSolved && !bCornerSolved && FinalStats.Score < Options.MinMatchScore)
	{
		Out.Error = FString::Printf(TEXT("对齐分数过低（%.2f < %.2f，NCC %.2f，覆盖 %.0f%%）：两目可能没看到同一块纸，或画面太糊%s"),
			FinalStats.Score, Options.MinMatchScore, FinalStats.NCC, FinalStats.Coverage * 100.0f, *PlaneNote);
		Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
		Out.Diagnostic = Out.Error;
		return false;
	}

	// ---------- 深度自检闸门 ----------
	// 两路深度（块匹配 vs 逐点 NCC 三角化）差超过 5%，说明平面/几何有系统性错误：
	// 这一帧发布出去，准星、识别圈、3D 字会整体浮空或陷进纸里，宁可让玩家再扫一次。
	if (bDepthCheckAvailable && DepthCheckRatio > Options.MaxDepthDisagreementRatio)
	{
		Out.Error = FString::Printf(
			TEXT("深度自检不通过：稠密视差 D %.2f cm 与墨迹三角化视差（偏移中位 %+.1f px / 预测 %.1f px）相对偏差 %.1f%%（上限 %.0f%%）：内参/基线/相对旋转或平面有系统性误差，不发布这一帧%s"),
			DepthCheckDepthCm, DepthCheckDeltaPx, DepthCheckDispPx,
			DepthCheckRatio * 100.0f, Options.MaxDepthDisagreementRatio * 100.0f, *PlaneNote);
		Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
		Out.Diagnostic = Out.Error;
		return false;
	}

	// ---------- 定案：纸面在世界里的位姿 ----------
	const FQuat QL = Left.CameraRotationWorld;
	const FVector PL = Left.CameraPositionWorld;
	const FQuat QLInv = QL.Inverse();

	// 归正时用的重锚点（左相机系）：纸面必须落在这个点上，扳法线才不会把纸挪走。
	// 优先用真实量到的表面点均值（视差内点 / 角点内点 / 掩膜点），一条都没有才退回采集框中心射线。
	FVector AnchorCam = FVector::ZeroVector;
	if (bHasFinalAnchor)
	{
		AnchorCam = FinalAnchorCam;
	}
	else
	{
		// 一条三维点都没拿到：用「墨迹质心」的射线求交当锚点。墨一定在纸上，
		// 比采集框中心可靠得多 —— 采集框里经常有一半是桌面/键盘，锚点会跑到纸外面去。
		FVector AnchorDir = FVector::ZeroVector;
		if (MaskLC.W > 0 && MaskLC.InkIdx.Num() >= Options.MinInkSamples)
		{
			double SumX = 0.0;
			double SumY = 0.0;
			for (int32 Idx : MaskLC.InkIdx)
			{
				SumX += static_cast<double>(Idx % MaskLC.W) + 0.5;
				SumY += static_cast<double>(Idx / MaskLC.W) + 0.5;
			}
			const double InvCount = 1.0 / static_cast<double>(MaskLC.InkIdx.Num());
			AnchorDir = CamL.RayDir(
				static_cast<float>(SumX * InvCount) * MaskLC.ScaleX,
				static_cast<float>(SumY * InvCount) * MaskLC.ScaleY);
		}
		if (AnchorDir.IsNearlyZero())
		{
			const float MidU = 0.5f * (RoiMinUV.X + RoiMaxUV.X) * Left.Width;
			const float MidV = 0.5f * (RoiMinUV.Y + RoiMaxUV.Y) * Left.Height;
			AnchorDir = CamL.RayDir(MidU, MidV);
		}
		const float MidDen = static_cast<float>(FVector::DotProduct(FinalN, AnchorDir));
		if (FMath::Abs(MidDen) < 1e-4f)
		{
			Out.Error = TEXT("采集区域中心射线与纸面几乎平行，无法定位纸面");
			return false;
		}
		AnchorCam = AnchorDir * (FinalD / MidDen);
	}

	// ---------- 朝向先验：平放桌面 / 贴在墙上 两种都要支持 ----------
	// 平放：纸面水平，法线≈世界下方；贴墙/画板：纸面竖直，法线≈世界水平方向。
	// 旧逻辑只认「法线必须朝下」，墙上纸的法线与世界下方差 90°，会被直接判失败。
	// 两类之间（30°~60°、120°~180°）既不水平也不竖直：要么纸斜靠在支架上，要么把桌面/背景当成了纸，拒绝。
	FVector N = FinalN;   // 左相机系，背离相机
	float D = FinalD;     // 相机到平面的垂直距离（cm）

	// 扳正前的倾角永远算一遍：日志/落盘里能区分「自由解本来就准」和「靠扳正救回来」，
	// 排查「准星贴不上纸」时这两个结论的后续动作完全不同。
	const FVector DownInCam = QLInv.RotateVector(FVector(0.0f, 0.0f, -1.0f)).GetSafeNormal();
	const float PreSnapTiltDeg = static_cast<float>(FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(
		static_cast<float>(FVector::DotProduct(N, DownInCam)), -1.0f, 1.0f))));
	Out.PreSnapGravityTiltDeg = PreSnapTiltDeg;
	Out.bGravitySnapped = false;

	if (bUseGravityPrior)
	{
		const float GravityTiltDeg = PreSnapTiltDeg;

		if (GravityTiltDeg <= Options.FlatMaxTiltDeg)
		{
			// 平放在桌面：纸面水平 → 法线扳到世界下方
			if (Options.bSnapPlaneNormalToGravity && GravityTiltDeg > 0.05f)
			{
				// 位置不动、只把法线扳正：D = N · 锚点（都在左相机系里），纸面不整体平移
				N = DownInCam;
				D = static_cast<float>(FVector::DotProduct(N, AnchorCam));
				Out.bGravitySnapped = true;
				PlaneNote += FString::Printf(TEXT("；朝向约束（平放）：法线由偏离世界下方 %.1f° 归正"),
					GravityTiltDeg);
			}
		}
		else if (GravityTiltDeg >= Options.VerticalMinTiltDeg && GravityTiltDeg <= Options.VerticalMaxTiltDeg)
		{
			// 贴在墙上/画板上：纸面竖直 → 法线去掉相机系里世界"上"的分量，只保留水平方向
			const FVector UpInCam = QLInv.RotateVector(FVector(0.0f, 0.0f, 1.0f)).GetSafeNormal();
			FVector HorizontalN = N - UpInCam * static_cast<float>(FVector::DotProduct(N, UpInCam));
			if (HorizontalN.SizeSquared() < 1e-4f)
			{
				Out.Error = FString::Printf(
					TEXT("纸面法线几乎是竖直的、但又不是水平纸面（与下方夹角 %.1f°），无法判断是平放还是贴墙。正对纸面再试%s"),
					GravityTiltDeg, *PlaneNote);
				return false;
			}
			HorizontalN.Normalize();
			const float SnapDeg = static_cast<float>(FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(
				static_cast<float>(FVector::DotProduct(N, HorizontalN)), -1.0f, 1.0f))));
			if (Options.bSnapPlaneNormalToGravity)
			{
				N = HorizontalN;
				D = static_cast<float>(FVector::DotProduct(N, AnchorCam));
				Out.bGravitySnapped = true;
				PlaneNote += FString::Printf(TEXT("；朝向约束（贴墙）：法线由偏离水平方向 %.1f° 归正"), SnapDeg);
			}
		}
		else
		{
			Out.Error = FString::Printf(
				TEXT("纸面法线与世界下方夹角 %.1f°：既不像平放在桌面（≤%.0f°）也不像贴在墙上（%.0f~%.0f°）。正对纸面、把纸和字放满按框周围再试%s"),
				GravityTiltDeg, Options.FlatMaxTiltDeg, Options.VerticalMinTiltDeg, Options.VerticalMaxTiltDeg, *PlaneNote);
			return false;
		}

		if (!Options.bSnapPlaneNormalToGravity)
		{
			PlaneNote += TEXT("；朝向约束：已关闭扳正，仅校验区间（法线保持自由解）");
		}
	}

	UE_LOG(LogTemp, Log,
		TEXT("[CalliStereo] 朝向先验：扳正前偏离世界下方 %.1f°（平放≤%.0f°，贴墙 %.0f~%.0f°），扳正=%s%s"),
		PreSnapTiltDeg, Options.FlatMaxTiltDeg, Options.VerticalMinTiltDeg, Options.VerticalMaxTiltDeg,
		Out.bGravitySnapped ? TEXT("是") : TEXT("否"), *PlaneNote);

	const FVector NWorld = QL.RotateVector(N).GetSafeNormal();

	Out.PlaneDistanceCm = D;
	Out.PlaneNormalWorld = NWorld;
	Out.NormalVsUpDegrees = static_cast<float>(FMath::RadiansToDegrees(
		FMath::Acos(FMath::Clamp(static_cast<float>(FVector::DotProduct(NWorld, FVector(0.0f, 0.0f, 1.0f))), -1.0f, 1.0f))));

	// 纸面两轴：N 背离相机，所以它本身就是「纸背面的外法线」= 本 Actor 的局部 +X
	// （CalliScanActor 把源图平面放在 +X、把平面法线设成 -X，即 -X 朝向观者）
	const FVector XAxis = NWorld;
	FVector Origin = FVector::ZeroVector;
	FVector YAxis = FVector(0.0f, 1.0f, 0.0f);
	FVector ZAxis = FVector(0.0f, 0.0f, 1.0f);
	float HalfY = 1.0f;
	float HalfZ = 1.0f;
	float QuadPixelLenY = 0.0f;
	float QuadPixelLenZ = 0.0f;

	// 纸面里的「画面水平方向」：相机右轴投到纸面上（重力归正会改法线，所以每次重算）
	const FVector RightWorld = QL.RotateVector(FVector(0.0f, 1.0f, 0.0f));
	FVector RightInPlane = RightWorld - XAxis * FVector::DotProduct(RightWorld, XAxis);
	if (RightInPlane.SizeSquared() < 1e-4f)
	{
		Out.Error = TEXT("视线几乎贴着纸面（纸面投影退化成一条线），换个角度重扫");
		return false;
	}
	RightInPlane.Normalize();

	// 纸轮廓识别：认得出来就按纸边做 1:1 矩形（尺寸最准）；认不出来（例如纸平放在暖色地板上、
	// 纸和地板饱和度太接近）**不算致命**——落点由平面 (N,D) 决定，平面是准的就能贴上去，
	// 只是覆盖范围退回采集框 footprint。旧代码在这里直接失败，导致地面场景整帧被丢弃。
	//
	// 注意：这一步只看左目图 + 采集框，和平面是怎么解出来的无关（稠密视差 / 角点 / 掩膜兜底都行）。
	// 21:xx 真机那次「稠密视差失败 → 角点兜底成功」的帧里，纸轮廓根本没被尝试过，
	// bPaperOutlineFound 一直是 false，于是被「认不出纸轮廓就不出字」的闸门全拦了 —— 扫描直接扫不出来。
	FPaperQuadImage PaperQuad;
	FString PaperQuadError;
	bool bPaperQuadReady = false;
	// 识别区域是否来自「墨锚」（= 区域是写字块，不是整张纸）：物理闸门要按字块尺度放行
	bool bInkAnchored = false;
	// 墨锚的一句话诊断（成功路径的 Diagnostic 在函数末尾会被重写，必须先存下来再追加）
	FString InkNote;
	{
		const bool bBuilt = BuildPaperQuad(Left, RoiMinUV, RoiMaxUV, Options, PaperQuad, PaperQuadError);
		bPaperQuadReady = bBuilt && PaperQuad.Hull.Num() >= 8;
		// 纸把采集框铺满时轮廓必然触到框边、拿不到完整纸边——但用户本来就是按纸边收紧框的，
		// 这时采集框就是纸：照常出字，覆盖范围走 footprint。
		Out.bPaperOutlineFound = bPaperQuadReady || PaperQuad.bFillsRoi;
		if (bBuilt && !bPaperQuadReady)
		{
			PaperQuadError = FString::Printf(TEXT("纸的凸包点太少（%d < 8），轮廓不可信"), PaperQuad.Hull.Num());
		}
	}

	// ---------- 以墨为锚：识别区域 = 写字的那一块 ----------
	// 真机上纸经常比地板/桌面暗（头显挡住环境光，纸落在阴影里）：本帧实测 ROI 的 V75=0.24（纸），
	// V95=0.64（地板），而「亮 + 低饱和」的纸掩膜是拿 V95 当基准的，于是一定选到地板——
	// 重采样图里全是地砖和木桌边，字块自然全错（"桌子边缘被 3D 化"的根因也在这里）。
	// 但「墨」永远是「比周围暗」的，和曝光无关；胶水里已经算好了墨点，直接拿它当锚：
	// 用墨点的凸包当识别区域，纸边完全不参与。
	if (Options.bUseInkAnchoredRegion && MaskLC.InkIdx.Num() >= 60)
	{
		TArray<int32> ClusterIdx;
		FString ClusterDetail;
		// 工作像素的实际尺寸：平面上 1 个工作像素对应的毫米数（用深度 + 焦距推，和光照无关）
		const float MmPerWorkPx = (D * 10.0f)
			/ FMath::Max(1.0f, CamL.F.X / FMath::Max(1e-3f, MaskLC.ScaleX));
		const bool bClusterOk = SelectGlyphCluster(MaskLC, MmPerWorkPx,
			Options.bEnableGlyphnessFilter ? Options.GlyphnessMinScore : 0.0f,
			ClusterIdx, ClusterDetail);

		// ---------- 合并同一页里相邻的墨簇 ----------
		// SelectGlyphCluster 只返回「最像字的那一块」：一页竖排小楷会被拆成很多块，
		// 每帧选中的那一块不同，识别区域的物理尺寸就在帧之间从 5.8cm 跳到 60.7cm（真机 2.log），
		// 于是同一个字被做两次、字块大小不一、位置整体偏移。
		// 这里把离它不远（InkClusterMergeGapCm）的墨点并进来，整页字迹算一个区域；
		// 面积涨幅超过上限就当作并进了杂物（笔/手/桌边），退回原来的区域。
		if (Options.bInkRegionUseAllClusters && ClusterIdx.Num() > 0)
		{
			// A 方案：不做「挑一块」——识别区域就是视野里所有墨迹
			ClusterIdx = MaskLC.InkIdx;
			ClusterDetail += TEXT("；区域=视野内全部墨迹");
		}
		else if (bClusterOk && Options.bMergeInkClusters && Options.InkClusterMergeGapCm > 0.0f
			&& ClusterIdx.Num() > 0)
		{
			const TArray<int32> BaseCluster = ClusterIdx;

			int32 MinX = MAX_int32, MinY = MAX_int32, MaxX = -1, MaxY = -1;
			auto GrowBounds = [&MinX, &MinY, &MaxX, &MaxY, MaskW = MaskLC.W](int32 Idx)
			{
				const int32 IX = Idx % MaskW;
				const int32 IY = Idx / MaskW;
				MinX = FMath::Min(MinX, IX);
				MaxX = FMath::Max(MaxX, IX);
				MinY = FMath::Min(MinY, IY);
				MaxY = FMath::Max(MaxY, IY);
			};
			for (int32 Idx : ClusterIdx)
			{
				GrowBounds(Idx);
			}

			const int64 BaseArea = static_cast<int64>(MaxX - MinX + 1) * static_cast<int64>(MaxY - MinY + 1);
			const int32 GapPx = FMath::Max(1,
				FMath::RoundToInt((Options.InkClusterMergeGapCm * 10.0f) / FMath::Max(1e-3f, MmPerWorkPx)));

			TArray<uint8> Taken;
			Taken.SetNumZeroed(MaskLC.W * MaskLC.H);
			for (int32 Idx : ClusterIdx)
			{
				Taken[Idx] = 1;
			}

			// 最多扩张 4 轮：每轮把包围盒外扩 GapPx 内的墨点并进来，直到不再增长
			int32 Pass = 0;
			int32 GrownPixels = 0;
			for (; Pass < 4; ++Pass)
			{
				const int32 SX0 = FMath::Max(0, MinX - GapPx);
				const int32 SX1 = FMath::Min(MaskLC.W - 1, MaxX + GapPx);
				const int32 SY0 = FMath::Max(0, MinY - GapPx);
				const int32 SY1 = FMath::Min(MaskLC.H - 1, MaxY + GapPx);

				int32 Added = 0;
				for (int32 Idx : MaskLC.InkIdx)
				{
					if (Taken[Idx])
					{
						continue;
					}
					const int32 IX = Idx % MaskLC.W;
					const int32 IY = Idx / MaskLC.W;
					if (IX < SX0 || IX > SX1 || IY < SY0 || IY > SY1)
					{
						continue;
					}
					Taken[Idx] = 1;
					ClusterIdx.Add(Idx);
					GrowBounds(Idx);
					++Added;
				}
				GrownPixels += Added;
				if (Added == 0)
				{
					break;
				}
			}

			const int64 NewArea = static_cast<int64>(MaxX - MinX + 1) * static_cast<int64>(MaxY - MinY + 1);
			const float MaxAreaRatio = FMath::Max(1.0f, Options.InkClusterMergeMaxAreaRatio);
			if (static_cast<float>(NewArea) > static_cast<float>(BaseArea) * MaxAreaRatio)
			{
				// 并进来的东西让区域暴涨 → 多半是笔/手/桌边，退回原来的字迹块
				ClusterIdx = BaseCluster;
				ClusterDetail += FString::Printf(TEXT("；墨簇合并放弃（区域涨到 %.1f 倍，超过上限 %.1f）"),
					static_cast<float>(NewArea) / FMath::Max(1.0f, static_cast<float>(BaseArea)), MaxAreaRatio);
			}
			else if (GrownPixels > 0)
			{
				ClusterDetail += FString::Printf(TEXT("；墨簇合并：并入 %d 像素（%d 轮），区域涨到 %.1f 倍"),
					GrownPixels, Pass,
					static_cast<float>(NewArea) / FMath::Max(1.0f, static_cast<float>(BaseArea)));
			}
		}

		TArray<FVector2D> Kept;
		Kept.Reserve(ClusterIdx.Num());
		for (int32 Idx : ClusterIdx)
		{
			const int32 IX = Idx % MaskLC.W;
			const int32 IY = Idx / MaskLC.W;
			Kept.Add(FVector2D((static_cast<float>(IX) + 0.5f) * MaskLC.ScaleX,
				(static_cast<float>(IY) + 0.5f) * MaskLC.ScaleY));
		}
		if (!bClusterOk)
		{
			Kept.Reset();
		}

		if (Kept.Num() >= 60)
		{
			// 凸包（原图像素坐标）
			Algo::Sort(Kept, [](const FVector2D& A, const FVector2D& B)
			{
				return (A.X < B.X) || (A.X == B.X && A.Y < B.Y);
			});
			auto Cross2 = [](const FVector2D& O, const FVector2D& A, const FVector2D& B) -> float
			{
				return static_cast<float>((A.X - O.X) * (B.Y - O.Y) - (A.Y - O.Y) * (B.X - O.X));
			};
			TArray<FVector2D> HullPts;
			HullPts.Reserve(Kept.Num());
			for (int32 I = 0; I < Kept.Num(); ++I)
			{
				while (HullPts.Num() >= 2
					&& Cross2(HullPts[HullPts.Num() - 2], HullPts[HullPts.Num() - 1], Kept[I]) <= 0.0f)
				{
					HullPts.Pop();
				}
				HullPts.Add(Kept[I]);
			}
			{
				const int32 LowerCount = HullPts.Num() + 1;
				for (int32 I = Kept.Num() - 2; I >= 0; --I)
				{
					while (HullPts.Num() >= LowerCount
						&& Cross2(HullPts[HullPts.Num() - 2], HullPts[HullPts.Num() - 1], Kept[I]) <= 0.0f)
					{
						HullPts.Pop();
					}
					HullPts.Add(Kept[I]);
				}
				if (HullPts.Num() > 1)
				{
					HullPts.Pop();
				}
			}

			// 写字区通常比纸小：最小外接矩形要留一圈余量，否则贴边的字会被切开
			if (HullPts.Num() >= 3)
			{
				FVector2D MinP = HullPts[0];
				FVector2D MaxP = HullPts[0];
				for (const FVector2D& P : HullPts)
				{
					MinP.X = FMath::Min(MinP.X, P.X);
					MaxP.X = FMath::Max(MaxP.X, P.X);
					MinP.Y = FMath::Min(MinP.Y, P.Y);
					MaxP.Y = FMath::Max(MaxP.Y, P.Y);
				}
				const float PadX = FMath::Max(8.0f, (MaxP.X - MinP.X) * Options.InkRegionPadRatio);
				const float PadY = FMath::Max(8.0f, (MaxP.Y - MinP.Y) * Options.InkRegionPadRatio);
				const FVector2D Center = (MinP + MaxP) * 0.5f;
				for (FVector2D& P : HullPts)
				{
					P.X += (P.X >= Center.X) ? PadX : -PadX;
					P.Y += (P.Y >= Center.Y) ? PadY : -PadY;
				}

				// 纸面填充色：取墨点包围盒内像素的中位亮度（真机上纸是暗的，填 245 会在框边造出假边）
				if (MaskLC.W > 0 && MaskLC.H > 0)
				{
					const int32 WX0 = FMath::Clamp(FMath::FloorToInt(MinP.X / MaskLC.ScaleX), 0, MaskLC.W - 1);
					const int32 WX1 = FMath::Clamp(FMath::CeilToInt(MaxP.X / MaskLC.ScaleX), WX0 + 1, MaskLC.W);
					const int32 WY0 = FMath::Clamp(FMath::FloorToInt(MinP.Y / MaskLC.ScaleY), 0, MaskLC.H - 1);
					const int32 WY1 = FMath::Clamp(FMath::CeilToInt(MaxP.Y / MaskLC.ScaleY), WY0 + 1, MaskLC.H);
					int64 AccR = 0;
					int64 AccG = 0;
					int64 AccB = 0;
					int32 Count = 0;
					for (int32 WY = WY0; WY < WY1; ++WY)
					{
						for (int32 WX = WX0; WX < WX1; ++WX)
						{
							const int32 SX = FMath::Clamp(FMath::FloorToInt((static_cast<float>(WX) + 0.5f) * MaskLC.ScaleX),
								0, Left.Width - 1);
							const int32 SY = FMath::Clamp(FMath::FloorToInt((static_cast<float>(WY) + 0.5f) * MaskLC.ScaleY),
								0, Left.Height - 1);
							const FColor& C = Left.Pixels[SY * Left.Width + SX];
							AccR += C.R;
							AccG += C.G;
							AccB += C.B;
							++Count;
						}
					}
					if (Count > 0)
					{
						PaperQuad.PaperRgb = FColor(static_cast<uint8>(AccR / Count), static_cast<uint8>(AccG / Count),
							static_cast<uint8>(AccB / Count), 255);
					}
				}

				PaperQuad.Hull = HullPts;
				// 裁剪多边形 = 同一块：纸外的地板/桌边一律不采样
				PaperQuad.ClipHull = HullPts;
				PaperQuad.bFillsRoi = false;
				bPaperQuadReady = true;
				bInkAnchored = true;
				Out.bPaperOutlineFound = true;
				PaperQuadError.Empty();
				InkNote = FString::Printf(TEXT("；识别区域=字迹块（%s，%d 边形）"),
					*ClusterDetail, HullPts.Num());
			}
		}
		else
		{
			InkNote = FString::Printf(TEXT("；字迹块不合格（%s），退回纸轮廓"), *ClusterDetail);
		}
	}

	if (bPaperQuadReady)
	{
		// ---------- 纸轮廓（掩膜凸包） ----------
		// 旧做法是「图像里最小外接矩形 → 四角射线∩平面」，但透视下矩形的像是梯形/四边形，
		// 图里的外接矩形会同时吃到两条边的外廓，解出 17.5 vs 27.3 cm 这种严重不等的对边。
		// 新做法：凸包逐点反投影到纸面 → 在纸面二维坐标里做最小外接矩形，5 帧实测 29.5~31.0 × 19.7~20.8 cm（≈A4）。
		const FPaperQuadImage& Quad = PaperQuad;

		// ---------- 纸面内的二维基（世界系） ----------
		const FVector PlaneY = RightInPlane;
		const FVector PlaneZ = FVector::CrossProduct(XAxis, PlaneY).GetSafeNormal();
		const FVector PlaneRef = PL + QL.RotateVector(N * D);   // 纸面上离相机最近的点，只作二维原点

		// ---------- 凸包逐点反投影到纸面 ----------
		TArray<FVector2D> Local;
		Local.Reserve(Quad.Hull.Num());
		for (const FVector2D& Pixel : Quad.Hull)
		{
			const FVector Dir = CamL.RayDir(static_cast<float>(Pixel.X), static_cast<float>(Pixel.Y));
			const float Den = static_cast<float>(FVector::DotProduct(N, Dir));
			if (FMath::Abs(Den) < 1e-4f)
			{
				continue;
			}
			const float T = D / Den;
			if (T < 6.0f || T > 200.0f)
			{
				continue;
			}
			const FVector WorldPoint = PL + QL.RotateVector(Dir * T);
			const FVector Rel = WorldPoint - PlaneRef;
			Local.Add(FVector2D(static_cast<float>(FVector::DotProduct(Rel, PlaneY)),
				static_cast<float>(FVector::DotProduct(Rel, PlaneZ))));
		}
		if (Local.Num() < 8)
		{
			Out.Error = TEXT("纸的轮廓点几乎都落不到纸面上（视线贴着纸），换个角度重扫");
			return false;
		}

		// ---------- 纸面二维最小外接矩形 ----------
		double BestArea = 1.0e30;
		FVector2D BestDir(1.0f, 0.0f);
		FVector2D BestNor(0.0f, 1.0f);
		double BestMinD = 0.0;
		double BestMaxD = 0.0;
		double BestMinN = 0.0;
		double BestMaxN = 0.0;
		for (int32 I = 0; I < Local.Num(); ++I)
		{
			const FVector2D P0 = Local[I];
			const FVector2D P1 = Local[(I + 1) % Local.Num()];
			const FVector2D Edge = P1 - P0;
			const double Len = Edge.Size();
			if (Len < 1.0e-4)
			{
				continue;
			}
			const FVector2D Dir(static_cast<float>(Edge.X / Len), static_cast<float>(Edge.Y / Len));
			const FVector2D Nor(-Dir.Y, Dir.X);

			double MinD = TNumericLimits<double>::Max();
			double MaxD = TNumericLimits<double>::Lowest();
			double MinN = TNumericLimits<double>::Max();
			double MaxN = TNumericLimits<double>::Lowest();
			for (const FVector2D& P : Local)
			{
				const double Pd = static_cast<double>(P.X) * Dir.X + static_cast<double>(P.Y) * Dir.Y;
				const double Pn = static_cast<double>(P.X) * Nor.X + static_cast<double>(P.Y) * Nor.Y;
				MinD = FMath::Min(MinD, Pd);
				MaxD = FMath::Max(MaxD, Pd);
				MinN = FMath::Min(MinN, Pn);
				MaxN = FMath::Max(MaxN, Pn);
			}
			const double Area = (MaxD - MinD) * (MaxN - MinN);
			if (Area < BestArea)
			{
				BestArea = Area;
				BestDir = Dir;
				BestNor = Nor;
				BestMinD = MinD;
				BestMaxD = MaxD;
				BestMinN = MinN;
				BestMaxN = MaxN;
			}
		}
		if (BestArea < 16.0)
		{
			Out.Error = TEXT("纸面二维轮廓退化成一条线，重扫");
			return false;
		}

		// (Pd,Pn) 是沿 (BestDir,BestNor) 的投影，必须先用这两个方向换回平面基 (PlaneY,PlaneZ) 再落到世界系。
		// 直接拿 Pd/Pn 当 PlaneY/PlaneZ 的系数会差一个旋转（实测纸面中心会偏十几厘米，方向也会歪）。
		auto RectPoint = [&](double Pd, double Pn) -> FVector
		{
			const FVector2D C2 = BestDir * static_cast<float>(Pd) + BestNor * static_cast<float>(Pn);
			return PlaneRef + PlaneY * C2.X + PlaneZ * C2.Y;
		};
		FVector Corners[4];
		Corners[0] = RectPoint(BestMinD, BestMinN);
		Corners[1] = RectPoint(BestMaxD, BestMinN);
		Corners[2] = RectPoint(BestMaxD, BestMaxN);
		Corners[3] = RectPoint(BestMinD, BestMaxN);

		// ---------- 纸的两条边 → 面内正交基 ----------
		const float LenA = 0.5f * ((Corners[1] - Corners[0]).Size() + (Corners[2] - Corners[3]).Size());
		const float LenB = 0.5f * ((Corners[2] - Corners[1]).Size() + (Corners[3] - Corners[0]).Size());
		if (LenA < 4.0f || LenB < 4.0f)
		{
			Out.Error = FString::Printf(TEXT("纸在 3D 里只有 %.0f × %.0f cm，太小了：走近一点或把框放大"),
				LenA, LenB);
			return false;
		}
		const FVector EdgeADir = ((Corners[1] - Corners[0]) + (Corners[2] - Corners[3])).GetSafeNormal();
		const FVector EdgeBDir = ((Corners[2] - Corners[1]) + (Corners[3] - Corners[0])).GetSafeNormal();

		// 哪条边更接近「画面的水平方向」就作为输出图的宽（Y 轴）
		const bool bAIsY = FMath::Abs(FVector::DotProduct(EdgeADir, RightInPlane))
			>= FMath::Abs(FVector::DotProduct(EdgeBDir, RightInPlane));
		const FVector YDir = bAIsY ? EdgeADir : EdgeBDir;
		YAxis = (FVector::DotProduct(YDir, RightInPlane) >= 0.0f) ? YDir : -YDir;
		ZAxis = FVector::CrossProduct(XAxis, YAxis).GetSafeNormal();

		Origin = 0.25f * (Corners[0] + Corners[1] + Corners[2] + Corners[3]);
		float MaxY = 0.0f;
		float MaxZ = 0.0f;
		for (int32 Corner = 0; Corner < 4; ++Corner)
		{
			const FVector Rel = Corners[Corner] - Origin;
			MaxY = FMath::Max(MaxY, FMath::Abs(static_cast<float>(FVector::DotProduct(Rel, YAxis))));
			MaxZ = FMath::Max(MaxZ, FMath::Abs(static_cast<float>(FVector::DotProduct(Rel, ZAxis))));
		}
		// 外扩 2%：防止纸边压线把最外侧笔画切掉
		HalfY = FMath::Max(1.0f, MaxY * 1.02f);
		HalfZ = FMath::Max(1.0f, MaxZ * 1.02f);

		// 像素长度用同一组 3D 角点投影回图像来算：透视缩放在每条边上各算各的，1:1 采样才不会把纸压扁
		FVector2D Pixels[4];
		bool bPixelOk = true;
		for (int32 Corner = 0; Corner < 4; ++Corner)
		{
			const FVector CamPoint = QLInv.RotateVector(Corners[Corner] - PL);
			Pixels[Corner] = CamL.Project(CamPoint);
			if (Pixels[Corner].X < -1.0e8f)
			{
				bPixelOk = false;
			}
		}
		if (bPixelOk)
		{
			const float PixA = 0.5f * ((Pixels[1] - Pixels[0]).Size() + (Pixels[2] - Pixels[3]).Size());
			const float PixB = 0.5f * ((Pixels[2] - Pixels[1]).Size() + (Pixels[3] - Pixels[0]).Size());
			QuadPixelLenY = bAIsY ? PixA : PixB;
			QuadPixelLenZ = bAIsY ? PixB : PixA;
		}

		PlaneNote += FString::Printf(TEXT("；纸矩形 %.1f × %.1f cm（图中 %.0f × %.0f px）"),
			2.0f * HalfY, 2.0f * HalfZ, QuadPixelLenY, QuadPixelLenZ);
		if (!PaperQuad.GateNote.IsEmpty())
		{
			PlaneNote += FString::Printf(TEXT("；%s"), *PaperQuad.GateNote);
		}
	}
	else
	{
		// 退回采集框 footprint：原点 = 采集框中心射线 ∩ 平面，面内朝向 = 相机右/上。
		// 两种情况会走到这：① 稠密视差失败，平面来自角点/掩膜兜底；② 平面解出来了但认不出纸轮廓
		// （地面暖色地板很常见）。② 时平面仍然可信，墨迹照样能落到正确位置。
		if (!PaperQuadError.IsEmpty())
		{
			if (PaperQuad.bFillsRoi)
			{
				PlaneNote += TEXT("；纸铺满了采集框（按框当纸，覆盖范围 = 采集框）");
			}
			else
			{
				PlaneNote += FString::Printf(TEXT("；认不出纸轮廓（%s），退回采集框 footprint"), *PaperQuadError);
			}
		}
		Origin = PL + QL.RotateVector(AnchorCam);
		YAxis = RightInPlane;
		ZAxis = FVector::CrossProduct(XAxis, YAxis).GetSafeNormal();

		const float CornerU[4] = { RoiMinUV.X, RoiMaxUV.X, RoiMaxUV.X, RoiMinUV.X };
		const float CornerV[4] = { RoiMinUV.Y, RoiMinUV.Y, RoiMaxUV.Y, RoiMaxUV.Y };

		float MinLocalY = TNumericLimits<float>::Max();
		float MaxLocalY = TNumericLimits<float>::Lowest();
		float MinLocalZ = TNumericLimits<float>::Max();
		float MaxLocalZ = TNumericLimits<float>::Lowest();

		for (int32 Corner = 0; Corner < 4; ++Corner)
		{
			const FVector Dir = CamL.RayDir(CornerU[Corner] * Left.Width, CornerV[Corner] * Left.Height);
			const float Den = static_cast<float>(FVector::DotProduct(N, Dir));
			if (FMath::Abs(Den) < 1e-4f)
			{
				Out.Error = TEXT("采集区域角点射线与纸面平行");
				return false;
			}
			const FVector Point = PL + QL.RotateVector(Dir * (D / Den));
			const FVector Rel = Point - Origin;
			const float LocalY = static_cast<float>(FVector::DotProduct(Rel, YAxis));
			const float LocalZ = static_cast<float>(FVector::DotProduct(Rel, ZAxis));
			MinLocalY = FMath::Min(MinLocalY, LocalY);
			MaxLocalY = FMath::Max(MaxLocalY, LocalY);
			MinLocalZ = FMath::Min(MinLocalZ, LocalZ);
			MaxLocalZ = FMath::Max(MaxLocalZ, LocalZ);
		}

		// 采集框在纸面上的真实范围是「偏心的四边形」——框中心射线不一定穿过它的几何中心
		// （斜着看、透视压缩时会差很多）。旧代码把 Origin（框中心射线交点）当中心、
		// 范围取 |Min|/|Max| 里较大的那个，等于把覆盖范围**放大一倍**：
		// 真机就是靠这条路径解出「纸面 73.2 × 51.1 cm」，墨迹被摊开成两倍大，
		// 边缘落到身体两侧/身后（用户描述：方位差不多，距离在 1 米内变）。
		// 这里改成：原点搬到四点几何中心，半宽取真实跨度的一半。
		const float CenterLocalY = 0.5f * (MinLocalY + MaxLocalY);
		const float CenterLocalZ = 0.5f * (MinLocalZ + MaxLocalZ);
		Origin += YAxis * CenterLocalY + ZAxis * CenterLocalZ;
		HalfY = FMath::Max(1.0f, 0.5f * (MaxLocalY - MinLocalY) * 1.03f);
		HalfZ = FMath::Max(1.0f, 0.5f * (MaxLocalZ - MinLocalZ) * 1.03f);
	}

	const FRotator PaperRot = FRotationMatrix::MakeFromXZ(XAxis, ZAxis).Rotator();
	Out.PaperWorld = FTransform(PaperRot, Origin);

	// ---------- 定比例 ----------
	float MmPerPixel = 1.0f;
	if (QuadPixelLenY > 2.0f && QuadPixelLenZ > 2.0f)
	{
		// 纸的物理尺寸 / 纸在图里的像素尺寸 = 1:1 采样比例。
		// 取 min 而不是 max：斜视时两根轴的采样率不同（被压扁的那根每毫米像素更少），
		// max 会按「更糊的那根轴」把整幅图一起降采样，白白丢掉另一半分辨率；
		// min 只把粗轴插值放大，细轴的真实像素全部保留。总像素由下面的 MaxPixels 兜底。
		const float MmY = (2.0f * HalfY * 10.0f) / QuadPixelLenY;
		const float MmZ = (2.0f * HalfZ * 10.0f) / QuadPixelLenZ;
		MmPerPixel = FMath::Clamp(FMath::Min(MmY, MmZ), 0.2f, 3.0f);
	}
	else
	{
		// 兜底：输出宽度约等于采集区域的源像素宽度
		const float RoiPixelWidth = FMath::Max(1.0f, (RoiMaxUV.X - RoiMinUV.X) * Left.Width);
		MmPerPixel = FMath::Clamp((2.0f * HalfY * 10.0f) / RoiPixelWidth, 0.2f, 3.0f);
	}

	int32 OutWidth = 0;
	int32 OutHeight = 0;
	const int32 MaxPixels = 1600000;
	for (int32 Guard = 0; Guard < 20; ++Guard)
	{
		OutWidth = FMath::Max(8, FMath::CeilToInt(2.0f * HalfY * 10.0f / MmPerPixel));
		OutHeight = FMath::Max(8, FMath::CeilToInt(2.0f * HalfZ * 10.0f / MmPerPixel));
		if (OutWidth * OutHeight <= MaxPixels)
		{
			break;
		}
		MmPerPixel *= 1.2f;
	}

	Out.MmPerPixel = MmPerPixel;
	Out.RectifiedWidth = OutWidth;
	Out.RectifiedHeight = OutHeight;
	Out.PaperWidthCm = static_cast<float>(OutWidth) * MmPerPixel * 0.1f;
	Out.PaperHeightCm = static_cast<float>(OutHeight) * MmPerPixel * 0.1f;

	// ---------- 纸面矩形与墨迹包围盒自洽 ----------
	// 按「整张纸轮廓」出区域时（非墨锚），墨迹必须落在纸矩形里。
	// 墨迹整体跑到矩形外，说明这一帧认出来的「纸」其实是桌面/键盘/墙角的亮区，
	// 纸和字不是同一个东西 —— 继续发布就会把字块摆到错误表面上。
	if (bPaperQuadReady && !bInkAnchored && MaskLC.InkIdx.Num() >= 60)
	{
		float MinLY = TNumericLimits<float>::Max();
		float MaxLY = TNumericLimits<float>::Lowest();
		float MinLZ = TNumericLimits<float>::Max();
		float MaxLZ = TNumericLimits<float>::Lowest();
		int32 Count = 0;
		for (int32 Idx : MaskLC.InkIdx)
		{
			const float U = (static_cast<float>(Idx % MaskLC.W) + 0.5f) * MaskLC.ScaleX;
			const float V = (static_cast<float>(Idx / MaskLC.W) + 0.5f) * MaskLC.ScaleY;
			const FVector Dir = CamL.RayDir(U, V);
			const float Den = static_cast<float>(FVector::DotProduct(N, Dir));
			if (Den < 1.0e-3f)
			{
				continue;
			}
			const FVector WorldPoint = PL + QL.RotateVector(Dir * (D / Den));
			const FVector Rel = WorldPoint - Origin;
			const float LY = static_cast<float>(FVector::DotProduct(Rel, YAxis));
			const float LZ = static_cast<float>(FVector::DotProduct(Rel, ZAxis));
			MinLY = FMath::Min(MinLY, LY);
			MaxLY = FMath::Max(MaxLY, LY);
			MinLZ = FMath::Min(MinLZ, LZ);
			MaxLZ = FMath::Max(MaxLZ, LZ);
			++Count;
		}

		if (Count > 0)
		{
			// 10% 余量：纸边的抗锯齿/墨迹外扩会略微越过纸轮廓
			const float PadY = HalfY * 0.10f;
			const float PadZ = HalfZ * 0.10f;
			const bool bInsidePaper = MinLY >= -HalfY - PadY && MaxLY <= HalfY + PadY
				&& MinLZ >= -HalfZ - PadZ && MaxLZ <= HalfZ + PadZ;
			const bool bInkFitsPaper = (MaxLY - MinLY) <= 2.0f * HalfY * 1.15f
				&& (MaxLZ - MinLZ) <= 2.0f * HalfZ * 1.15f;
			if (!bInsidePaper || !bInkFitsPaper)
			{
				Out.Error = FString::Printf(
					TEXT("纸面矩形与墨迹包围盒不自洽：纸矩形 %.1f × %.1f cm，墨迹在纸面坐标里 右[%.1f,%.1f] / 上[%.1f,%.1f] cm（纸半宽 %.1f / 半高 %.1f）：认出来的「纸」和字不在同一块表面上，重扫%s"),
					Out.PaperWidthCm, Out.PaperHeightCm, MinLY, MaxLY, MinLZ, MaxLZ, HalfY, HalfZ, *PlaneNote);
				Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
				Out.Diagnostic = Out.Error;
				return false;
			}
		}
	}

	// ---------- 物理合理性检查 ----------
	// 真机实测过的"假成功"：采集框框进键盘/桌面时，纹理也能对上，解出「纸面 47 米大、距离 99.7 cm」。
	// 这种结果会直接把字块缩到几十米，必须挡在识别之前。
	const float Aspect = Out.PaperWidthCm / FMath::Max(1.0f, Out.PaperHeightCm);

	// 纸不可能比相机在这个距离上的视场还大：真机假成功的典型就是「框进地板/桌面，
	// 解出 73.2 × 51.1 cm」——那会把墨迹摊到两倍大、边缘甩到身体两侧/身后。
	const float FootprintWcm = D * (static_cast<float>(CamL.W) / FMath::Max(1.0f, CamL.F.X));
	const float FootprintHcm = D * (static_cast<float>(CamL.H) / FMath::Max(1.0f, CamL.F.Y));

	// 视场上限要按「斜视」放大：纸平放在桌上、人低头看，视线和纸法线本来就有夹角，
	// 纸面上能看到的范围是「垂直视线截面」的 1/cos 倍。
	// 2.log 13:43:25~13:43:39 实录：连续 9 帧其实是好解（内点 76~93%、残差 0.3~0.6cm），
	// 只因为识别区域比视场大了 6~37% 就被判「不合理」，每帧重抓重解 1.2 秒 → 玩家感觉「半天扫不出来」。
	//
	// 再加一条硬下限 40cm：双目 passthrough 的**竖直**视场很窄（17cm 距离上只有 ~24cm），
	// 而 A4/A3 的纸本来就有 25~30cm 高，低头看纸时纸的上下沿天然在视场外。
	// 2.log 14:23:45 实录：识别区域 16.4 × 26.7 cm（meta 里真实纸面 33.4 × 24.7 cm，尺寸完全对），
	// 只因 26.7 > 视场 23.9 被拒，连续 9 帧、16.2 秒才出第一个字。
	// 40cm 仍然挡得住「框进地板解出 73.2 × 51.1 cm」那种假成功（Options.MaxPaperSizeCm 也还在）。
	const FVector ViewDirWorld = QL.RotateVector(FVector::ForwardVector);
	const float ViewCos = FMath::Clamp(FMath::Abs(FVector::DotProduct(NWorld, ViewDirWorld)),
		FMath::Clamp(Options.MinViewCos, 0.05f, 1.0f), 1.0f);
	const float Foreshorten = 1.0f / ViewCos;
	const float ViewportMargin = 1.0f + FMath::Max(0.0f, Options.ViewportMarginRatio);
	const float MaxRegionWcm = FMath::Max(FootprintWcm * Foreshorten * ViewportMargin,
		Options.MinViewportRegionCm);
	const float MaxRegionHcm = FMath::Max(FootprintHcm * Foreshorten * ViewportMargin,
		Options.MinViewportRegionCm);

	// 墨锚模式下区域是写字块（不是纸），尺寸/长宽比要按字块放行
	const float MinRegionCm = bInkAnchored ? Options.MinInkRegionCm : Options.MinPaperSizeCm;
	const float MinRegionAspect = bInkAnchored ? Options.MinInkRegionAspect : Options.MinPaperAspect;
	const float MaxRegionAspect = bInkAnchored ? Options.MaxInkRegionAspect : Options.MaxPaperAspect;

	const bool bPlausible = D >= Options.MinPlaneDistanceCm && D <= Options.MaxPlaneDistanceCm
		&& Out.PaperWidthCm >= MinRegionCm && Out.PaperWidthCm <= Options.MaxPaperSizeCm
		&& Out.PaperHeightCm >= MinRegionCm && Out.PaperHeightCm <= Options.MaxPaperSizeCm
		&& Aspect >= MinRegionAspect && Aspect <= MaxRegionAspect
		&& Out.PaperWidthCm <= MaxRegionWcm
		&& Out.PaperHeightCm <= MaxRegionHcm;

	if (!bPlausible)
	{
		Out.Error = FString::Printf(
			TEXT("求解结果不合理（距离 %.1f cm，识别区域 %.1f × %.1f cm（该距离视场上限 %.1f × %.1f cm，斜视放大 %.2f 倍）；合理范围：距离 %.0f~%.0f cm、识别区域 %.0f~%.0f cm）：多半是把桌面/背景纹理当成墨迹对齐了，靠近并正对纸面、让纸和字占满指点头周围再注视停留一次"),
			D, Out.PaperWidthCm, Out.PaperHeightCm, MaxRegionWcm, MaxRegionHcm, Foreshorten,
			Options.MinPlaneDistanceCm, Options.MaxPlaneDistanceCm, MinRegionCm, Options.MaxPaperSizeCm);
		Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
		Out.Diagnostic = Out.Error;
		return false;
	}

	// ---------- 重采样成米制正视纸面图 ----------
	const float PxCm = MmPerPixel * 0.1f;
	const float GridHalfY = 0.5f * OutWidth * PxCm;
	const float GridHalfZ = 0.5f * OutHeight * PxCm;

	// ---------- 纸掩膜硬裁剪 ----------
	// 识别区域是「纸轮廓的最小外接矩形」，矩形四角必然伸出纸外；纸外那点桌面/键盘纹理
	// 只要偏暗就会被当成墨迹 3D 化（真机上就是键盘和桌边）。这里把纸掩膜（已腐蚀）的凸包
	// 投到纸面、栅格化成网格掩膜，纸外像素一律填纸面平均色——不产生任何笔画。
	TArray<uint8> PaperMask;
	if (Options.bUsePaperMask && bPaperQuadReady && PaperQuad.ClipHull.Num() >= 3)
	{
		TArray<FVector2D> Poly;   // 纸面网格坐标（cm，原点 = Origin）
		Poly.Reserve(PaperQuad.ClipHull.Num());
		for (const FVector2D& Pixel : PaperQuad.ClipHull)
		{
			const FVector Dir = CamL.RayDir(static_cast<float>(Pixel.X), static_cast<float>(Pixel.Y));
			const float Den = static_cast<float>(FVector::DotProduct(N, Dir));
			if (FMath::Abs(Den) < 1e-4f)
			{
				continue;
			}
			const float T = D / Den;
			if (T < 6.0f || T > 200.0f)
			{
				continue;
			}
			const FVector Rel = (PL + QL.RotateVector(Dir * T)) - Origin;
			Poly.Add(FVector2D(static_cast<float>(FVector::DotProduct(Rel, YAxis)),
				static_cast<float>(FVector::DotProduct(Rel, ZAxis))));
		}

		if (Poly.Num() >= 3)
		{
			// 外扩（沿多边形质心的径向推出去）：让裁剪线落在纸边外侧一点点，
			// 避免掩膜被字迹、折痕咬掉一块时把纸内侧的笔画一起切了。
			const float Dilate = FMath::Max(0.0f, Options.PaperMaskDilateCm);
			if (Dilate > 0.0f)
			{
				FVector2D Center2(0.0f, 0.0f);
				for (const FVector2D& P : Poly)
				{
					Center2 += P;
				}
				Center2 /= static_cast<float>(Poly.Num());
				for (FVector2D& P : Poly)
				{
					const FVector2D V = P - Center2;
					const float Len = static_cast<float>(V.Size());
					if (Len > 1.0e-3f)
					{
						P = Center2 + V * (1.0f + Dilate / Len);
					}
				}
			}

			PaperMask.SetNumZeroed(OutWidth * OutHeight);
			TArray<float> Xs;
			for (int32 PY = 0; PY < OutHeight; ++PY)
			{
				const float LocalZ = GridHalfZ - (PY + 0.5f) * PxCm;
				Xs.Reset();
				for (int32 I = 0; I < Poly.Num(); ++I)
				{
					const FVector2D& A = Poly[I];
					const FVector2D& B = Poly[(I + 1) % Poly.Num()];
					if ((A.Y <= LocalZ && B.Y > LocalZ) || (B.Y <= LocalZ && A.Y > LocalZ))
					{
						const float T = static_cast<float>((LocalZ - A.Y) / (B.Y - A.Y));
						Xs.Add(static_cast<float>(A.X) + T * static_cast<float>(B.X - A.X));
					}
				}
				if (Xs.Num() < 2)
				{
					continue;
				}
				Algo::Sort(Xs);
				for (int32 K = 0; K + 1 < Xs.Num(); K += 2)
				{
					int32 X0Px = FMath::CeilToInt((Xs[K] + GridHalfY) / PxCm - 0.5f);
					int32 X1Px = FMath::FloorToInt((Xs[K + 1] + GridHalfY) / PxCm - 0.5f);
					X0Px = FMath::Clamp(X0Px, 0, OutWidth - 1);
					X1Px = FMath::Clamp(X1Px, X0Px, OutWidth - 1);
					for (int32 PX = X0Px; PX <= X1Px; ++PX)
					{
						PaperMask[PY * OutWidth + PX] = 1;
					}
				}
			}

			// 栅格化几乎没覆盖网格 = 多边形退化（投影失败/纸面近乎贴着视线）：
			// 这时整张网格都会被填成纸色、一个字都出不来，必须丢掉掩膜而不是静默失败。
			int32 InsideCount = 0;
			for (uint8 MaskV : PaperMask)
			{
				InsideCount += (MaskV != 0) ? 1 : 0;
			}
			const float InsideRatio = static_cast<float>(InsideCount) /
				static_cast<float>(FMath::Max(1, OutWidth * OutHeight));
			if (InsideRatio < 0.20f)
			{
				PaperMask.Empty();
				PlaneNote += FString::Printf(TEXT("；纸掩膜栅格化只覆盖 %.0f%%（多边形退化），本次不做硬裁剪"),
					InsideRatio * 100.0f);
			}
			else
			{
				PlaneNote += FString::Printf(TEXT("；纸掩膜硬裁剪：纸内 %.0f%%"), InsideRatio * 100.0f);
			}
		}
	}

	Out.RectifiedPixels.SetNumUninitialized(OutWidth * OutHeight);
	int32 ValidPixels = 0;
	for (int32 PY = 0; PY < OutHeight; ++PY)
	{
		const float LocalZ = GridHalfZ - (PY + 0.5f) * PxCm;
		for (int32 PX = 0; PX < OutWidth; ++PX)
		{
			const float LocalY = -GridHalfY + (PX + 0.5f) * PxCm;
			const FVector WorldPoint = Origin + YAxis * LocalY + ZAxis * LocalZ;
			const FVector CamPoint = QLInv.RotateVector(WorldPoint - PL);

			if (CamPoint.X <= 1.0f)
			{
				// 填充纸面平均色而不是纯黑：黑块会被识别当作墨迹
				Out.RectifiedPixels[PY * OutWidth + PX] = PaperQuad.PaperRgb;
				continue;
			}

			const float U = static_cast<float>(CamL.C.X) + static_cast<float>(CamL.F.X) * CamPoint.Y / CamPoint.X;
			const float V = static_cast<float>(CamL.C.Y) - static_cast<float>(CamL.F.Y) * CamPoint.Z / CamPoint.X;

			if (U < 0.0f || V < 0.0f || U >= Left.Width - 1 || V >= Left.Height - 1)
			{
				Out.RectifiedPixels[PY * OutWidth + PX] = PaperQuad.PaperRgb;
				continue;
			}

			// RectValidRatio 仍然只衡量「网格有没有落在画面内」，所以先计数再判掩膜
			++ValidPixels;

			// 纸外：填纸面平均色（不是黑、也不是固定纸白），不产生任何笔画
			if (PaperMask.Num() > 0 && PaperMask[PY * OutWidth + PX] == 0)
			{
				Out.RectifiedPixels[PY * OutWidth + PX] = PaperQuad.PaperRgb;
				continue;
			}

			Out.RectifiedPixels[PY * OutWidth + PX] = SampleColor(Left.Pixels, Left.Width, Left.Height, U, V);
		}
	}

	Out.RectValidRatio = static_cast<float>(ValidPixels) / static_cast<float>(FMath::Max(1, OutWidth * OutHeight));
	if (Out.RectValidRatio < Options.MinRectValidRatio)
	{
		Out.Error = FString::Printf(
			TEXT("重采样只有 %.0f%% 的像素落在画面内（下限 %.0f%%）：解出的平面把纸放到了画面外，重扫一次"),
			Out.RectValidRatio * 100.0f, Options.MinRectValidRatio * 100.0f);
		Out.RectifiedPixels.Empty();
		Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
		Out.Diagnostic = Out.Error;
		return false;
	}

	Out.bSuccess = true;
	Out.SolveSeconds = static_cast<float>(FPlatformTime::Seconds() - StartSeconds);
	Out.Diagnostic = FString::Printf(
		TEXT("纸面求解成功：距离 %.1f cm，法线与上方夹角 %.1f°，基线 %.1f cm，时间戳差 %.1f ms，纸面 %.1f × %.1f cm（%.2f mm/px），重采样有效 %.0f%%"),
		Out.PlaneDistanceCm, Out.NormalVsUpDegrees, Out.BaselineCm, Out.TimestampDeltaMs,
		Out.PaperWidthCm, Out.PaperHeightCm, Out.MmPerPixel,
		Out.RectValidRatio * 100.0f);
	if (!bDispSolved)
	{
		Out.Diagnostic += FString::Printf(TEXT("；兜底路径分数 %.2f（NCC %.2f，覆盖 %.0f%%）"),
			Out.MatchScore, Out.MatchNCC, Out.MatchCoverage * 100.0f);
	}
	// 每帧自检：两路深度是否互相印证 + 平面内点有多少压在墨迹上
	if (bDepthCheckAvailable)
	{
		Out.Diagnostic += FString::Printf(
			TEXT("；深度自检：稠密 D %.2f cm vs 三角化（偏移中位 %+.1f px / 预测 %.1f px，偏差 %.1f%%）%s"),
			DepthCheckDepthCm, DepthCheckDeltaPx, DepthCheckDispPx, DepthCheckRatio * 100.0f,
			Out.bDepthSelfCheckPassed ? TEXT("通过") : TEXT("可疑"));
	}
	else
	{
		Out.Diagnostic += TEXT("；深度自检：不可用（三角化点不够）");
	}
	if (bDispSolved)
	{
		Out.Diagnostic += FString::Printf(TEXT("；平面内点墨迹占比 %.0f%%"), Out.InkInlierRatio * 100.0f);
	}
	if (bAutoTightened)
	{
		Out.Diagnostic += FString::Printf(
			TEXT("（采集框已自动收紧到 u[%.2f,%.2f] v[%.2f,%.2f]：摇杆没把框调小，这次用了自动识别的纸面范围）"),
			RoiMinUV.X, RoiMaxUV.X, RoiMinUV.Y, RoiMaxUV.Y);
	}
	Out.Diagnostic += FString::Printf(TEXT("；朝向：扳正前偏离世界下方 %.1f°，扳正=%s"),
		Out.PreSnapGravityTiltDeg, Out.bGravitySnapped ? TEXT("是") : TEXT("否"));
	Out.Diagnostic += PlaneNote;
	Out.Diagnostic += InkNote;

	// 调试：把平面本身的原始量也打出来 —— 排查「准星/框离纸几厘米」时，
	// 只有这几项能区分是「平面深度解错」还是「平面法线歪了绕锚点把纸抬降」：
	//   * 相机系 N/D：纸在相机前方多深（D 应等于真实距离）；
	//   * 锚点：归正时绕的那个点（它必须在纸上）；
	//   * 纸心世界坐标 / 世界平面偏移：和上一帧对比就能看出纸有没有被抬降。
	{
		const FVector PaperCenterWorld = Out.PaperWorld.GetLocation();
		Out.Diagnostic += FString::Printf(
			TEXT("；平面 相机系 N(%.3f,%.3f,%.3f) D %.2f cm / 锚点 %s / 纸心 %s / 世界偏移 %+.2f cm"),
			N.X, N.Y, N.Z, D, *AnchorCam.ToCompactString(), *PaperCenterWorld.ToCompactString(),
			FVector::DotProduct(NWorld, PaperCenterWorld));
	}

	UE_LOG(LogTemp, Log, TEXT("[CalliStereo] %s"), *Out.Diagnostic);
	return true;
}

bool CalliStereoPaper::Solve(const FCalliStereoEyeFrame& Left, const FCalliStereoEyeFrame& Right,
	const FVector2D& RoiMinUV, const FVector2D& RoiMaxUV, FCalliPaperSolution& Out,
	bool bUseGravityPrior)
{
	FCalliPaperSolveOptions Options;
	Options.bUseGravityPrior = bUseGravityPrior;
	return Solve(Left, Right, RoiMinUV, RoiMaxUV, Out, Options);
}
