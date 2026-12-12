#pragma once

#include "CoreMinimal.h"

/**
 * 提取与网格化共用的图像数学工具（头文件内联，避免跨模块依赖）。
 */
namespace CalliMath
{
	constexpr float INF_DIST = 1.0e20f;

	FORCEINLINE float Smoothstep01(float T)
	{
		T = FMath::Clamp(T, 0.f, 1.f);
		return T * T * (3.f - 2.f * T);
	}

	/** 双线性采样（边界钳制） */
	inline float BilinearSample(const TArray<float>& Img, int32 W, int32 H, float X, float Y)
	{
		const float CX = FMath::Clamp(X, 0.f, float(W - 1));
		const float CY = FMath::Clamp(Y, 0.f, float(H - 1));
		const int32 X0 = FMath::FloorToInt(CX);
		const int32 Y0 = FMath::FloorToInt(CY);
		const int32 X1 = FMath::Min(X0 + 1, W - 1);
		const int32 Y1 = FMath::Min(Y0 + 1, H - 1);
		const float FX = CX - float(X0);
		const float FY = CY - float(Y0);

		const float A = Img[Y0 * W + X0];
		const float B = Img[Y0 * W + X1];
		const float C = Img[Y1 * W + X0];
		const float D = Img[Y1 * W + X1];
		return FMath::Lerp(FMath::Lerp(A, B, FX), FMath::Lerp(C, D, FX), FY);
	}

	/** Felzenszwalb 一维平方距离变换 */
	inline void EDT1D(const float* F, int32 N, float* D, int32* V, float* Z)
	{
		int32 K = 0;
		V[0] = 0;
		Z[0] = -INF_DIST;
		Z[1] = INF_DIST;

		for (int32 Q = 1; Q < N; ++Q)
		{
			float S = ((F[Q] + float(Q) * Q) - (F[V[K]] + float(V[K]) * V[K])) / (2.f * float(Q - V[K]));
			while (S <= Z[K])
			{
				--K;
				S = ((F[Q] + float(Q) * Q) - (F[V[K]] + float(V[K]) * V[K])) / (2.f * float(Q - V[K]));
			}
			++K;
			V[K] = Q;
			Z[K] = S;
			Z[K + 1] = INF_DIST;
		}

		K = 0;
		for (int32 Q = 0; Q < N; ++Q)
		{
			while (Z[K + 1] < float(Q))
			{
				++K;
			}
			const float DQ = float(Q - V[K]);
			D[Q] = DQ * DQ + F[V[K]];
		}
	}

	/** 精确欧氏距离变换：输出每个像素到最近背景像素的距离（像素单位） */
	inline void EDT2D(const TArray<uint8>& Mask, int32 W, int32 H, TArray<float>& OutDist)
	{
		const int32 N = W * H;
		OutDist.SetNumUninitialized(N);

		bool bAnyFg = false;
		TArray<float> G;
		G.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			G[i] = Mask[i] ? 0.f : INF_DIST;
			bAnyFg |= (Mask[i] != 0);
		}
		if (!bAnyFg)
		{
			for (int32 i = 0; i < N; ++i)
			{
				OutDist[i] = 0.f;
			}
			return;
		}

		const int32 MaxLen = FMath::Max(W, H);
		TArray<int32> V;
		V.SetNumUninitialized(MaxLen + 2);
		TArray<float> Z;
		Z.SetNumUninitialized(MaxLen + 2);
		TArray<float> Line;
		Line.SetNumUninitialized(MaxLen);
		TArray<float> LineD;
		LineD.SetNumUninitialized(MaxLen);
		TArray<float> Tmp;
		Tmp.SetNumUninitialized(N);

		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				Line[X] = G[Y * W + X];
			}
			EDT1D(Line.GetData(), W, LineD.GetData(), V.GetData(), Z.GetData());
			for (int32 X = 0; X < W; ++X)
			{
				Tmp[Y * W + X] = LineD[X];
			}
		}

		for (int32 X = 0; X < W; ++X)
		{
			for (int32 Y = 0; Y < H; ++Y)
			{
				Line[Y] = Tmp[Y * W + X];
			}
			EDT1D(Line.GetData(), H, LineD.GetData(), V.GetData(), Z.GetData());
			for (int32 Y = 0; Y < H; ++Y)
			{
				OutDist[Y * W + X] = FMath::Sqrt(LineD[Y]);
			}
		}
	}
}
