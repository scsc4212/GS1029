#include "Calli3DMeshBuilder.h"

#include "Calli3DImageMath.h"
#include "ConstrainedDelaunay2.h"

namespace CalliMeshImpl
{
	void BuildPadded(const TArray<uint8>& Mask, int32 W, int32 H, int32 Pad, TArray<uint8>& Out, int32& OutW, int32& OutH)
	{
		OutW = W + 2 * Pad;
		OutH = H + 2 * Pad;
		Out.Init(0, OutW * OutH);
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				Out[(Y + Pad) * OutW + (X + Pad)] = Mask[Y * W + X] ? 1 : 0;
			}
		}
	}

	/** 浮点版：外面补 0（=纸）。字块框边缘天然回到密度 0，等值线不会在裁切处留下硬边 */
	void BuildPaddedDensity(const TArray<float>& Density, int32 W, int32 H, int32 Pad, TArray<float>& Out, int32& OutW, int32& OutH)
	{
		OutW = W + 2 * Pad;
		OutH = H + 2 * Pad;
		Out.Init(0.f, OutW * OutH);
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				Out[(Y + Pad) * OutW + (X + Pad)] = FMath::Clamp(Density[Y * W + X], 0.f, 1.f);
			}
		}
	}

	/** 水平 1D 盒滤波，边界按边缘像素外插，O(N) */
	void BlurH(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R)
	{
		Out.SetNumUninitialized(W * H);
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
				float Sum = Prefix[FMath::Min(Hi, W - 1) + 1] - Prefix[FMath::Max(Lo, 0)];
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
	void BlurV(const TArray<float>& In, TArray<float>& Out, int32 W, int32 H, int32 R)
	{
		Out.SetNumUninitialized(W * H);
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
				float Sum = Prefix[FMath::Min(Hi, H - 1) + 1] - Prefix[FMath::Max(Lo, 0)];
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

	/** 3 次盒滤波逼近高斯（O(N)）：压掉密度场的像素级噪点 */
	void BlurField(TArray<float>& Data, int32 W, int32 H, float Sigma)
	{
		if (Sigma < 0.4f)
		{
			return;
		}
		const float RadiusF = (FMath::Sqrt(4.f * Sigma * Sigma + 1.f) - 1.f) * 0.5f;
		const int32 R = FMath::Max(1, FMath::RoundToInt(RadiusF));
		TArray<float> Tmp;
		for (int32 Pass = 0; Pass < 3; ++Pass)
		{
			BlurH(Data, Tmp, W, H, R);
			BlurV(Tmp, Data, W, H, R);
		}
	}

	/** 等值点：按两端密度线性插值，位置是亚像素的 */
	FORCEINLINE FVector2D IsoPoint(const FVector2D& P0, float V0, const FVector2D& P1, float V1, float Level)
	{
		const float Den = V1 - V0;
		const float T = (FMath::Abs(Den) > 1e-6f) ? FMath::Clamp((Level - V0) / Den, 0.f, 1.f) : 0.5f;
		return P0 + (P1 - P0) * double(T);
	}

	/** Douglas–Peucker（开折线，递归改成显式栈） */
	void SimplifyOpen(const TArray<FVector2D>& Pts, int32 I0, int32 I1, float Tol, TArray<uint8>& Keep)
	{
		const float Tol2 = Tol * Tol;
		TArray<FIntPoint> Stack;
		Stack.Add(FIntPoint(I0, I1));
		while (Stack.Num() > 0)
		{
			const FIntPoint Range = Stack.Last();
			Stack.RemoveAt(Stack.Num() - 1);
			if (Range.Y - Range.X < 2)
			{
				continue;
			}
			const FVector2D A = Pts[Range.X];
			const FVector2D AB = Pts[Range.Y] - A;
			const double Len2 = AB.SizeSquared();

			int32 Far = INDEX_NONE;
			float Best = Tol2;
			for (int32 i = Range.X + 1; i < Range.Y; ++i)
			{
				float Dist2 = 0.f;
				if (Len2 < 1e-9)
				{
					Dist2 = float((Pts[i] - A).SizeSquared());
				}
				else
				{
					const double T = FMath::Clamp(FVector2D::DotProduct(Pts[i] - A, AB) / Len2, 0.0, 1.0);
					Dist2 = float((Pts[i] - (A + AB * T)).SizeSquared());
				}
				if (Dist2 > Best)
				{
					Best = Dist2;
					Far = i;
				}
			}
			if (Far != INDEX_NONE)
			{
				Keep[Far] = 1;
				Stack.Add(FIntPoint(Range.X, Far));
				Stack.Add(FIntPoint(Far, Range.Y));
			}
		}
	}

	/** 闭环简化：先取离首点最远的点把环劈成两条开折线，各自简化 */
	void SimplifyLoop(TArray<FVector2D>& Pts, float Tol)
	{
		const int32 N = Pts.Num();
		if (N < 5)
		{
			return;
		}
		int32 Far = 1;
		float Best = -1.f;
		for (int32 i = 1; i < N; ++i)
		{
			const float D2 = float((Pts[i] - Pts[0]).SizeSquared());
			if (D2 > Best)
			{
				Best = D2;
				Far = i;
			}
		}
		TArray<uint8> Keep;
		Keep.Init(0, N);
		Keep[0] = 1;
		Keep[Far] = 1;
		// 闭环的最后一点必须保留，否则收尾边会直接从前一个保留点跨回首点，切掉一小段轮廓
		Keep[N - 1] = 1;
		SimplifyOpen(Pts, 0, Far, Tol, Keep);
		SimplifyOpen(Pts, Far, N - 1, Tol, Keep);

		TArray<FVector2D> Reduced;
		Reduced.Reserve(N);
		for (int32 i = 0; i < N; ++i)
		{
			if (Keep[i])
			{
				Reduced.Add(Pts[i]);
			}
		}
		if (Reduced.Num() >= 4)
		{
			Pts = MoveTemp(Reduced);
		}
	}

	/** 闭环有向面积 ×2（正负号表示绕序） */
	float LoopArea2(const TArray<FVector2D>& Pts)
	{
		const int32 N = Pts.Num();
		if (N < 3)
		{
			return 0.f;
		}
		double A = 0.0;
		for (int32 i = 0; i < N; ++i)
		{
			const FVector2D& P0 = Pts[i];
			const FVector2D& P1 = Pts[(i + 1) % N];
			A += P0.X * P1.Y - P1.X * P0.Y;
		}
		return float(A);
	}

	/**
	 * 拉普拉斯平滑：只压像素级抖动，不改变点数与点序。
	 * 不直接用 Chaikin：Chaikin 会把笔锋的尖角也一起削圆，手写体的起收笔会变钝。
	 */
	void SmoothLoop(TArray<FVector2D>& Pts, int32 Iterations, float Lambda)
	{
		const int32 N = Pts.Num();
		if (N < 4 || Iterations <= 0)
		{
			return;
		}
		TArray<FVector2D> Tmp;
		Tmp.SetNumUninitialized(N);
		for (int32 It = 0; It < Iterations; ++It)
		{
			for (int32 i = 0; i < N; ++i)
			{
				Tmp[i] = Pts[i];
			}
			for (int32 i = 0; i < N; ++i)
			{
				const FVector2D& A = Tmp[(i + N - 1) % N];
				const FVector2D& B = Tmp[i];
				const FVector2D& C = Tmp[(i + 1) % N];
				Pts[i] = B + (A + C - B * 2.0f) * Lambda;
			}
		}
	}

	/**
	 * 每个顶点的单位法线（环平面内）。
	 * SideSign = +1 时法线指向环的同一侧；调用方先用密度场采样确定哪一侧是墨迹，
	 * 再把同一个 SideSign 应用到所有环（Marching Squares 保证所有环绕序一致）。
	 */
	void ComputeLoopNormals(const TArray<FVector2D>& Pts, float SideSign, TArray<FVector2D>& Out)
	{
		const int32 N = Pts.Num();
		Out.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			const FVector2D TPrev = (Pts[i] - Pts[(i + N - 1) % N]).GetSafeNormal();
			const FVector2D TNext = (Pts[(i + 1) % N] - Pts[i]).GetSafeNormal();
			FVector2D T = (TPrev + TNext).GetSafeNormal();
			if (T.IsNearlyZero())
			{
				T = TNext;
			}
			Out[i] = FVector2D(-T.Y, T.X) * SideSign;
		}
	}

	FORCEINLINE float Cross2D(const FVector2D& A, const FVector2D& B, const FVector2D& C)
	{
		return float((B.X - A.X) * (C.Y - A.Y) - (B.Y - A.Y) * (C.X - A.X));
	}

	bool SegmentsProperlyIntersect(const FVector2D& A, const FVector2D& B, const FVector2D& C, const FVector2D& D)
	{
		const float D1 = Cross2D(C, D, A);
		const float D2 = Cross2D(C, D, B);
		const float D3 = Cross2D(A, B, C);
		const float D4 = Cross2D(A, B, D);
		return ((D1 > 0.f && D2 < 0.f) || (D1 < 0.f && D2 > 0.f)) &&
			((D3 > 0.f && D4 < 0.f) || (D3 < 0.f && D4 > 0.f));
	}

	/** 自交检测：偏移量很小（约 1px），N 也小，O(N²) 足够 */
	bool IsSimpleLoop(const TArray<FVector2D>& Pts)
	{
		const int32 N = Pts.Num();
		if (N < 4)
		{
			return false;
		}
		for (int32 i = 0; i < N; ++i)
		{
			const int32 I2 = (i + 1) % N;
			for (int32 j = i + 2; j < N; ++j)
			{
				const int32 J2 = (j + 1) % N;
				if (I2 == j || J2 == i)
				{
					continue;   // 相邻边共享端点，不算自交
				}
				if (SegmentsProperlyIntersect(Pts[i], Pts[I2], Pts[j], Pts[J2]))
				{
					return false;
				}
			}
		}
		return true;
	}

	/**
	 * 沿「朝墨迹内部」的法线把环偏移 R，得到正面轮廓。
	 * 偏移失败（薄笔画被挤到翻转、或出现自交）时返回 false，调用方退回直角边。
	 */
	bool InsetLoop(const TArray<FVector2D>& Pts, const TArray<FVector2D>& InkNormals, float R, bool bHole, TArray<FVector2D>& Out)
	{
		const int32 N = Pts.Num();
		if (N < 4 || InkNormals.Num() != N || R <= 0.f)
		{
			return false;
		}
		Out.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			Out[i] = Pts[i] + InkNormals[i] * R;
		}

		const float A0 = LoopArea2(Pts);
		const float A1 = LoopArea2(Out);
		if (FMath::Abs(A0) < 1.f || FMath::Abs(A1) < 1.f)
		{
			return false;
		}
		if ((A0 > 0.f) != (A1 > 0.f))
		{
			return false;   // 偏移把环挤翻了：笔画比倒角还细
		}
		// 外环必须缩小、孔洞必须变大，否则偏移方向反了
		if (bHole)
		{
			if (FMath::Abs(A1) <= FMath::Abs(A0) * 1.02f)
			{
				return false;
			}
		}
		else
		{
			if (FMath::Abs(A1) >= FMath::Abs(A0) * 0.98f)
			{
				return false;
			}
		}
		return IsSimpleLoop(Out);
	}

	/**
	 * 在密度场上跑 Marching Squares（1px 网格），把等值线段按端点串成闭环。
	 */
	void ExtractContourLoops(const TArray<float>& Field, int32 W, int32 H, float Level, TArray<FVector2D>& OutFlat, TArray<FIntPoint>& OutRanges)
	{
		struct FSeg
		{
			FVector2D A;
			FVector2D B;
		};
		TArray<FSeg> Segs;
		Segs.Reserve(4096);

		for (int32 Y = 0; Y + 1 < H; ++Y)
		{
			for (int32 X = 0; X + 1 < W; ++X)
			{
				const float V0 = Field[Y * W + X];
				const float V1 = Field[Y * W + X + 1];
				const float V2 = Field[(Y + 1) * W + X + 1];
				const float V3 = Field[(Y + 1) * W + X];

				int32 Bits = 0;
				if (V0 >= Level) { Bits |= 1; }
				if (V1 >= Level) { Bits |= 2; }
				if (V2 >= Level) { Bits |= 4; }
				if (V3 >= Level) { Bits |= 8; }
				if (Bits == 0 || Bits == 15)
				{
					continue;
				}

				const FVector2D P0(X, Y);
				const FVector2D P1(X + 1, Y);
				const FVector2D P2(X + 1, Y + 1);
				const FVector2D P3(X, Y + 1);

				const FVector2D E0 = IsoPoint(P0, V0, P1, V1, Level);   // 上
				const FVector2D E1 = IsoPoint(P1, V1, P2, V2, Level);   // 右
				const FVector2D E2 = IsoPoint(P2, V2, P3, V3, Level);   // 下
				const FVector2D E3 = IsoPoint(P3, V3, P0, V0, Level);   // 左

				auto Add = [&Segs](const FVector2D& A, const FVector2D& B)
				{
					Segs.Add({ A, B });
				};

				// 对角两种情形用一个中心值判定鞍点，避免轮廓在格子里断开
				const bool bCenterInk = (V0 + V1 + V2 + V3) * 0.25f >= Level;
				switch (Bits)
				{
				case 1:  Add(E3, E0); break;
				case 2:  Add(E0, E1); break;
				case 3:  Add(E3, E1); break;
				case 4:  Add(E1, E2); break;
				case 5:
					if (bCenterInk) { Add(E0, E1); Add(E2, E3); }
					else { Add(E3, E0); Add(E1, E2); }
					break;
				case 6:  Add(E0, E2); break;
				case 7:  Add(E3, E2); break;
				case 8:  Add(E2, E3); break;
				case 9:  Add(E0, E2); break;
				case 10:
					if (bCenterInk) { Add(E3, E0); Add(E1, E2); }
					else { Add(E0, E1); Add(E2, E3); }
					break;
				case 11: Add(E2, E1); break;
				case 12: Add(E1, E3); break;
				case 13: Add(E0, E1); break;
				case 14: Add(E0, E3); break;
				default: break;
				}
			}
		}

		if (Segs.Num() == 0)
		{
			return;
		}

		// 端点匹配用「格边身份」而不是坐标量化，避免浮点尾数导致链条在格边处断开
		auto EdgeKeyOf = [](const FVector2D& P) -> int64
		{
			const double RX = FMath::RoundToDouble(P.X);
			const double RY = FMath::RoundToDouble(P.Y);
			const bool bVertical = FMath::Abs(P.X - RX) < 0.02;
			const int32 EX = bVertical ? int32(RX) : FMath::FloorToInt(P.X);
			const int32 EY = bVertical ? FMath::FloorToInt(P.Y) : int32(RY);
			return (int64(EY) << 32) ^ (int64(EX) << 1) ^ (bVertical ? 1 : 0);
		};

		TMap<int64, TArray<TPair<int32, int32>>> EndMap;
		EndMap.Reserve(Segs.Num() * 2);
		for (int32 s = 0; s < Segs.Num(); ++s)
		{
			EndMap.FindOrAdd(EdgeKeyOf(Segs[s].A)).Add(TPair<int32, int32>(s, 0));
			EndMap.FindOrAdd(EdgeKeyOf(Segs[s].B)).Add(TPair<int32, int32>(s, 1));
		}

		TArray<uint8> Used;
		Used.Init(0, Segs.Num());

		for (int32 s0 = 0; s0 < Segs.Num(); ++s0)
		{
			if (Used[s0])
			{
				continue;
			}
			Used[s0] = 1;

			TArray<FVector2D> Loop;
			Loop.Reserve(256);
			const FVector2D Start = Segs[s0].A;
			const int64 StartKey = EdgeKeyOf(Start);
			Loop.Add(Start);
			FVector2D Cur = Segs[s0].B;
			bool bClosed = false;

			int32 Guard = Segs.Num() + 1;
			while (Guard-- > 0)
			{
				if (EdgeKeyOf(Cur) == StartKey)
				{
					bClosed = true;
					break;
				}
				int32 Next = INDEX_NONE;
				bool bMatchedAtB = false;
				const TArray<TPair<int32, int32>>* Cand = EndMap.Find(EdgeKeyOf(Cur));
				if (Cand)
				{
					for (const TPair<int32, int32>& C : *Cand)
					{
						if (!Used[C.Key])
						{
							Next = C.Key;
							bMatchedAtB = (C.Value == 1);
							break;
						}
					}
				}
				if (Next == INDEX_NONE)
				{
					break;   // 断头（噪声/子像素误差），这一圈到此为止
				}
				Used[Next] = 1;
				if (bMatchedAtB)
				{
					Loop.Add(Segs[Next].A);
					Cur = Segs[Next].A;
				}
				else
				{
					Loop.Add(Segs[Next].B);
					Cur = Segs[Next].B;
				}
			}

			// 去掉相邻重复点
			TArray<FVector2D> Clean;
			Clean.Reserve(Loop.Num());
			for (const FVector2D& P : Loop)
			{
				if (Clean.Num() == 0 || (P - Clean.Last()).SizeSquared() > 1e-6)
				{
					Clean.Add(P);
				}
			}
			// 只接受真正闭合的环
			if (bClosed && Clean.Num() >= 4)
			{
				OutRanges.Add(FIntPoint(OutFlat.Num(), Clean.Num()));
				OutFlat.Append(Clean);
			}
		}
	}
}

bool FCalliMeshBuilder::Build(const TArray<float>& Density, int32 W, int32 H, const FCalliMeshParams& Params, FCalliMeshData& Out)
{
	Out.Reset();

	if (W <= 0 || H <= 0 || Density.Num() != W * H)
	{
		return false;
	}

	using namespace CalliMeshImpl;

	const float Level = FMath::Clamp(Params.OutlineDensity, 0.02f, 0.9f);

	// ---- 1. 二值遮罩：只用来量「这个字自己的笔画宽」
	TArray<uint8> Mask;
	Mask.SetNumUninitialized(W * H);
	for (int32 i = 0; i < W * H; ++i)
	{
		Mask[i] = (Density[i] >= Level) ? 1 : 0;
	}

	TArray<uint8> P1;
	int32 P1W = 0;
	int32 P1H = 0;
	BuildPadded(Mask, W, H, 1, P1, P1W, P1H);
	if (!P1.Contains(1))
	{
		return false;
	}

	float GlyphStrokeW = 0.f;
	{
		TArray<uint8> InvP1;
		InvP1.SetNumUninitialized(P1.Num());
		for (int32 i = 0; i < P1.Num(); ++i)
		{
			InvP1[i] = P1[i] ? 0 : 1;
		}
		TArray<float> Dist;
		CalliMath::EDT2D(InvP1, P1W, P1H, Dist);   // 墨迹内部 = 到边缘的距离

		TArray<float> Samples;
		Samples.Reserve(P1.Num() / 4 + 16);
		for (int32 i = 0; i < P1.Num(); ++i)
		{
			if (P1[i])
			{
				Samples.Add(Dist[i]);
			}
		}
		if (Samples.Num() >= 16)
		{
			Samples.Sort();
			GlyphStrokeW = Samples[Samples.Num() / 2] * 2.f;
		}
		GlyphStrokeW = FMath::Max(GlyphStrokeW, 1.f);
	}

	// ---- 2. 连续密度场（补边距 + 轻模糊）：等值线才顺，笔锋利落
	const float EdgeSigma = FMath::Clamp(Params.EdgeSmoothRatio * GlyphStrokeW, 0.f, 64.f);
	const int32 Pad = 1 + FMath::CeilToInt(3.f * EdgeSigma);

	TArray<float> DensityPadded;
	int32 DPW = 0;
	int32 DPH = 0;
	BuildPaddedDensity(Density, W, H, Pad, DensityPadded, DPW, DPH);
	BlurField(DensityPadded, DPW, DPH, EdgeSigma);

	// ---- 3. 取等值线
	TArray<FVector2D> ContourPts;
	TArray<FIntPoint> ContourRanges;
	ExtractContourLoops(DensityPadded, DPW, DPH, Level, ContourPts, ContourRanges);
	if (ContourRanges.Num() == 0)
	{
		return false;
	}

	struct FLoop
	{
		TArray<FVector2D> Pts;          // 简化后的外轮廓
		TArray<FVector2D> Inner;        // 正面轮廓（向内偏移倒角半径；没有倒角时等于 Pts）
		TArray<FVector2D> InkNormals;   // 每顶点「朝墨迹内部」的单位法线
		float Area2 = 0.f;
		float BevelR = 0.f;
		bool bHole = false;
	};

	TArray<FLoop> BaseLoops;
	BaseLoops.Reserve(ContourRanges.Num());
	for (const FIntPoint& Range : ContourRanges)
	{
		if (Range.Y < 4)
		{
			continue;
		}
		FLoop L;
		L.Pts.Append(ContourPts.GetData() + Range.X, Range.Y);
		if (FMath::Abs(LoopArea2(L.Pts)) * 0.5f < 8.f)
		{
			continue;   // 纸纹/背景噪点
		}
		SmoothLoop(L.Pts, 2, 0.3f);
		if (FMath::Abs(LoopArea2(L.Pts)) * 0.5f < 6.f)
		{
			continue;
		}
		BaseLoops.Add(MoveTemp(L));
	}
	if (BaseLoops.Num() == 0)
	{
		return false;
	}

	// ---- 4. 自适应简化：面数 ≈ 6~8 × 轮廓点数，所以直接按预算反推点数上限
	const int32 MaxPoints = FMath::Clamp(Params.TriangleBudget / 7, 24, 360);
	float SimplifyTol = FMath::Clamp(GlyphStrokeW * 0.06f, 0.35f, 1.2f);

	TArray<FLoop> Loops;
	int32 TotalPoints = 0;
	for (int32 Iter = 0; Iter < 10; ++Iter)
	{
		TArray<FLoop> Candidate;
		Candidate.Reserve(BaseLoops.Num());
		int32 Count = 0;
		for (const FLoop& Src : BaseLoops)
		{
			TArray<FVector2D> S = Src.Pts;
			SimplifyLoop(S, SimplifyTol);
			if (S.Num() < 4)
			{
				continue;
			}
			FLoop L;
			L.Pts = MoveTemp(S);
			Count += L.Pts.Num();
			Candidate.Add(MoveTemp(L));
		}
		if (Candidate.Num() == 0)
		{
			return false;
		}
		Loops = MoveTemp(Candidate);
		TotalPoints = Count;
		if (TotalPoints <= MaxPoints)
		{
			break;
		}
		SimplifyTol *= 1.4f;
	}

	// 简化后重新判定外环/孔洞（面积符号必须重新算）
	float OuterSign = 1.f;
	{
		float MaxAbs = 0.f;
		for (const FLoop& L : Loops)
		{
			const float A2 = LoopArea2(L.Pts);
			if (FMath::Abs(A2) > MaxAbs)
			{
				MaxAbs = FMath::Abs(A2);
				OuterSign = (A2 >= 0.f) ? 1.f : -1.f;
			}
		}
	}
	for (FLoop& L : Loops)
	{
		L.Area2 = LoopArea2(L.Pts);
		L.bHole = ((L.Area2 >= 0.f) ? 1.f : -1.f) != OuterSign;
	}

	// ---- 5. 判定「墨迹在环的哪一侧」：对最大的环采样一次，所有环共用
	float InkSign = 1.f;
	{
		int32 BigIdx = 0;
		float BigArea = 0.f;
		for (int32 i = 0; i < Loops.Num(); ++i)
		{
			const float A = FMath::Abs(Loops[i].Area2);
			if (A > BigArea)
			{
				BigArea = A;
				BigIdx = i;
			}
		}
		TArray<FVector2D> TestNormals;
		ComputeLoopNormals(Loops[BigIdx].Pts, 1.f, TestNormals);
		const int32 N = Loops[BigIdx].Pts.Num();
		const float Probe = FMath::Max(1.5f, GlyphStrokeW * 0.35f);
		for (int32 i = 0; i < N; i += FMath::Max(1, N / 8))
		{
			const FVector2D P = Loops[BigIdx].Pts[i];
			const FVector2D N2 = TestNormals[i];
			const float VPlus = CalliMath::BilinearSample(DensityPadded, DPW, DPH,
				float(P.X) + float(N2.X) * Probe, float(P.Y) + float(N2.Y) * Probe);
			const float VMinus = CalliMath::BilinearSample(DensityPadded, DPW, DPH,
				float(P.X) - float(N2.X) * Probe, float(P.Y) - float(N2.Y) * Probe);
			if (FMath::Abs(VPlus - VMinus) > 0.02f)
			{
				InkSign = (VPlus > VMinus) ? 1.f : -1.f;
				break;
			}
		}
	}

	// ---- 6. 厚度与倒角：全部乘这个字实测的笔画宽，换图换字号不用调参
	const float RawThickness = FMath::Max(
		GlyphStrokeW * Params.ReliefHeightRatio,
		GlyphStrokeW * Params.BaseThicknessRatio);
	const float Thickness = FMath::Max(RawThickness, 0.6f);   // 至少 0.6px，避免极细笔画完全看不见
	const float BevelR = FMath::Clamp(
		GlyphStrokeW * Params.EdgeRoundRatio,
		0.f,
		Thickness * 0.45f);   // 倒角不能超过厚度的一半，否则正面会收成一条线

	for (FLoop& L : Loops)
	{
		ComputeLoopNormals(L.Pts, InkSign, L.InkNormals);
		L.Inner = L.Pts;
		L.BevelR = 0.f;
		if (BevelR > 0.05f && L.Pts.Num() >= 5)
		{
			TArray<FVector2D> Inner;
			if (InsetLoop(L.Pts, L.InkNormals, BevelR, L.bHole, Inner))
			{
				L.Inner = MoveTemp(Inner);
				L.BevelR = BevelR;
			}
		}
	}

	float EffectiveBevel = 0.f;
	for (const FLoop& L : Loops)
	{
		EffectiveBevel = FMath::Max(EffectiveBevel, L.BevelR);
	}

	// 正面面积被倒角吃掉太多（极细笔画）时，整字退回直角边，避免正面碎成破洞
	{
		float AreaBack = 0.f;
		float AreaFront = 0.f;
		for (const FLoop& L : Loops)
		{
			AreaBack += 0.5f * LoopArea2(L.Pts);
			AreaFront += 0.5f * LoopArea2(L.Inner);
		}
		if (FMath::Abs(AreaFront) < FMath::Abs(AreaBack) * 0.30f)
		{
			for (FLoop& L : Loops)
			{
				L.BevelR = 0.f;
				L.Inner = L.Pts;
			}
			EffectiveBevel = 0.f;
		}
	}

	using namespace UE::Geometry;

	// 倒角把正面轮廓挤得太碎时，三角剖分会失败。先空跑一次，失败就整字退回直角边，
	// 宁可少一圈倒角，也不能让整个字消失。
	auto CanTriangulateCap = [&](bool bFront) -> bool
	{
		TConstrainedDelaunay2<double> Tri;
		Tri.FillRule = TConstrainedDelaunay2<double>::EFillRule::Odd;
		for (const FLoop& L : Loops)
		{
			const TArray<FVector2D>& Pts = bFront ? L.Inner : L.Pts;
			const int32 N = Pts.Num();
			if (N < 4)
			{
				continue;
			}
			const int32 Base = Tri.Vertices.Num();
			for (const FVector2D& P : Pts)
			{
				Tri.Vertices.Add(UE::Math::TVector2<double>(P.X, P.Y));
			}
			TArray<FIndex2i>& Edges = L.bHole ? Tri.HoleEdges : Tri.Edges;
			for (int32 i = 0; i < N; ++i)
			{
				Edges.Add(FIndex2i(Base + i, Base + ((i + 1) % N)));
			}
		}
		return Tri.Vertices.Num() >= 3 && Tri.Triangulate() && Tri.Triangles.Num() > 0;
	};

	if (EffectiveBevel > 0.f && !CanTriangulateCap(true))
	{
		for (FLoop& L : Loops)
		{
			L.BevelR = 0.f;
			L.Inner = L.Pts;
		}
		EffectiveBevel = 0.f;
	}
	if (!CanTriangulateCap(false))
	{
		UE_LOG(LogTemp, Warning, TEXT("[Calli3D] 挤出网格：背面三角剖分失败（环=%d 点=%d）"), Loops.Num(), TotalPoints);
		return false;
	}

	// ---- 7. 顶点/UV 工具
	const float HalfW = float(W) * 0.5f;
	const float HalfH = float(H) * 0.5f;

	auto ToUV = [&](const FVector2D& P)
	{
		return FVector2D(
			FMath::Clamp((float(P.X) - float(Pad)) / float(FMath::Max(W, 1)), 0.f, 1.f),
			FMath::Clamp((float(P.Y) - float(Pad)) / float(FMath::Max(H, 1)), 0.f, 1.f));
	};

	auto AddVert = [&](const FVector2D& P, float X, const FVector& Normal) -> int32
	{
		Out.Vertices.Add(FVector(X,
			(float(P.X) - float(Pad)) - HalfW,
			HalfH - (float(P.Y) - float(Pad))));
		Out.Normals.Add(Normal);
		Out.UVs.Add(ToUV(P));
		return Out.Vertices.Num() - 1;
	};

	auto AddTri = [&](int32 A, int32 B, int32 C, const FVector& DesiredNormal)
	{
		const FVector Face = FVector::CrossProduct(
			Out.Vertices[C] - Out.Vertices[A],
			Out.Vertices[B] - Out.Vertices[A]);
		if (FVector::DotProduct(Face, DesiredNormal) < 0.f)
		{
			Swap(B, C);
		}
		Out.Triangles.Add(A);
		Out.Triangles.Add(B);
		Out.Triangles.Add(C);
	};

	auto AddQuad = [&](int32 A, int32 B, int32 C, int32 D)
	{
		FVector N = Out.Normals[A] + Out.Normals[B] + Out.Normals[C] + Out.Normals[D];
		if (N.SizeSquared() < 1e-6f)
		{
			N = Out.Normals[A];
		}
		N.Normalize();
		AddTri(A, B, C, N);
		AddTri(A, C, D, N);
	};

	// ---- 8. 正面/背面：平顶，边界点约束三角剖分就够了
	// 平面不需要内部顶点拟合高度，所以之前那些细长三角形带来的明暗带在这套拓扑里不存在。
	auto BuildCap = [&](bool bFront) -> bool
	{
		TConstrainedDelaunay2<double> Tri;
		Tri.FillRule = TConstrainedDelaunay2<double>::EFillRule::Odd;

		for (const FLoop& L : Loops)
		{
			const TArray<FVector2D>& Pts = bFront ? L.Inner : L.Pts;
			const int32 N = Pts.Num();
			if (N < 4)
			{
				continue;
			}
			const int32 Base = Tri.Vertices.Num();
			for (const FVector2D& P : Pts)
			{
				Tri.Vertices.Add(UE::Math::TVector2<double>(P.X, P.Y));
			}
			TArray<FIndex2i>& Edges = L.bHole ? Tri.HoleEdges : Tri.Edges;
			for (int32 i = 0; i < N; ++i)
			{
				Edges.Add(FIndex2i(Base + i, Base + ((i + 1) % N)));
			}
		}

		if (Tri.Vertices.Num() < 3 || !Tri.Triangulate() || Tri.Triangles.Num() == 0)
		{
			return false;
		}

		const int32 Base = Out.Vertices.Num();
		const float PlaneX = bFront ? -Thickness : 0.f;
		const FVector CapNormal(bFront ? -1.f : 1.f, 0.f, 0.f);
		for (const UE::Math::TVector2<double>& V : Tri.Vertices)
		{
			const FVector2D P(V.X, V.Y);
			AddVert(P, PlaneX, CapNormal);
		}
		for (const FIndex3i& T : Tri.Triangles)
		{
			AddTri(Base + T.A, Base + T.B, Base + T.C, CapNormal);
		}
		return true;
	};

	if (!BuildCap(false) || !BuildCap(true))
	{
		UE_LOG(LogTemp, Warning, TEXT("[Calli3D] 挤出网格：正面/背面三角剖分失败（环=%d 点=%d）"), Loops.Num(), TotalPoints);
		return false;
	}

	// ---- 9. 侧壁 + 一圈倒角：外环从背面(x=0)拉到倒角起点，再斜切到正面轮廓
	for (const FLoop& L : Loops)
	{
		const int32 N = L.Pts.Num();
		if (N < 4)
		{
			continue;
		}
		const bool bBevel = L.BevelR > 0.05f && L.Inner.Num() == N;
		const float WallX = bBevel ? -(Thickness - L.BevelR) : -Thickness;
		const FVector FrontNormal(-1.f, 0.f, 0.f);

		TArray<int32> RingBack;
		TArray<int32> RingWall;
		TArray<int32> RingInner;
		RingBack.SetNumUninitialized(N);
		RingWall.SetNumUninitialized(N);
		RingInner.SetNumUninitialized(N);

		for (int32 i = 0; i < N; ++i)
		{
			// 2D 法线 (nx, ny) 映射到世界 (0, nx, -ny)；InkNormals 朝墨内，取反就是朝外
			const FVector2D& NI = L.InkNormals[i];
			const FVector OutN(0.f, -float(NI.X), float(NI.Y));
			RingBack[i] = AddVert(L.Pts[i], 0.f, OutN);
			RingWall[i] = AddVert(L.Pts[i], WallX, OutN);
			RingInner[i] = bBevel ? AddVert(L.Inner[i], -Thickness, FrontNormal) : INDEX_NONE;
		}

		for (int32 i = 0; i < N; ++i)
		{
			const int32 J = (i + 1) % N;
			// 侧壁（竖直段）
			AddQuad(RingBack[i], RingBack[J], RingWall[J], RingWall[i]);
			// 倒角（斜面到正面）
			if (bBevel)
			{
				AddQuad(RingWall[i], RingWall[J], RingInner[J], RingInner[i]);
			}
		}
	}

	if (Out.Vertices.Num() == 0 || Out.Triangles.Num() < 3)
	{
		return false;
	}

	Out.PixelStep = 1;
	Out.StrokeWidthPx = GlyphStrokeW;

	UE_LOG(LogTemp, Log,
		TEXT("[Calli3D] 挤出网格：环=%d 轮廓点=%d 顶点=%d 三角面=%d 厚度=%.2fpx 倒角=%.2fpx 笔画宽=%.2fpx"),
		Loops.Num(), TotalPoints, Out.Vertices.Num(), Out.Triangles.Num() / 3,
		Thickness, EffectiveBevel, GlyphStrokeW);

	return true;
}

bool FCalliMeshBuilder::BuildMrRelief(
	const TArray<float>& Density, int32 W, int32 H,
	const FCalliMeshParams& Params, FCalliMeshData& Out)
{
	Out.Reset();

	if (W <= 0 || H <= 0 || Density.Num() != W * H)
	{
		return false;
	}

	using namespace CalliMeshImpl;
	using namespace UE::Geometry;

	const float Level = FMath::Clamp(Params.OutlineDensity, 0.02f, 0.9f);

	// ---- 1. 二值遮罩 + 实测笔画宽（和 Build 同一套，保证换图不用调参）
	TArray<uint8> Mask;
	Mask.SetNumUninitialized(W * H);
	for (int32 i = 0; i < W * H; ++i)
	{
		Mask[i] = (Density[i] >= Level) ? 1 : 0;
	}

	TArray<uint8> P1;
	int32 P1W = 0;
	int32 P1H = 0;
	BuildPadded(Mask, W, H, 1, P1, P1W, P1H);
	if (!P1.Contains(1))
	{
		return false;
	}

	float GlyphStrokeW = 0.f;
	{
		TArray<uint8> InvP1;
		InvP1.SetNumUninitialized(P1.Num());
		for (int32 i = 0; i < P1.Num(); ++i)
		{
			InvP1[i] = P1[i] ? 0 : 1;
		}
		TArray<float> Dist;
		CalliMath::EDT2D(InvP1, P1W, P1H, Dist);

		TArray<float> Samples;
		Samples.Reserve(P1.Num() / 4 + 16);
		for (int32 i = 0; i < P1.Num(); ++i)
		{
			if (P1[i])
			{
				Samples.Add(Dist[i]);
			}
		}
		if (Samples.Num() >= 16)
		{
			Samples.Sort();
			GlyphStrokeW = Samples[Samples.Num() / 2] * 2.f;
		}
		GlyphStrokeW = FMath::Max(GlyphStrokeW, 1.f);
	}

	// ---- 2. 密度场补边 + 轻模糊：等值线更顺，细笔锋不会被抹掉
	const float EdgeSigma = FMath::Clamp(Params.EdgeSmoothRatio * GlyphStrokeW, 0.f, 64.f);
	const int32 Pad = 1 + FMath::CeilToInt(3.f * EdgeSigma);

	TArray<float> DensityPadded;
	int32 DPW = 0;
	int32 DPH = 0;
	BuildPaddedDensity(Density, W, H, Pad, DensityPadded, DPW, DPH);
	BlurField(DensityPadded, DPW, DPH, EdgeSigma);

	// ---- 3. 轮廓：和 ContourTriangulated 基线一样，保留飞白/孔洞
	TArray<FVector2D> ContourPts;
	TArray<FIntPoint> ContourRanges;
	ExtractContourLoops(DensityPadded, DPW, DPH, Level, ContourPts, ContourRanges);
	if (ContourRanges.Num() == 0)
	{
		return false;
	}

	struct FLoop
	{
		TArray<FVector2D> Pts;
		float Area2 = 0.f;
		bool bHole = false;
	};

	TArray<FLoop> BaseLoops;
	BaseLoops.Reserve(ContourRanges.Num());
	for (const FIntPoint& Range : ContourRanges)
	{
		if (Range.Y < 4)
		{
			continue;
		}
		FLoop L;
		L.Pts.Append(ContourPts.GetData() + Range.X, Range.Y);
		if (FMath::Abs(LoopArea2(L.Pts)) * 0.5f < 8.f)
		{
			continue;
		}
		// 3 次比 2 次更圆润；只在 MR 路径，图片路径的 Build 仍是 2 次
		SmoothLoop(L.Pts, 3, 0.3f);
		if (FMath::Abs(LoopArea2(L.Pts)) * 0.5f < 6.f)
		{
			continue;
		}
		BaseLoops.Add(MoveTemp(L));
	}
	if (BaseLoops.Num() == 0)
	{
		return false;
	}

	// 轮廓点预算：给内部采样留面数；/8 比纯挤出更保守
	const int32 MaxPoints = FMath::Clamp(Params.TriangleBudget / 8, 32, 360);
	float SimplifyTol = FMath::Clamp(GlyphStrokeW * 0.06f, 0.35f, 1.2f);

	TArray<FLoop> Loops;
	int32 TotalPoints = 0;
	for (int32 Iter = 0; Iter < 10; ++Iter)
	{
		TArray<FLoop> Candidate;
		Candidate.Reserve(BaseLoops.Num());
		int32 Count = 0;
		for (const FLoop& Src : BaseLoops)
		{
			TArray<FVector2D> S = Src.Pts;
			SimplifyLoop(S, SimplifyTol);
			if (S.Num() < 4)
			{
				continue;
			}
			FLoop L;
			L.Pts = MoveTemp(S);
			Count += L.Pts.Num();
			Candidate.Add(MoveTemp(L));
		}
		if (Candidate.Num() == 0)
		{
			return false;
		}
		Loops = MoveTemp(Candidate);
		TotalPoints = Count;
		if (TotalPoints <= MaxPoints)
		{
			break;
		}
		SimplifyTol *= 1.4f;
	}

	// 简化后重新判定外环/孔洞
	float OuterSign = 1.f;
	{
		float MaxAbs = 0.f;
		for (const FLoop& L : Loops)
		{
			const float A2 = LoopArea2(L.Pts);
			if (FMath::Abs(A2) > MaxAbs)
			{
				MaxAbs = FMath::Abs(A2);
				OuterSign = (A2 >= 0.f) ? 1.f : -1.f;
			}
		}
	}
	for (FLoop& L : Loops)
	{
		L.Area2 = LoopArea2(L.Pts);
		L.bHole = ((L.Area2 >= 0.f) ? 1.f : -1.f) != OuterSign;
	}

	// ---- 4. 内部距离场：圆弧剖面、整字穹顶、边缘圆角都从这里取 Sdf
	TArray<uint8> InsidePadded;
	InsidePadded.SetNumUninitialized(DPW * DPH);
	for (int32 i = 0; i < DPW * DPH; ++i)
	{
		InsidePadded[i] = (DensityPadded[i] >= Level) ? 1 : 0;
	}
	TArray<uint8> InvPadded;
	InvPadded.SetNumUninitialized(DPW * DPH);
	for (int32 i = 0; i < DPW * DPH; ++i)
	{
		InvPadded[i] = InsidePadded[i] ? 0 : 1;
	}
	TArray<float> DistPadded;
	CalliMath::EDT2D(InvPadded, DPW, DPH, DistPadded);

	float MaxDist = 1.f;
	for (int32 i = 0; i < DPW * DPH; ++i)
	{
		if (InsidePadded[i])
		{
			MaxDist = FMath::Max(MaxDist, DistPadded[i]);
		}
	}

	// ---- 5. 高度参数：全部乘这个字实测的笔画宽/字高
	const float MaxH = FMath::Max(GlyphStrokeW * Params.ReliefHeightRatio, 0.6f);
	const float BaseH = FMath::Clamp(GlyphStrokeW * Params.BaseThicknessRatio, 0.f, MaxH);
	const float ReliefW = FMath::Max(GlyphStrokeW * Params.ReliefWidthRatio, 0.6f);
	const float DomeH = FMath::Max(Params.DomeHeightRatio * float(H), 0.f);
	const float RoundW = FMath::Max(Params.EdgeRoundRatio * GlyphStrokeW, 1.f);
	const float Gamma = FMath::Max(Params.DensityHeightGamma, 0.05f);
	const float MinDensity = FMath::Clamp(Params.MinDensityHeightFactor, 0.f, 1.f);

	const float HalfW = float(W) * 0.5f;
	const float HalfH = float(H) * 0.5f;

	auto ToUV = [&](const FVector2D& P)
	{
		return FVector2D(
			FMath::Clamp((float(P.X) - float(Pad)) / float(FMath::Max(W, 1)), 0.f, 1.f),
			FMath::Clamp((float(P.Y) - float(Pad)) / float(FMath::Max(H, 1)), 0.f, 1.f));
	};

	auto AddVert = [&](const FVector2D& P, float X, const FVector& Normal) -> int32
	{
		Out.Vertices.Add(FVector(X,
			(float(P.X) - float(Pad)) - HalfW,
			HalfH - (float(P.Y) - float(Pad))));
		Out.Normals.Add(Normal);
		Out.UVs.Add(ToUV(P));
		return Out.Vertices.Num() - 1;
	};

	auto AddTri = [&](int32 A, int32 B, int32 C, const FVector& DesiredNormal)
	{
		const FVector Face = FVector::CrossProduct(
			Out.Vertices[C] - Out.Vertices[A],
			Out.Vertices[B] - Out.Vertices[A]);
		if (FVector::DotProduct(Face, DesiredNormal) < 0.f)
		{
			Swap(B, C);
		}
		Out.Triangles.Add(A);
		Out.Triangles.Add(B);
		Out.Triangles.Add(C);
	};

	auto PointInLoop = [](const FVector2D& P, const TArray<FVector2D>& Poly) -> bool
	{
		bool bInside = false;
		const int32 N = Poly.Num();
		for (int32 i = 0, j = N - 1; i < N; j = i++)
		{
			const FVector2D& A = Poly[i];
			const FVector2D& B = Poly[j];
			if (((A.Y > P.Y) != (B.Y > P.Y)) &&
				(P.X < (B.X - A.X) * (P.Y - A.Y) / (B.Y - A.Y) + A.X))
			{
				bInside = !bInside;
			}
		}
		return bInside;
	};

	auto IsInsideLoops = [&](const FVector2D& P) -> bool
	{
		int32 Crossings = 0;
		for (const FLoop& L : Loops)
		{
			if (PointInLoop(P, L.Pts))
			{
				++Crossings;
			}
		}
		return (Crossings % 2) == 1;
	};

	auto HeightAt = [&](float Sdf, float DomeNorm, float D) -> float
	{
		const float T = FMath::Clamp(Sdf / ReliefW, 0.f, 1.f);
		const float Arc = FMath::Sqrt(FMath::Max(0.f, 1.f - (1.f - T) * (1.f - T)));
		const float Hgt = BaseH + (MaxH - BaseH) * Arc;
		const float Edge = FMath::SmoothStep(0.f, RoundW, Sdf);
		const float Dome = DomeH * FMath::SmoothStep(0.f, 1.f, DomeNorm);
		const float Dn = FMath::Clamp((D - Level) / FMath::Max(1.f - Level, 1e-3f), 0.f, 1.f);
		const float Df = MinDensity + (1.f - MinDensity) * FMath::Pow(Dn, Gamma);
		return (Hgt * Edge + Dome) * Df;
	};

	// 采样步长上限：默认 3px，剪影更细；面数超预算时逐级翻倍到上限为止
	const int32 MaxStep = FMath::Clamp(Params.MaxSampleStep, 1, 8);
	const int32 BaseStep = FMath::Clamp(FMath::RoundToInt(GlyphStrokeW * 0.75f), 1, MaxStep);

	auto BuildWithStep = [&](int32 Step, int32& OutInteriorCount, int32& OutContourCount) -> bool
	{
		Out.Reset();

		TArray<FVector2D> InteriorPts;
		InteriorPts.Reserve((W / FMath::Max(1, Step)) * (H / FMath::Max(1, Step)));
		for (int32 Y = Pad + Step / 2; Y < Pad + H; Y += Step)
		{
			for (int32 X = Pad + Step / 2; X < Pad + W; X += Step)
			{
				const int32 Index = Y * DPW + X;
				if (Index < 0 || Index >= InsidePadded.Num() || !InsidePadded[Index])
				{
					continue;
				}
				const FVector2D P(static_cast<float>(X), static_cast<float>(Y));
				if (!IsInsideLoops(P))
				{
					continue;
				}
				InteriorPts.Add(P);
			}
		}

		TConstrainedDelaunay2<double> Tri;
		Tri.FillRule = TConstrainedDelaunay2<double>::EFillRule::Odd;

		for (const FLoop& L : Loops)
		{
			const int32 N = L.Pts.Num();
			if (N < 4)
			{
				continue;
			}
			const int32 Base = Tri.Vertices.Num();
			for (const FVector2D& P : L.Pts)
			{
				Tri.Vertices.Add(UE::Math::TVector2<double>(P.X, P.Y));
			}
			TArray<FIndex2i>& Edges = L.bHole ? Tri.HoleEdges : Tri.Edges;
			for (int32 i = 0; i < N; ++i)
			{
				Edges.Add(FIndex2i(Base + i, Base + ((i + 1) % N)));
			}
		}

		const int32 ContourCount = Tri.Vertices.Num();
		OutContourCount = ContourCount;
		OutInteriorCount = InteriorPts.Num();
		for (const FVector2D& P : InteriorPts)
		{
			Tri.Vertices.Add(UE::Math::TVector2<double>(P.X, P.Y));
		}

		if (Tri.Vertices.Num() < 3 || !Tri.Triangulate() || Tri.Triangles.Num() == 0)
		{
			return false;
		}

		const int32 N = Tri.Vertices.Num();
		TArray<float> Heights;
		Heights.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i)
		{
			if (i < ContourCount)
			{
				Heights[i] = 0.f;
				continue;
			}
			const FVector2D P(float(Tri.Vertices[i].X), float(Tri.Vertices[i].Y));
			const float D = CalliMath::BilinearSample(DensityPadded, DPW, DPH, P.X, P.Y);
			const float Dist = CalliMath::BilinearSample(DistPadded, DPW, DPH, P.X, P.Y);
			const float Sdf = FMath::Max(0.f, Dist - 0.5f);
			const float DomeNorm = FMath::Clamp(Dist / MaxDist, 0.f, 1.f);
			Heights[i] = HeightAt(Sdf, DomeNorm, D);
		}

		// 正面（-X）与背面（X=0）：轮廓点高度为 0，两面在同一条轮廓线上闭合，无需侧壁
		const int32 FrontBase = 0;
		const int32 BackBase = N;
		for (int32 i = 0; i < N; ++i)
		{
			const FVector2D P(float(Tri.Vertices[i].X), float(Tri.Vertices[i].Y));
			AddVert(P, -Heights[i], FVector(-1.f, 0.f, 0.f));
		}
		for (int32 i = 0; i < N; ++i)
		{
			const FVector2D P(float(Tri.Vertices[i].X), float(Tri.Vertices[i].Y));
			AddVert(P, 0.f, FVector(1.f, 0.f, 0.f));
		}

		for (const FIndex3i& T : Tri.Triangles)
		{
			AddTri(FrontBase + T.A, FrontBase + T.B, FrontBase + T.C, FVector(-1.f, 0.f, 0.f));
			AddTri(BackBase + T.A, BackBase + T.B, BackBase + T.C, FVector(1.f, 0.f, 0.f));
		}

		// 平滑法线：按面积加权累加；正/背面顶点分开，不会互相污染
		TArray<FVector> Accum;
		Accum.Init(FVector::ZeroVector, Out.Vertices.Num());
		for (int32 t = 0; t + 2 < Out.Triangles.Num(); t += 3)
		{
			const int32 A = Out.Triangles[t];
			const int32 B = Out.Triangles[t + 1];
			const int32 C = Out.Triangles[t + 2];
			const FVector Face = FVector::CrossProduct(
				Out.Vertices[C] - Out.Vertices[A],
				Out.Vertices[B] - Out.Vertices[A]);
			Accum[A] += Face;
			Accum[B] += Face;
			Accum[C] += Face;
		}
		for (int32 i = 0; i < Out.Vertices.Num(); ++i)
		{
			if (Accum[i].SizeSquared() > 1e-8f)
			{
				Out.Normals[i] = Accum[i].GetSafeNormal();
			}
		}

		Out.PixelStep = Step;
		Out.StrokeWidthPx = GlyphStrokeW;
		return Out.Triangles.Num() > 0;
	};

	int32 UsedStep = BaseStep;
	int32 UsedInterior = 0;
	int32 UsedContour = 0;
	int32 LastTriedStep = 0;
	bool bBuilt = false;
	FCalliMeshData BestMesh;

	for (int32 Attempt = 0; Attempt < 4; ++Attempt)
	{
		const int32 TryStep = FMath::Min(BaseStep << Attempt, MaxStep);
		if (TryStep == LastTriedStep)
		{
			break;   // 步长已到上限，再试一次结果一样
		}
		LastTriedStep = TryStep;

		int32 TryInterior = 0;
		int32 TryContour = 0;
		if (!BuildWithStep(TryStep, TryInterior, TryContour))
		{
			continue;
		}

		UsedStep = TryStep;
		UsedInterior = TryInterior;
		UsedContour = TryContour;
		BestMesh = Out;
		bBuilt = true;

		if (Out.Triangles.Num() / 3 <= Params.TriangleBudget)
		{
			break;
		}
	}

	if (!bBuilt)
	{
		return false;
	}
	Out = MoveTemp(BestMesh);

	UE_LOG(LogTemp, Log,
		TEXT("[Calli3D] 混合浮雕：环=%d 轮廓点=%d 内部点=%d 顶点=%d 三角面=%d 最大高度=%.2fpx 笔画宽=%.2fpx 步长=%d"),
		Loops.Num(), UsedContour, UsedInterior, Out.Vertices.Num(), Out.Triangles.Num() / 3,
		MaxH + DomeH, GlyphStrokeW, UsedStep);

	return Out.Vertices.Num() > 0 && Out.Triangles.Num() >= 3;
}
