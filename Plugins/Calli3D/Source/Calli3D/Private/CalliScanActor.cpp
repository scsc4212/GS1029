#include "CalliScanActor.h"

#include "Async/Async.h"
#include "Calli3DExtractor.h"
#include "Calli3DMeshBuilder.h"
#include "CalliMountActor.h"
#include "CalliMountSubsystem.h"
#include "CalliStickerTypes.h"
#include "CalliGlyphComponent.h"
#include "CalliPicoGrabComponent.h"
#include "CalliScanPreprocess.h"
#include "Components/ActorComponent.h"
#include "Components/BoxComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Misc/Paths.h"
#include "ProceduralMeshComponent.h"
#include "UObject/ConstructorHelpers.h"
#include "UObject/UnrealType.h"

#if WITH_EDITOR
#include "Editor.h"
#include "EditorViewportClient.h"
#include "Framework/Application/SlateApplication.h"
#include "LevelEditorViewport.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogCalliScan, Log, All);

namespace
{
	/**
	 * 字迹比对签名网格边长。
	 * 32×32 对细笔画太粗（一笔只占 1 格），48×48 既能区分形近字，
	 * 又不会因为 1~2px 的抖动把同一个字判成不同字。
	 */
	constexpr int32 GCalliGlyphCompareSignatureGrid = 48;
	/** 判定为墨的密度下限（和默认 OutlineDensity 同一量级） */
	constexpr float GCalliGlyphCompareInkThreshold = 0.1f;

	/**
	 * 从字块密度场生成比对快照。
	 *
	 * 旧版的问题（导致「毫不相干的两个字也有 70%+ 相似度」）：
	 *  1) 把整块框拉满 32×32 网格，字宽高比不同就变形；
	 *  2) 每格按「最浓的一格」归一化，真实墨量信息被抹掉；
	 *  3) 相似度用 1024 格的平均绝对差 —— 汉字笔画稀疏，两个字的空白格
	 *     往往占到 50%~80%，这些格子在两边都是 0、差值也是 0，等于白送分。
	 *     所以任意两个字天然就有 0.5~0.8 的地板分。
	 *
	 * 现在改为：墨迹包围盒等比缩放居中；每格存该格的**平均墨量**（含空格）；
	 * 后续相似度只在「有墨的地方」算，空白背景不参与计分。
	 */
	void BuildGlyphCompareData(const TArray<float>& Density, int32 W, int32 H, FCalliGlyphCompareData& Out)
	{
		Out = FCalliGlyphCompareData();
		if (W <= 0 || H <= 0 || Density.Num() != W * H)
		{
			return;
		}

		// 第一遍：墨迹包围盒 + 墨量加权质心
		int32 InkX0 = W;
		int32 InkY0 = H;
		int32 InkX1 = -1;
		int32 InkY1 = -1;
		double SumWeight = 0.0;
		double SumX = 0.0;
		double SumY = 0.0;

		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				const float D = Density[Y * W + X];
				if (D <= GCalliGlyphCompareInkThreshold)
				{
					continue;
				}
				InkX0 = FMath::Min(InkX0, X);
				InkY0 = FMath::Min(InkY0, Y);
				InkX1 = FMath::Max(InkX1, X);
				InkY1 = FMath::Max(InkY1, Y);
				SumWeight += D;
				SumX += D * double(X);
				SumY += D * double(Y);
			}
		}

		if (SumWeight <= KINDA_SMALL_NUMBER)
		{
			return;
		}

		Out.CentroidUV = FVector2D(
			float(SumX / SumWeight / double(W)),
			float(SumY / SumWeight / double(H)));

		// 只按墨迹包围盒缩放，不按用户框：框留白不同不会让同一个字变成两个尺寸
		const int32 InkW = FMath::Max(1, InkX1 - InkX0 + 1);
		const int32 InkH = FMath::Max(1, InkY1 - InkY0 + 1);
		const int32 Grid = GCalliGlyphCompareSignatureGrid;
		const float Fit = FMath::Min(float(Grid) / float(InkW), float(Grid) / float(InkH));
		const int32 CellsX = FMath::Clamp(FMath::RoundToInt(InkW * Fit), 1, Grid);
		const int32 CellsY = FMath::Clamp(FMath::RoundToInt(InkH * Fit), 1, Grid);
		const int32 OffsetX = (Grid - CellsX) / 2;
		const int32 OffsetY = (Grid - CellsY) / 2;

		TArray<double> InkSums;
		TArray<int32> CellArea;
		InkSums.SetNumZeroed(Grid * Grid);
		CellArea.SetNumZeroed(Grid * Grid);

		for (int32 Y = InkY0; Y <= InkY1; ++Y)
		{
			const int32 CY = FMath::Clamp((Y - InkY0) * CellsY / InkH, 0, CellsY - 1);
			for (int32 X = InkX0; X <= InkX1; ++X)
			{
				const int32 CX = FMath::Clamp((X - InkX0) * CellsX / InkW, 0, CellsX - 1);
				const int32 Idx = (OffsetY + CY) * Grid + OffsetX + CX;
				InkSums[Idx] += double(Density[Y * W + X]);
				++CellArea[Idx];
			}
		}

		Out.Signature.SetNumUninitialized(Grid * Grid);
		for (int32 i = 0; i < Grid * Grid; ++i)
		{
			const double Avg = CellArea[i] > 0 ? InkSums[i] / double(CellArea[i]) : 0.0;
			Out.Signature[i] = static_cast<uint8>(
				FMath::Clamp(FMath::RoundToInt(255.0 * Avg), 0, 255));
		}
		Out.bValid = true;
	}

	/**
	 * 两个字迹签名的相似度（0~1，1 = 完全一致）。
	 *
	 * 打分 = 0.7 × Chamfer 笔画距离分 + 0.3 × 模糊重叠分：
	 * - Chamfer：对每个墨迹格找对方最近的墨迹格，平均距离越近分越高。人眼判断
	 *   "两个字是不是重合"看的就是笔画离多远，细笔画错开半格也不会像软 Dice 那样腰斩。
	 * - 模糊重叠：3×3 高斯后的软 Dice，压住"整块多出来/少一块"的情况。
	 * 先按签名墨量质心对齐，再在 ±1 格内找最大值；另外在 ±20° 内搜小角度旋转，
	 * 抵消同一笔迹两次扫描之间的纸面对齐误差。
	 */
	float ComputeGlyphSignatureSimilarity(const TArray<uint8>& A, const TArray<uint8>& B,
		float* OutBestAngleDeg = nullptr)
	{
		const int32 Grid = GCalliGlyphCompareSignatureGrid;
		if (A.Num() != Grid * Grid || A.Num() != B.Num())
		{
			return -1.0f;
		}

		auto ToFloat = [Grid](const TArray<uint8>& S, TArray<float>& Out)
		{
			Out.SetNumUninitialized(Grid * Grid);
			for (int32 i = 0; i < Grid * Grid; ++i)
			{
				Out[i] = float(S[i]);
			}
		};

		auto Centroid = [Grid](const TArray<float>& S, float& OutX, float& OutY) -> bool
		{
			double Sum = 0.0;
			double SX = 0.0;
			double SY = 0.0;
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					const double V = S[Y * Grid + X];
					if (V <= 0.0)
					{
						continue;
					}
					Sum += V;
					SX += V * double(X);
					SY += V * double(Y);
				}
			}
			if (Sum <= 0.0)
			{
				return false;
			}
			OutX = float(SX / Sum);
			OutY = float(SY / Sum);
			return true;
		};

		auto Bilinear = [Grid](const TArray<float>& S, float X, float Y) -> float
		{
			if (X < 0.0f || Y < 0.0f || X > float(Grid - 1) || Y > float(Grid - 1))
			{
				return 0.0f;
			}
			const int32 X0 = FMath::FloorToInt(X);
			const int32 Y0 = FMath::FloorToInt(Y);
			const int32 X1 = FMath::Min(X0 + 1, Grid - 1);
			const int32 Y1 = FMath::Min(Y0 + 1, Grid - 1);
			const float FX = X - float(X0);
			const float FY = Y - float(Y0);
			const float V00 = S[Y0 * Grid + X0];
			const float V10 = S[Y0 * Grid + X1];
			const float V01 = S[Y1 * Grid + X0];
			const float V11 = S[Y1 * Grid + X1];
			return FMath::Lerp(FMath::Lerp(V00, V10, FX), FMath::Lerp(V01, V11, FX), FY);
		};

		auto RotateSignature = [Grid, &Bilinear](const TArray<float>& S, float Deg, TArray<float>& Out)
		{
			Out.SetNumUninitialized(Grid * Grid);
			const float Rad = FMath::DegreesToRadians(Deg);
			const float CosA = FMath::Cos(Rad);
			const float SinA = FMath::Sin(Rad);
			const float Center = float(Grid - 1) * 0.5f;
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					const float DX = float(X) - Center;
					const float DY = float(Y) - Center;
					const float SX = Center + DX * CosA + DY * SinA;
					const float SY = Center - DX * SinA + DY * CosA;
					Out[Y * Grid + X] = Bilinear(S, SX, SY);
				}
			}
		};

		auto BlurSignature = [Grid](const TArray<float>& S, TArray<float>& Out)
		{
			Out.SetNumUninitialized(Grid * Grid);
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					float Sum = 0.0f;
					for (int32 DY = -1; DY <= 1; ++DY)
					{
						const int32 YY = FMath::Clamp(Y + DY, 0, Grid - 1);
						const float WY = (DY == 0) ? 2.0f : 1.0f;
						for (int32 DX = -1; DX <= 1; ++DX)
						{
							const int32 XX = FMath::Clamp(X + DX, 0, Grid - 1);
							const float WX = (DX == 0) ? 2.0f : 1.0f;
							Sum += S[YY * Grid + XX] * WX * WY;
						}
					}
					Out[Y * Grid + X] = Sum / 16.0f;
				}
			}
		};

		auto ToBinary = [Grid](const TArray<float>& S, TArray<uint8>& Out)
		{
			Out.SetNumUninitialized(Grid * Grid);
			for (int32 i = 0; i < Grid * Grid; ++i)
			{
				Out[i] = (S[i] > 51.0f) ? 1 : 0;
			}
		};

		// 3-4 近似欧氏距离变换（单位：格），两遍顺序松弛
		auto DistanceTransform = [Grid](const TArray<uint8>& Bin, TArray<float>& Out)
		{
			const float Inf = 1.0e9f;
			Out.SetNumUninitialized(Grid * Grid);
			for (int32 i = 0; i < Grid * Grid; ++i)
			{
				Out[i] = Bin[i] ? 0.0f : Inf;
			}
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					float& D = Out[Y * Grid + X];
					if (D <= 0.0f)
					{
						continue;
					}
					if (X > 0)
					{
						D = FMath::Min(D, Out[Y * Grid + X - 1] + 1.0f);
					}
					if (Y > 0)
					{
						D = FMath::Min(D, Out[(Y - 1) * Grid + X] + 1.0f);
					}
					if (X > 0 && Y > 0)
					{
						D = FMath::Min(D, Out[(Y - 1) * Grid + X - 1] + 1.414f);
					}
					if (X + 1 < Grid && Y > 0)
					{
						D = FMath::Min(D, Out[(Y - 1) * Grid + X + 1] + 1.414f);
					}
				}
			}
			for (int32 Y = Grid - 1; Y >= 0; --Y)
			{
				for (int32 X = Grid - 1; X >= 0; --X)
				{
					float& D = Out[Y * Grid + X];
					if (D <= 0.0f)
					{
						continue;
					}
					if (X + 1 < Grid)
					{
						D = FMath::Min(D, Out[Y * Grid + X + 1] + 1.0f);
					}
					if (Y + 1 < Grid)
					{
						D = FMath::Min(D, Out[(Y + 1) * Grid + X] + 1.0f);
					}
					if (X + 1 < Grid && Y + 1 < Grid)
					{
						D = FMath::Min(D, Out[(Y + 1) * Grid + X + 1] + 1.414f);
					}
					if (X > 0 && Y + 1 < Grid)
					{
						D = FMath::Min(D, Out[(Y + 1) * Grid + X - 1] + 1.414f);
					}
				}
			}
		};

		/**
		 * 0.7×Chamfer 笔画距离 + 0.3×模糊重叠。
		 * 软 Dice 对细笔画太苛刻：错开半格就掉一半分（同一笔迹两次扫描只有 79%），
		 * 而 Chamfer 只看"笔画之间离多远"，和人眼判断一致。
		 */
		auto ShiftedScore = [Grid](const TArray<uint8>& BinA, const TArray<float>& DistA,
			const TArray<uint8>& BinB, const TArray<float>& DistB,
			const TArray<float>& BlurA, const TArray<float>& BlurB,
			int32 ShiftX, int32 ShiftY) -> float
		{
			double SumDistA = 0.0;
			int32 CountA = 0;
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					if (!BinA[Y * Grid + X])
					{
						continue;
					}
					const int32 BX = FMath::Clamp(X - ShiftX, 0, Grid - 1);
					const int32 BY = FMath::Clamp(Y - ShiftY, 0, Grid - 1);
					SumDistA += DistB[BY * Grid + BX];
					++CountA;
				}
			}

			double SumDistB = 0.0;
			int32 CountB = 0;
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					if (!BinB[Y * Grid + X])
					{
						continue;
					}
					const int32 AX = FMath::Clamp(X + ShiftX, 0, Grid - 1);
					const int32 AY = FMath::Clamp(Y + ShiftY, 0, Grid - 1);
					SumDistB += DistA[AY * Grid + AX];
					++CountB;
				}
			}
			if (CountA == 0 || CountB == 0)
			{
				return 0.0f;
			}

			const double MeanDist = 0.5 * (SumDistA / CountA + SumDistB / CountB);
			const float ChamferScore = FMath::Exp(float(-MeanDist) / 2.5f);

			double SumA = 0.0;
			double SumB = 0.0;
			double SumMin = 0.0;
			for (int32 Y = 0; Y < Grid; ++Y)
			{
				for (int32 X = 0; X < Grid; ++X)
				{
					const float VA = BlurA[Y * Grid + X];
					const int32 BX = FMath::Clamp(X - ShiftX, 0, Grid - 1);
					const int32 BY = FMath::Clamp(Y - ShiftY, 0, Grid - 1);
					const float VB = BlurB[BY * Grid + BX];
					SumA += VA;
					SumB += VB;
					SumMin += FMath::Min(VA, VB);
				}
			}
			const double Denom = SumA + SumB;
			const float OverlapScore = Denom > 0.0 ? float(2.0 * SumMin / Denom) : 0.0f;
			return FMath::Clamp(0.7f * ChamferScore + 0.3f * OverlapScore, 0.0f, 1.0f);
		};

		TArray<float> FA;
		TArray<float> FB;
		ToFloat(A, FA);
		ToFloat(B, FB);

		float AX = 0.0f;
		float AY = 0.0f;
		float BX = 0.0f;
		float BY = 0.0f;
		if (!Centroid(FA, AX, AY) || !Centroid(FB, BX, BY))
		{
			return 0.0f;
		}

		// A 端的二值墨迹 / 距离场 / 模糊只算一次
		TArray<uint8> BinA;
		TArray<float> DistA;
		TArray<float> BlurA;
		ToBinary(FA, BinA);
		DistanceTransform(BinA, DistA);
		BlurSignature(FA, BlurA);

		float Best = 0.0f;
		float BestAngle = 0.0f;
		TArray<float> Rotated;
		TArray<uint8> BinB;
		TArray<float> DistB;
		TArray<float> BlurB;

		// 同一个字迹两次扫描经常会差几度（纸面矫正不保证完全一致），只平移对不上，
		// 必须再搜一遍小角度旋转。实测同一笔迹差 10° 时：只平移 0.36，带旋转 0.83；
		// 而不同的字（阳 vs 好）带旋转也只有 0.31，不会误判。
		for (float Angle = -20.0f; Angle <= 20.0f + KINDA_SMALL_NUMBER; Angle += 4.0f)
		{
			const TArray<float>* Source = &FB;
			if (!FMath::IsNearlyZero(Angle))
			{
				RotateSignature(FB, Angle, Rotated);
				Source = &Rotated;
			}

			float RX = 0.0f;
			float RY = 0.0f;
			if (!Centroid(*Source, RX, RY))
			{
				continue;
			}
			const int32 BaseShiftX = FMath::RoundToInt(AX - RX);
			const int32 BaseShiftY = FMath::RoundToInt(AY - RY);

			ToBinary(*Source, BinB);
			DistanceTransform(BinB, DistB);
			BlurSignature(*Source, BlurB);

			for (int32 DY = -1; DY <= 1; ++DY)
			{
				for (int32 DX = -1; DX <= 1; ++DX)
				{
					const float Value = ShiftedScore(BinA, DistA, BinB, DistB, BlurA, BlurB,
						BaseShiftX + DX, BaseShiftY + DY);
					if (Value > Best)
					{
						Best = Value;
						BestAngle = Angle;
					}
				}
			}
		}

		if (OutBestAngleDeg)
		{
			*OutBestAngleDeg = BestAngle;
		}
		return FMath::Clamp(Best, 0.0f, 1.0f);
	}

	/** 后台线程算完、交回游戏线程的结果集（纯 POD，可以安全跨线程） */
	struct FCalliScanOutput
	{
		int32 Generation = 0;
		bool bSuccess = false;
		FString Error;
		FString Diagnostic;
		FString LineDiagnostic;
		double Seconds = 0.0;

		/**
		 * 原始彩色图（只用于在纸面上显示源图，和提取完全无关）。
		 * 必须在去格线**之前**拷一份：去格线会就地改像素，而用户要看的是原始纸面。
		 */
		FCalliColorImage OriginalColor;

		/**
		 * 整份提取结果（含 W*H 的密度场）。
		 * 必须整份留住：用户调完框后要按**他的框**重新取密度场再建网格，
		 * 只留 Boxes 的话模型只能按识别框建，调框就白调了。
		 */
		FCalliExtractResult Result;
	};

	/** 相对路径依次按 ProjectContentDir / ProjectDir 找（与书法纸 Actor 的行为一致） */
	FString ResolveImagePath(const FString& InPath)
	{
		const FString Trimmed = InPath.TrimStartAndEnd();
		if (Trimmed.IsEmpty())
		{
			return FString();
		}

		TArray<FString> Candidates;
		if (FPaths::IsRelative(Trimmed))
		{
			Candidates.Add(FPaths::Combine(FPaths::ProjectContentDir(), Trimmed));
			Candidates.Add(FPaths::Combine(FPaths::ProjectDir(), Trimmed));
		}
		else
		{
			Candidates.Add(Trimmed);
			Candidates.Add(FPaths::Combine(FPaths::ProjectContentDir(), Trimmed));
		}

		for (const FString& Candidate : Candidates)
		{
			if (FPaths::FileExists(Candidate))
			{
				return FPaths::ConvertRelativePathToFull(Candidate);
			}
		}

		UE_LOG(LogCalliScan, Error, TEXT("[CalliScan] 找不到图片：%s（试过：%s）"),
			*InPath, *FString::Join(Candidates, TEXT(" | ")));
		return FString();
	}

	/** 两个像素框是否完全一样（判断「用户到底动没动过」） */
	bool SameBox(const FCalliGlyphBox& A, const FCalliGlyphBox& B)
	{
		return A.X0 == B.X0 && A.Y0 == B.Y0 && A.X1 == B.X1 && A.Y1 == B.Y1;
	}

	/**
	 * 彩色（BGRA）→ 0..255 灰度。
	 * 权重与 FCalliExtractor::LoadGrayImage 完全一致，保证「相机帧」和「读盘图片」
	 * 走的是同一套阈值，不会因为入口不同而改变识别结果。
	 */
	void ConvertColorToGray(const TArray<FColor>& In, TArray<float>& Out)
	{
		Out.SetNumUninitialized(In.Num());
		for (int32 Index = 0; Index < In.Num(); ++Index)
		{
			const FColor& Pixel = In[Index];
			Out[Index] = 0.114f * Pixel.B + 0.587f * Pixel.G + 0.299f * Pixel.R;
		}
	}

	/**
	 * 纸边抑制：把纸图最外一圈替换成纸色亮度。
	 * 纸边阴影/桌面/折痕一定贴着边界，这一步把它们从灰度图里抹掉，
	 * 后面的 Sauvola 就不会把它们判成墨，也不会和字的笔画连成一片。
	 * 只改灰度图，不动彩色图（显示的原始画面保持原样）。
	 */
	void SuppressPaperBorder(FCalliGrayImage& Gray, float MarginRatio)
	{
		const int32 W = Gray.Width;
		const int32 H = Gray.Height;
		if (W <= 0 || H <= 0 || Gray.Data.Num() != W * H || MarginRatio <= 0.f)
		{
			return;
		}

		const int32 Margin = FMath::Clamp(
			FMath::RoundToInt(MarginRatio * float(FMath::Min(W, H))), 0, FMath::Min(W, H) / 4);
		if (Margin <= 0)
		{
			return;
		}

		// 纸色亮度：全图 90% 分位（纸占绝大多数像素；字再大也不会超过 10%）
		int32 Hist[256] = { 0 };
		for (const float V : Gray.Data)
		{
			++Hist[FMath::Clamp(FMath::RoundToInt(V), 0, 255)];
		}
		int32 Acc = 0;
		const int32 Target = FMath::Max(1, Gray.Data.Num() / 10);
		float PaperLevel = 220.f;
		for (int32 L = 255; L >= 0; --L)
		{
			Acc += Hist[L];
			if (Acc >= Target)
			{
				PaperLevel = float(L);
				break;
			}
		}

		for (int32 Y = 0; Y < H; ++Y)
		{
			const bool bBorderRow = (Y < Margin) || (Y >= H - Margin);
			for (int32 X = 0; X < W; ++X)
			{
				if (bBorderRow || X < Margin || X >= W - Margin)
				{
					Gray.Data[Y * W + X] = PaperLevel;
				}
			}
		}
	}

	// ==================================================================
	// V1.5 多帧融合（只服务 MR 实时路径）
	//
	// 目标：注视停留期间会连续解出多帧正视纸面图，每帧都是同一张纸、同一个字，
	// 但纸面位姿/米制比例略有差异。把每帧按「纸面物理坐标」重投影到参考帧
	// （最新帧）的网格上，亚像素采样后叠加，就能用多个独立采样把笔画边缘和
	// 灰度噪声压下去 —— 这正是单帧低分辨率（笔画只有 2~6px）最缺的东西。
	//
	// 输出尺寸刻意与参考帧完全一致：候选框、PointerLockedBox、SourceMmPerPixel
	// 的坐标系都不需要动。
	// ==================================================================

	/** 一帧的「融合网格像素 → 该帧像素」2D 仿射映射（网格 = 参考帧的 K 倍） */
	struct FCalliMrFrameMap
	{
		/** u = A0 + A1*gx + A2*gy */
		float A0 = 0.f, A1 = 1.f, A2 = 0.f;
		/** v = B0 + B1*gx + B2*gy */
		float B0 = 0.f, B1 = 0.f, B2 = 1.f;
	};

	/**
	 * 网格像素 → 参考帧纸面局部(cm) → 世界 → 目标帧纸面局部(cm) → 目标帧像素。
	 *
	 * 纸面位姿约定（与 FCalliPaperSolution::PaperWorld 一致）：
	 *   原点 = 重采样图中心；+Y = 图的右方向；+Z = 图的上方向（图像 y 向下 = -Z）。
	 */
	FCalliMrFrameMap BuildMrFrameMap(const FCalliMrScanFrame& Ref, const FCalliMrScanFrame& Frame, int32 K)
	{
		const float Sr = FMath::Max(Ref.MmPerPixel, 0.01f) * 0.1f;   // cm/px
		const float Sf = FMath::Max(Frame.MmPerPixel, 0.01f) * 0.1f;
		const float Kf = float(FMath::Max(1, K));

		const FVector ExR = Ref.PaperWorld.GetUnitAxis(EAxis::Y);
		const FVector EzR = Ref.PaperWorld.GetUnitAxis(EAxis::Z);
		const FVector Or = Ref.PaperWorld.GetLocation();

		const FVector ExF = Frame.PaperWorld.GetUnitAxis(EAxis::Y);
		const FVector EzF = Frame.PaperWorld.GetUnitAxis(EAxis::Z);
		const FVector Of = Frame.PaperWorld.GetLocation();

		// 网格像素 (gx,gy) 在参考纸面系里的世界位置 = LC + LA*gx + LB*gy。
		// 坐标约定：网格索引 g 覆盖参考帧的整幅图像素范围 [-0.5, W-0.5]，
		// 即网格像素 g 的中心对应参考帧连续像素坐标 (g + 0.5) / K - 0.5。
		const FVector LA = ExR * (Sr / Kf);
		const FVector LB = -EzR * (Sr / Kf);
		const FVector LC = Or
			+ ExR * (Sr * (0.5f / Kf - 0.5f * Ref.Width))
			+ EzR * (Sr * (0.5f * Ref.Height - 0.5f / Kf));

		const FVector D = LC - Of;

		FCalliMrFrameMap Map;
		Map.A1 = float(FVector::DotProduct(LA, ExF)) / Sf;
		Map.A2 = float(FVector::DotProduct(LB, ExF)) / Sf;
		Map.A0 = float(FVector::DotProduct(D, ExF)) / Sf + 0.5f * Frame.Width - 0.5f;
		Map.B1 = -float(FVector::DotProduct(LA, EzF)) / Sf;
		Map.B2 = -float(FVector::DotProduct(LB, EzF)) / Sf;
		Map.B0 = -float(FVector::DotProduct(D, EzF)) / Sf + 0.5f * Frame.Height - 0.5f;
		return Map;
	}

	/** 双线性采样：连续坐标约定为「整数 = 像素中心」；越界返回 false */
	bool SampleGrayBilinear(const TArray<float>& Gray, int32 W, int32 H, float Px, float Py, float& Out)
	{
		if (W <= 0 || H <= 0 || Gray.Num() != W * H)
		{
			return false;
		}
		// 图像覆盖 [-0.5, W-0.5]；边缘半个像素内按最近边缘像素处理，不做外插
		if (Px < -0.5f || Py < -0.5f || Px > float(W) - 0.5f || Py > float(H) - 0.5f)
		{
			return false;
		}

		Px = FMath::Clamp(Px, 0.f, float(W - 1));
		Py = FMath::Clamp(Py, 0.f, float(H - 1));

		const int32 X0 = FMath::Clamp(FMath::FloorToInt(Px), 0, W - 1);
		const int32 Y0 = FMath::Clamp(FMath::FloorToInt(Py), 0, H - 1);
		const int32 X1 = FMath::Min(X0 + 1, W - 1);
		const int32 Y1 = FMath::Min(Y0 + 1, H - 1);
		const float Fx = Px - float(X0);
		const float Fy = Py - float(Y0);

		const float V00 = Gray[Y0 * W + X0];
		const float V10 = Gray[Y0 * W + X1];
		const float V01 = Gray[Y1 * W + X0];
		const float V11 = Gray[Y1 * W + X1];
		Out = FMath::Lerp(FMath::Lerp(V00, V10, Fx), FMath::Lerp(V01, V11, Fx), Fy);
		return true;
	}

	/** 粗网格墨量图：只用于帧间平移搜索的 NCC（步长压到 <=192 点，代价可控） */
	struct FCalliMrCoarseMap
	{
		TArray<float> Ink;
		TArray<uint8> Valid;
		int32 Width = 0;
		int32 Height = 0;
	};

	FCalliMrCoarseMap BuildMrCoarseInkMap(const TArray<float>& Gray, int32 W, int32 H,
		const FCalliMrFrameMap& Map, int32 GridW, int32 GridH, int32 Stride)
	{
		FCalliMrCoarseMap Out;
		Out.Width = FMath::Max(1, FMath::DivideAndRoundUp(GridW, FMath::Max(1, Stride)));
		Out.Height = FMath::Max(1, FMath::DivideAndRoundUp(GridH, FMath::Max(1, Stride)));
		Out.Ink.Init(0.f, Out.Width * Out.Height);
		Out.Valid.Init(0, Out.Width * Out.Height);

		TArray<float> Samples;
		Samples.Reserve(Out.Width * Out.Height);

		for (int32 Cy = 0; Cy < Out.Height; ++Cy)
		{
			const float Gy = float(Cy * Stride) + 0.5f * float(Stride);
			for (int32 Cx = 0; Cx < Out.Width; ++Cx)
			{
				const float Gx = float(Cx * Stride) + 0.5f * float(Stride);
				const float Px = Map.A0 + Map.A1 * Gx + Map.A2 * Gy;
				const float Py = Map.B0 + Map.B1 * Gx + Map.B2 * Gy;

				float V = 0.f;
				if (SampleGrayBilinear(Gray, W, H, Px, Py, V))
				{
					const int32 Idx = Cy * Out.Width + Cx;
					Out.Ink[Idx] = V;
					Out.Valid[Idx] = 1;
					Samples.Add(V);
				}
			}
		}

		// 纸色 = 采样灰度的 75 分位；墨量 = 比纸暗多少（只保留正方向）。
		// 这样不同帧的曝光差不影响对齐，NCC 本身又对增益/偏置不敏感。
		float Paper = 255.f;
		if (Samples.Num() > 0)
		{
			Samples.Sort();
			Paper = Samples[FMath::Clamp(
				FMath::RoundToInt(0.75f * float(Samples.Num() - 1)), 0, Samples.Num() - 1)];
		}
		for (int32 Idx = 0; Idx < Out.Ink.Num(); ++Idx)
		{
			Out.Ink[Idx] = Out.Valid[Idx] ? FMath::Max(0.f, Paper - Out.Ink[Idx]) : 0.f;
		}
		return Out;
	}

	/** 两张粗网格墨量图在给定平移下的归一化互相关；重叠样本太少返回 -1 */
	float ScoreMrInkNCC(const FCalliMrCoarseMap& Ref, const FCalliMrCoarseMap& Other,
		int32 ShiftX, int32 ShiftY)
	{
		double SumA = 0.0;
		double SumB = 0.0;
		double SumAA = 0.0;
		double SumBB = 0.0;
		double SumAB = 0.0;
		int32 Count = 0;

		for (int32 Y = 0; Y < Ref.Height; ++Y)
		{
			const int32 OY = Y + ShiftY;
			if (OY < 0 || OY >= Other.Height)
			{
				continue;
			}
			for (int32 X = 0; X < Ref.Width; ++X)
			{
				const int32 OX = X + ShiftX;
				if (OX < 0 || OX >= Other.Width)
				{
					continue;
				}

				const int32 RefIdx = Y * Ref.Width + X;
				const int32 OtherIdx = OY * Other.Width + OX;
				if (!Ref.Valid[RefIdx] || !Other.Valid[OtherIdx])
				{
					continue;
				}

				const double A = Ref.Ink[RefIdx];
				const double B = Other.Ink[OtherIdx];
				SumA += A;
				SumB += B;
				SumAA += A * A;
				SumBB += B * B;
				SumAB += A * B;
				++Count;
			}
		}

		if (Count < 32)
		{
			return -1.f;
		}

		const double N = double(Count);
		const double VarA = SumAA - SumA * SumA / N;
		const double VarB = SumBB - SumB * SumB / N;
		if (VarA <= 1e-6 || VarB <= 1e-6)
		{
			return 0.f;
		}
		return float((SumAB - SumA * SumB / N) / FMath::Sqrt(VarA * VarB));
	}

	struct FCalliMrFusionStats
	{
		int32 UsedFrames = 0;
		int32 RejectedFrames = 0;
		float MeanNCC = 0.f;
		int32 GridWidth = 0;
		int32 GridHeight = 0;
		int32 SuperSample = 1;
		double Seconds = 0.0;
	};

	/**
	 * 融合完成后按单字锁定框裁切：框外填纸色。
	 * 融合是在「未裁切」的整幅 rect 图上做的（这样一次会话里的每一帧都能进缓冲），
	 * 输出前再按相机 Actor 的锁定框裁一次，结果就和单帧路径完全一致。
	 */
	void CropMrFusedGray(FCalliGrayImage& Gray, const FCalliGlyphBox& Box)
	{
		const int32 W = Gray.Width;
		const int32 H = Gray.Height;
		if (W <= 0 || H <= 0 || Gray.Data.Num() != W * H)
		{
			return;
		}

		const int32 X0 = FMath::Clamp(Box.X0, 0, W);
		const int32 Y0 = FMath::Clamp(Box.Y0, 0, H);
		const int32 X1 = FMath::Clamp(Box.X1, 0, W);
		const int32 Y1 = FMath::Clamp(Box.Y1, 0, H);
		if (X1 <= X0 || Y1 <= Y0)
		{
			return;
		}

		// 纸色 = 融合图的高分位；框外用一个常量填，和 BuildSingleGlyphImage 的纸色填充等价
		TArray<float> Samples;
		Samples.Reserve(Gray.Data.Num() / 16 + 1);
		for (int32 P = 0; P < Gray.Data.Num(); P += 17)
		{
			Samples.Add(Gray.Data[P]);
		}
		float Paper = 200.f;
		if (Samples.Num() > 0)
		{
			Samples.Sort();
			Paper = Samples[FMath::Clamp(
				FMath::RoundToInt(0.75f * float(Samples.Num() - 1)), 0, Samples.Num() - 1)];
		}

		for (int32 Y = 0; Y < H; ++Y)
		{
			float* Row = Gray.Data.GetData() + Y * W;
			if (Y < Y0 || Y >= Y1)
			{
				for (int32 X = 0; X < W; ++X)
				{
					Row[X] = Paper;
				}
				continue;
			}
			for (int32 X = 0; X < W; ++X)
			{
				if (X < X0 || X >= X1)
				{
					Row[X] = Paper;
				}
			}
		}
	}

	/**
	 * 多帧融合主流程：参考帧（最新帧）永远参与，其余帧先做 NCC 平移搜索与门限拒绝，
	 * 再累积到 K 倍网格，最后 K×K 盒式下采样回参考帧尺寸。
	 * 可用帧 < 2 时返回 false（调用方退回单帧路径）。
	 */
	bool FuseMrFrames(const TArray<FCalliMrScanFrame>& Frames, bool bInkColorPrior,
		const FCalliInkColorParams& InkParams,
		int32 RequestedSuperSample, int32 MaxGridPixels, float MinNCC, int32 SearchPixels,
		FCalliGrayImage& OutGray, FCalliMrFusionStats& OutStats, FString& OutDiagnostic)
	{
		const double T0 = FPlatformTime::Seconds();

		if (Frames.Num() < 2)
		{
			return false;
		}

		const FCalliMrScanFrame& Ref = Frames.Last();
		if (Ref.Width <= 0 || Ref.Height <= 0 || Ref.Pixels.Num() != Ref.Width * Ref.Height)
		{
			return false;
		}
		if (int64(Ref.Width) * int64(Ref.Height) > 4000000)
		{
			// 正视纸面图不该这么大；真出现就退回单帧，别在这里吃内存
			return false;
		}

		int32 K = FMath::Clamp(RequestedSuperSample, 1, 3);
		const int32 SafeMaxGrid = FMath::Max(100000, MaxGridPixels);
		while (K > 1 && int64(Ref.Width) * K * int64(Ref.Height) * K > int64(SafeMaxGrid))
		{
			--K;
		}

		const int32 GridW = Ref.Width * K;
		const int32 GridH = Ref.Height * K;

		// 逐帧转灰度：墨色先验要在彩色域做，和单帧路径保持同一套判据
		auto BuildFrameGray = [bInkColorPrior, &InkParams](
			const FCalliMrScanFrame& Frame, TArray<float>& OutGrayData) -> bool
		{
			if (Frame.Width <= 0 || Frame.Height <= 0
				|| Frame.Pixels.Num() != Frame.Width * Frame.Height)
			{
				return false;
			}

			if (bInkColorPrior)
			{
				FCalliColorImage Color;
				Color.Width = Frame.Width;
				Color.Height = Frame.Height;
				Color.Data = Frame.Pixels;
				CalliScanPreprocess::SuppressNonInkColors(Color, InkParams, nullptr);
				ConvertColorToGray(Color.Data, OutGrayData);
			}
			else
			{
				ConvertColorToGray(Frame.Pixels, OutGrayData);
			}
			return OutGrayData.Num() == Frame.Width * Frame.Height;
		};

		TArray<float> RefGray;
		if (!BuildFrameGray(Ref, RefGray))
		{
			return false;
		}
		const FCalliMrFrameMap RefMap = BuildMrFrameMap(Ref, Ref, K);

		// 粗网格步长：最长边压到 <=192 采样点
		const int32 Stride = FMath::Max(1,
			FMath::DivideAndRoundUp(FMath::Max(GridW, GridH), 192));
		const FCalliMrCoarseMap RefCoarse =
			BuildMrCoarseInkMap(RefGray, Ref.Width, Ref.Height, RefMap, GridW, GridH, Stride);

		// 搜索半径：输入像素 → 网格像素 → 粗网格步
		const int32 CoarseShift = FMath::CeilToInt(
			float(FMath::Max(0, SearchPixels) * K) / float(Stride));

		TArray<float> Sum;
		Sum.Init(0.f, GridW * GridH);
		TArray<float> WeightSum;
		WeightSum.Init(0.f, GridW * GridH);

		auto AccumulateFrame = [&Sum, &WeightSum, GridW, GridH](
			const TArray<float>& Gray, int32 W, int32 H, const FCalliMrFrameMap& Map,
			int32 ShiftGridX, int32 ShiftGridY)
		{
			for (int32 Gy = 0; Gy < GridH; ++Gy)
			{
				for (int32 Gx = 0; Gx < GridW; ++Gx)
				{
					const float Px = Map.A0
						+ Map.A1 * float(Gx + ShiftGridX) + Map.A2 * float(Gy + ShiftGridY);
					const float Py = Map.B0
						+ Map.B1 * float(Gx + ShiftGridX) + Map.B2 * float(Gy + ShiftGridY);

					float V = 0.f;
					if (SampleGrayBilinear(Gray, W, H, Px, Py, V))
					{
						const int32 Idx = Gy * GridW + Gx;
						Sum[Idx] += V;
						WeightSum[Idx] += 1.f;
					}
				}
			}
		};

		// 参考帧永远参与（它是本次传入的图，必须完整保留）
		AccumulateFrame(RefGray, Ref.Width, Ref.Height, RefMap, 0, 0);
		OutStats.UsedFrames = 1;

		double NccSum = 0.0;
		int32 NccCount = 0;

		for (int32 Index = 0; Index < Frames.Num() - 1; ++Index)
		{
			const FCalliMrScanFrame& Frame = Frames[Index];

			TArray<float> FrameGray;
			if (!BuildFrameGray(Frame, FrameGray))
			{
				++OutStats.RejectedFrames;
				continue;
			}

			const FCalliMrFrameMap Map = BuildMrFrameMap(Ref, Frame, K);
			const FCalliMrCoarseMap Coarse =
				BuildMrCoarseInkMap(FrameGray, Frame.Width, Frame.Height, Map, GridW, GridH, Stride);

			float BestNCC = -1.f;
			int32 BestShiftX = 0;
			int32 BestShiftY = 0;
			for (int32 ShiftY = -CoarseShift; ShiftY <= CoarseShift; ++ShiftY)
			{
				for (int32 ShiftX = -CoarseShift; ShiftX <= CoarseShift; ++ShiftX)
				{
					const float NCC = ScoreMrInkNCC(RefCoarse, Coarse, ShiftX, ShiftY);
					if (NCC > BestNCC)
					{
						BestNCC = NCC;
						BestShiftX = ShiftX;
						BestShiftY = ShiftY;
					}
				}
			}

			if (BestNCC < MinNCC)
			{
				++OutStats.RejectedFrames;
				continue;
			}

			AccumulateFrame(FrameGray, Frame.Width, Frame.Height, Map,
				BestShiftX * Stride, BestShiftY * Stride);
			++OutStats.UsedFrames;
			NccSum += BestNCC;
			++NccCount;
		}

		// 只有参考帧自己可用 = 融合没有意义，交回单帧路径（避免白白多一层模糊）
		if (OutStats.UsedFrames < 2)
		{
			return false;
		}

		OutGray.Width = Ref.Width;
		OutGray.Height = Ref.Height;
		OutGray.Data.SetNumUninitialized(Ref.Width * Ref.Height);

		for (int32 Y = 0; Y < Ref.Height; ++Y)
		{
			for (int32 X = 0; X < Ref.Width; ++X)
			{
				double ValueSum = 0.0;
				double WeightedCount = 0.0;
				for (int32 Ky = 0; Ky < K; ++Ky)
				{
					const int32 Gy = Y * K + Ky;
					for (int32 Kx = 0; Kx < K; ++Kx)
					{
						const int32 Idx = Gy * GridW + (X * K + Kx);
						ValueSum += double(Sum[Idx]);
						WeightedCount += double(WeightSum[Idx]);
					}
				}
				OutGray.Data[Y * Ref.Width + X] = WeightedCount > 0.0
					? float(ValueSum / WeightedCount)
					: 0.f;
			}
		}

		OutStats.MeanNCC = NccCount > 0 ? float(NccSum / double(NccCount)) : 0.f;
		OutStats.GridWidth = GridW;
		OutStats.GridHeight = GridH;
		OutStats.SuperSample = K;
		OutStats.Seconds = FPlatformTime::Seconds() - T0;

		OutDiagnostic = FString::Printf(
			TEXT("多帧融合：用 %d 帧 / 拒 %d，NCC %.2f，网格 %d×（%d×%d），%.0f ms"),
			OutStats.UsedFrames, OutStats.RejectedFrames, OutStats.MeanNCC,
			OutStats.SuperSample, OutStats.GridWidth, OutStats.GridHeight,
			OutStats.Seconds * 1000.0);
		return true;
	}
}

// ======================================================================
// 指针组件：只负责「在编辑器里也能逐帧跑交互」
// ======================================================================

UCalliScanPointerComponent::UCalliScanPointerComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// AActor 在编辑器视口里不 Tick，但 UActorComponent 有 bTickInEditor，
	// 所以把「每帧取鼠标射线」放在组件里，编辑器与运行时走同一条路径。
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	bTickInEditor = true;
}

void UCalliScanPointerComponent::TickComponent(float DeltaTime, ELevelTick TickType,
	FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	if (ACalliScanActor* ScanActor = Cast<ACalliScanActor>(GetOwner()))
	{
		ScanActor->PollPointerFromViewport();
	}
}

// ======================================================================
// 构造 / 生命周期
// ======================================================================

ACalliScanActor::ACalliScanActor()
{
	// 调框交互由 UCalliScanPointerComponent 驱动；Actor Tick 只用来做「3D 字落纸」的吸附。
	// 抓取位姿由 Grab 组件在 PrePhysics 更新，吸附要覆盖它，所以放在 PostPhysics。
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	PrimaryActorTick.TickGroup = TG_PostPhysics;

	USceneComponent* RootComp = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComp->SetMobility(EComponentMobility::Movable);
	SetRootComponent(RootComp);

	CreateDefaultSubobject<UCalliScanPointerComponent>(TEXT("ScanPointer"));

	// 3D 字块材质：和书法纸 Actor 用同一个水墨材质
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> CalliInkMat(
		TEXT("/Game/Calli3D/Materials/M_CalliInk.M_CalliInk"));
	if (CalliInkMat.Succeeded())
	{
		GlyphMaterial = CalliInkMat.Object;
	}

	// 贴源图的字块材质：和插件 ACalliCalligraphyActor 用的是同一个（BaseColor = 源图 RGB）
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> CalliGlyphInkMat(
		TEXT("/Game/Calli3D/Materials/M_CalliGlyphInk.M_CalliGlyphInk"));
	if (CalliGlyphInkMat.Succeeded())
	{
		GlyphSourceMaterial = CalliGlyphInkMat.Object;
	}

	// 选框材质：引擎自带的无光照半透明材质（参数名 Color / Opacity）
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> BoxMat(
		TEXT("/Engine/EngineDebugMaterials/M_SimpleUnlitTranslucent.M_SimpleUnlitTranslucent"));
	if (BoxMat.Succeeded())
	{
		CandidateBoxMaterial = BoxMat.Object;
	}

	// 原图平面材质：和书法纸 Actor 用同一个（参数 ImageTex）
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> ImagePlaneMat(
		TEXT("/Game/Calli3D/Materials/M_CalliImagePlane.M_CalliImagePlane"));
	if (ImagePlaneMat.Succeeded())
	{
		ImagePlaneMaterial = ImagePlaneMat.Object;
	}
}

void ACalliScanActor::BeginPlay()
{
	Super::BeginPlay();

	if (bScanOnBeginPlay)
	{
		Scan();
	}
}

void ACalliScanActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	UpdateGlyphPlacement();
}

void ACalliScanActor::UpdateGlyphPlacement()
{
	// 总开关关着（默认）：不做任何「靠近虚拟纸就吸附」的处理。
	// 这段逻辑只属于「菜单新建虚拟仿古纸张后放置字迹」的流程，
	// 不能让手拿着字迹路过桌上一张纸就被整块吸走（真机 1:16 字迹突然飞走就是这么来的）。
	if (!bEnableGlyphPaperPlacement)
	{
		// 顺带把可能残留的高亮复位，避免边框一直亮着
		for (const TWeakObjectPtr<ACalliMountActor>& Previous : PlacementHighlightedPapers)
		{
			if (ACalliMountActor* Paper = Previous.Get())
			{
				Paper->SetHighlighted(false);
			}
		}
		PlacementHighlightedPapers.Reset();
		GlyphSnapTargets.Reset();
		return;
	}

	// 先收集：落纸时会销毁字块并改写 GlyphGrabSets，遍历中不能直接动它
	TArray<UCalliGlyphComponent*> GrabbedGlyphs;
	GrabbedGlyphs.Reserve(GlyphGrabSets.Num());
	for (const TPair<TWeakObjectPtr<UCalliGlyphComponent>, FCalliGlyphGrabSet>& Pair : GlyphGrabSets)
	{
		if (UCalliGlyphComponent* Glyph = Pair.Key.Get())
		{
			GrabbedGlyphs.Add(Glyph);
		}
	}

	// 本帧仍被吸附的纸（用来点亮/复位边框高亮）
	TSet<TWeakObjectPtr<ACalliMountActor>> PapersInUse;

	for (UCalliGlyphComponent* Glyph : GrabbedGlyphs)
	{
		if (!IsValid(Glyph))
		{
			continue;
		}

		if (IsGlyphBeingGrabbed(Glyph))
		{
			FTransform Snapped;
			ACalliMountActor* Paper = FindPlacementPaper(Glyph, Snapped);
			if (IsValid(Paper))
			{
				// 吸附：字块贴着纸面，跟着手在纸面里自由移动
				Glyph->SetWorldLocationAndRotation(Snapped.GetLocation(), Snapped.GetRotation());
				GlyphSnapTargets.Add(Glyph, Paper);
				PapersInUse.Add(Paper);
			}
			else
			{
				GlyphSnapTargets.Remove(Glyph);
			}
			continue;
		}

		// 刚松手：上一帧还吸附在纸上 -> 落成 2D 墨迹，原 3D 字块消失（搬移）
		TWeakObjectPtr<ACalliMountActor> Target;
		if (GlyphSnapTargets.RemoveAndCopyValue(Glyph, Target))
		{
			CommitGlyphPlacement(Glyph, Target.Get());
		}
	}

	// 边框高亮：正在被吸附的纸亮起，其余恢复
	for (const TWeakObjectPtr<ACalliMountActor>& Previous : PlacementHighlightedPapers)
	{
		if (ACalliMountActor* Paper = Previous.Get())
		{
			if (!PapersInUse.Contains(Previous))
			{
				Paper->SetHighlighted(false);
			}
		}
	}
	for (const TWeakObjectPtr<ACalliMountActor>& Paper : PapersInUse)
	{
		if (ACalliMountActor* RawPaper = Paper.Get())
		{
			RawPaper->SetHighlighted(true);
		}
	}
	PlacementHighlightedPapers = PapersInUse;
}

ACalliMountActor* ACalliScanActor::FindPlacementPaper(const UCalliGlyphComponent* Glyph,
	FTransform& OutSnapped) const
{
	UWorld* World = GetWorld();
	UCalliMountSubsystem* MountSubsystem = World ? World->GetSubsystem<UCalliMountSubsystem>() : nullptr;
	if (!MountSubsystem || !IsValid(Glyph))
	{
		return nullptr;
	}

	ACalliMountActor* BestPaper = nullptr;
	float BestDistanceSq = TNumericLimits<float>::Max();
	const FVector GlyphLocation = Glyph->GetComponentLocation();

	for (ACalliMountActor* Paper : MountSubsystem->GetPapers())
	{
		if (!IsValid(Paper) || !Paper->CanReceivePlacedGlyph())
		{
			continue;
		}

		FTransform Snapped;
		if (!Paper->TrySnapGlyphToPaper(Glyph->GetComponentTransform(), GlyphPaperSnapDistanceCm, Snapped))
		{
			continue;
		}

		// 同时压着两张纸时取更近的那张
		const float DistanceSq = FVector::DistSquared(GlyphLocation, Paper->GetActorLocation());
		if (DistanceSq < BestDistanceSq)
		{
			BestDistanceSq = DistanceSq;
			BestPaper = Paper;
			OutSnapped = Snapped;
		}
	}

	return BestPaper;
}

void ACalliScanActor::CommitGlyphPlacement(UCalliGlyphComponent* Glyph, ACalliMountActor* Paper)
{
	if (!IsValid(Glyph) || !IsValid(Paper))
	{
		return;
	}

	// 找这个 3D 字对应的候选，取出单字记录（落纸的数据源）
	int32 CandidateIndex = INDEX_NONE;
	for (int32 Index = 0; Index < Candidates.Num(); ++Index)
	{
		if (Candidates[Index].Glyph.Get() == Glyph)
		{
			CandidateIndex = Index;
			break;
		}
	}

	FCalliStickerRecord Ink;
	if (CandidateIndex == INDEX_NONE || !MakeStickerRecord(CandidateIndex, Ink))
	{
		// 跨轮保留的字块没有候选记录，还原不了墨迹：不落纸，字块留在原处
		UE_LOG(LogCalliScan, Warning, TEXT("3D 字落纸失败：找不到对应的候选墨迹记录"));
		return;
	}

	const FTransform GlyphWorld = Glyph->GetComponentTransform();
	const float NaturalPixelToCm = FMath::Max(0.001f, Ink.PixelToCm);
	// 相对生成时的原始大小：双手放大/缩小后的倍率，落纸后纸面字迹也用同一倍率
	const float NaturalScale = GlyphWorld.GetScale3D().X / NaturalPixelToCm;

	if (Paper->PlaceGlyphFromWorld(Ink, GlyphWorld, NaturalScale) == INDEX_NONE)
	{
		return;
	}

	// 搬移：原处的 3D 字块消失
	RemoveGlyphComponent(Glyph);
}

void ACalliScanActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// 落纸吸附点亮的纸边框复位，避免纸还留着高亮
	for (const TWeakObjectPtr<ACalliMountActor>& Paper : PlacementHighlightedPapers)
	{
		if (ACalliMountActor* RawPaper = Paper.Get())
		{
			RawPaper->SetHighlighted(false);
		}
	}
	PlacementHighlightedPapers.Reset();
	GlyphSnapTargets.Reset();

	// 让还在跑的后台任务回来时直接丢弃
	++Generation;
	Super::EndPlay(EndPlayReason);
}

#if WITH_EDITOR
void ACalliScanActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	// 改纸张宽度/颜色/显隐，选框要立刻跟着变；已经生成的字块也要跟着换位置与缩放
	RefreshAllVisuals();
	RebuildImagePlane();

	if (Candidates.Num() == 0 || CachedImageWidth <= 0)
	{
		return;
	}

	const float PxToCm = PixelsToCm();
	for (FCalliScanCandidate& Cand : Candidates)
	{
		UCalliGlyphComponent* Glyph = Cand.Glyph.Get();
		if (!Glyph)
		{
			continue;
		}
		const FVector2D Center = PixelToPaperLocal(FVector2D(Cand.Box.CenterX(), Cand.Box.CenterY()));
		Glyph->SetRelativeLocation(FVector(PaperOffsetCm - GlyphLiftCm, Center.X, Center.Y));
		Glyph->SetRelativeScale3D(FVector(PxToCm));
	}
}
#endif

// ======================================================================
// 扫描
// ======================================================================

void ACalliScanActor::Scan()
{
	const FString FullPath = ResolveImagePath(SourceImagePath);
	if (FullPath.IsEmpty())
	{
		LastDiagnostic = TEXT("图片路径为空或文件不存在");
		bHasResult = true;
		return;
	}

	// 参数拷成局部变量交给后台线程（不碰任何 UObject）
	const int32 InMaxSide = MaxSidePixels;
	const int32 InGeneration = ++Generation;

	const bool bInRemoveLines = bRemoveRulingLines;
	const bool bInShowImage = bShowSourceImage;
	FCalliRulingLineParams InLineParams;
	InLineParams.bRemoveVertical = bRemoveVerticalRulingLines;
	InLineParams.bRemoveHorizontal = bRemoveHorizontalRulingLines;
	InLineParams.MinLengthRatio = RulingLineMinLengthRatio;
	InLineParams.MaxThicknessPixels = RulingLineMaxThicknessPixels;
	InLineParams.MaxTiltDegrees = RulingLineMaxTiltDegrees;

	FCalliExtractParams InExtractParams;
	InExtractParams.MaxGlyphs = MaxGlyphs;
	InExtractParams.bVerticalTextLayout = bVerticalTextLayout;
	InExtractParams.ClusterMergeGapRatio = FMath::Clamp(ClusterMergeGapRatio, 0.f, 0.4f);
	InExtractParams.FragmentMergeGapRatio = FMath::Clamp(FragmentMergeGapRatio, 0.f, 1.f);
	InExtractParams.FragmentMergeMaxSizeRatio = FMath::Clamp(FragmentMergeMaxSizeRatio, 1.f, 2.5f);

	LastDiagnostic = TEXT("扫描中…");

	TSharedPtr<FCalliScanOutput> Out = MakeShared<FCalliScanOutput>();
	Out->Generation = InGeneration;
	TWeakObjectPtr<ACalliScanActor> WeakThis(this);

	UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 开始扫描：%s（去格线：%s）"),
		*FullPath, bInRemoveLines ? TEXT("开") : TEXT("关"));

	AsyncTask(ENamedThreads::AnyBackgroundHiPriTask,
		[Out, WeakThis, FullPath, InMaxSide, bInRemoveLines, bInShowImage, InLineParams, InExtractParams]()
		{
			const double T0 = FPlatformTime::Seconds();

			FCalliGrayImage Gray;
			FCalliColorImage Color;
			FString LoadError;
			if (!FCalliExtractor::LoadGrayImage(FullPath, InMaxSide, Gray, LoadError, &Color))
			{
				Out->Error = FString::Printf(TEXT("读图失败：%s"), *LoadError);
			}
			else
			{
				// 显示用的原始彩色图要在去格线之前留一份（去格线会就地改像素）
				if (bInShowImage && Color.IsValid())
				{
					Out->OriginalColor = Color;
				}

				// 前置：去掉纸上的格线（只改这份内存图像，提取逻辑完全照旧）
				if (bInRemoveLines)
				{
					const float LineRatio = CalliScanPreprocess::RemoveRulingLines(
						Gray, Color, InLineParams, &Out->LineDiagnostic);
					UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] %s（占全图 %.2f%%）"),
						*Out->LineDiagnostic, LineRatio * 100.f);
				}

				FCalliExtractResult Result;
				if (FCalliExtractor::Extract(Gray, InExtractParams, Result))
				{
					// 二值遮罩对「按用户框重建网格」没有用，丢掉省内存（大图能省十几 MB）
					Result.Mask.Empty();
					Out->bSuccess = true;
					Out->Diagnostic = Result.Diagnostic;
					Out->Result = MoveTemp(Result);
				}
				else
				{
					Out->Error = FString::Printf(TEXT("提取失败：%s"), *Result.Diagnostic);
				}
			}

			Out->Seconds = FPlatformTime::Seconds() - T0;

			// 回游戏线程交结果
			AsyncTask(ENamedThreads::GameThread, [Out, WeakThis]()
			{
				if (ACalliScanActor* Actor = WeakThis.Get())
				{
					Actor->ApplyScanResult(Out->Generation, Out->bSuccess, Out->Error, Out->Diagnostic,
						Out->LineDiagnostic, MoveTemp(Out->OriginalColor), MoveTemp(Out->Result));
				}
			});
		});
}

bool ACalliScanActor::ScanFromColorImage(const TArray<FColor>& Pixels, int32 Width, int32 Height)
{
	if (Width <= 0 || Height <= 0 || Pixels.Num() != Width * Height)
	{
		LastDiagnostic = FString::Printf(TEXT("相机帧尺寸非法：%d × %d（像素数 %d）"),
			Width, Height, Pixels.Num());
		bHasResult = true;
		UE_LOG(LogCalliScan, Error, TEXT("[CalliScan] %s"), *LastDiagnostic);
		return false;
	}

	// 参数拷成局部变量交给后台线程（后台线程不碰任何 UObject）
	const int32 InGeneration = ++Generation;
	const bool bInRemoveLines = bRemoveRulingLines;
	const bool bInShowImage = bShowSourceImage;
	FCalliRulingLineParams InLineParams;
	InLineParams.bRemoveVertical = bRemoveVerticalRulingLines;
	InLineParams.bRemoveHorizontal = bRemoveHorizontalRulingLines;
	InLineParams.MinLengthRatio = RulingLineMinLengthRatio;
	InLineParams.MaxThicknessPixels = RulingLineMaxThicknessPixels;
	InLineParams.MaxTiltDegrees = RulingLineMaxTiltDegrees;

	FCalliExtractParams InExtractParams;
	InExtractParams.MaxGlyphs = MaxGlyphs;
	InExtractParams.bVerticalTextLayout = bVerticalTextLayout;
	InExtractParams.ClusterMergeGapRatio = FMath::Clamp(ClusterMergeGapRatio, 0.f, 0.4f);
	InExtractParams.FragmentMergeGapRatio = FMath::Clamp(FragmentMergeGapRatio, 0.f, 1.f);
	InExtractParams.FragmentMergeMaxSizeRatio = FMath::Clamp(FragmentMergeMaxSizeRatio, 1.f, 2.5f);
	if (bUseMrRelief)
	{
		// 相机帧的字只有 1~2cm，两笔之间空隙 2~4px；默认「4×笔画宽」的淡墨外扩
		// 会把空隙整段填满，生成的字块看起来糊成一片。MR 路径可调，默认收紧到 1.6×。
		InExtractParams.DensitySpillRatio = FMath::Clamp(MrDensitySpillRatio, 0.f, 4.f);
		InExtractParams.WeakDensityFloor = FMath::Clamp(MrWeakDensityFloor, 0.f, 0.4f);
	}
	FCalliInkColorParams InInkColorParams;
	InInkColorParams.ChromaTolerance = InkColorChromaTolerance;
	InInkColorParams.Strength = InkColorStrength;
	const bool bInUseInkColorPrior = bUseInkColorPrior;

	LastDiagnostic = TEXT("扫描中…");
	// 结果还没回来：让 IsScanReady() 明确返回 false，调用方才能安全地「等结果再生成」
	bHasResult = false;

	// 调用方的像素缓冲可能马上被复用，先拷一份
	TArray<FColor> PixelsCopy = Pixels;

	// ---- V1.5 多帧融合：游戏线程把缓冲拷一份交给后台 ----
	// 只有 MR 实时路径 + 开关打开 + 缓冲里最新的一帧就是本次要识别的图时才做；
	// 这样「先 Push 再 Scan」的顺序错了（例如单目兜底）就不会拿旧帧乱融合。
	bool bInTryFusion = false;
	TArray<FCalliMrScanFrame> InFusionFrames;
	const int32 InFusionSuperSample = MrFusionSuperSample;
	const int32 InFusionMaxGridPixels = MrFusionMaxGridPixels;
	const float InFusionMinNCC = MrFusionMinNCC;
	const int32 InFusionSearchPixels = MrFusionSearchPixels;
	const bool bInHasCropBox = bHasMrScanCropBox;
	const FCalliGlyphBox InCropBox = MrScanCropBox;
	const bool bInMrPath = bUseMrRelief;
	const bool bInMrRemoveThinLines = bMrRemoveThinLines;
	const float InMrBorderMargin = MrPaperBorderMarginRatio;
	if (bUseMrRelief && bEnableMrMultiFrameFusion && MrScanFrames.Num() >= 2)
	{
		const FCalliMrScanFrame& Newest = MrScanFrames.Last();
		if (Newest.Width == Width && Newest.Height == Height)
		{
			InFusionFrames = MrScanFrames;
			bInTryFusion = true;
		}
	}

	TSharedPtr<FCalliScanOutput> Out = MakeShared<FCalliScanOutput>();
	Out->Generation = InGeneration;
	TWeakObjectPtr<ACalliScanActor> WeakThis(this);

	UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 开始扫描相机帧：%d × %d（去格线：%s，墨色先验：%s，多帧融合：%s）"),
		Width, Height, bInRemoveLines ? TEXT("开") : TEXT("关"),
		bInUseInkColorPrior ? TEXT("开") : TEXT("关"),
		bInTryFusion ? TEXT("开") : TEXT("关"));

	AsyncTask(ENamedThreads::AnyBackgroundHiPriTask,
		[Out, WeakThis, PixelsCopy = MoveTemp(PixelsCopy), Width, Height, bInRemoveLines, bInShowImage,
			InLineParams, InExtractParams, bInUseInkColorPrior, InInkColorParams,
			InFusionFrames = MoveTemp(InFusionFrames), bInTryFusion,
			InFusionSuperSample, InFusionMaxGridPixels, InFusionMinNCC, InFusionSearchPixels,
			bInHasCropBox, InCropBox, bInMrPath, bInMrRemoveThinLines, InMrBorderMargin]() mutable
		{
			const double T0 = FPlatformTime::Seconds();

			FCalliColorImage Color;
			Color.Width = Width;
			Color.Height = Height;
			Color.Data = MoveTemp(PixelsCopy);

			// 显示用的原始彩色画面要在任何颜色/格线处理之前留一份。
			// 注意：不能只在 bShowSourceImage 时才留——3D 字块的原色贴图也从这里取，
			// 否则 CachedColor 为空，字块只能退回单色墨（真机日志会写「原色图无效」）。
			if (Color.IsValid())
			{
				Out->OriginalColor = Color;
			}

			// ---- 灰度图：优先多帧融合（V1.5），否则完全走原来的单帧路径 ----
			FCalliGrayImage Gray;
			bool bFused = false;
			if (bInTryFusion)
			{
				FCalliMrFusionStats FusionStats;
				FString FusionDiagnostic;
				if (FuseMrFrames(InFusionFrames, bInUseInkColorPrior, InInkColorParams,
					InFusionSuperSample, InFusionMaxGridPixels, InFusionMinNCC, InFusionSearchPixels,
					Gray, FusionStats, FusionDiagnostic))
				{
					bFused = true;
					// 融合是在整幅 rect 图上做的，输出前再按单字锁定框裁一次
					if (bInHasCropBox)
					{
						CropMrFusedGray(Gray, InCropBox);
					}
					UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] %s"), *FusionDiagnostic);
				}
			}

			if (!bFused)
			{
				// 墨色先验：只保留黑 / 深灰墨迹，彩色分隔线、彩色标记按纸色屏蔽。
				// 在「彩色图 → 灰度图」之前做，后续密度场里就不会有彩色格线。
				if (bInUseInkColorPrior && Color.IsValid())
				{
					FString InkDiagnostic;
					const float SuppressedRatio = CalliScanPreprocess::SuppressNonInkColors(
						Color, InInkColorParams, &InkDiagnostic);
					UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] %s（占全图 %.2f%%）"),
						*InkDiagnostic, SuppressedRatio * 100.f);
				}

				Gray.Width = Width;
				Gray.Height = Height;
				ConvertColorToGray(Color.Data, Gray.Data);
			}

			// 纸边抑制：只对 MR 实时路径做（纸边阴影/桌面/折痕都贴着边界）
			if (bInMrPath)
			{
				SuppressPaperBorder(Gray, InMrBorderMargin);
			}

			if (bInRemoveLines)
			{
				const float LineRatio = CalliScanPreprocess::RemoveRulingLines(
					Gray, Color, InLineParams, &Out->LineDiagnostic);
				UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] %s（占全图 %.2f%%）"),
					*Out->LineDiagnostic, LineRatio * 100.f);
			}
			else if (bInMrPath && bInMrRemoveThinLines)
			{
				// MR 专属的保守去线：只删「很细（≤3px）+ 很长（≥30% 纸宽/高）+ 倾斜 ≤20°」的线。
				// 真实笔画是 4~6px 厚，距离变换半径 >1.5，不会被判成线；
				// 这样折痕、印刷分割线会被去掉，10cm 长笔画不会。
				FCalliRulingLineParams MrLineParams;
				MrLineParams.bRemoveVertical = true;
				MrLineParams.bRemoveHorizontal = true;
				MrLineParams.MinLengthRatio = 0.30f;
				MrLineParams.MaxThicknessPixels = 3;
				MrLineParams.MaxTiltDegrees = 20.f;
				const float LineRatio = CalliScanPreprocess::RemoveRulingLines(
					Gray, Color, MrLineParams, &Out->LineDiagnostic);
				UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] MR 细线：%s（占全图 %.2f%%）"),
					*Out->LineDiagnostic, LineRatio * 100.f);
			}

			FCalliExtractResult Result;
			if (FCalliExtractor::Extract(Gray, InExtractParams, Result))
			{
				// 二值遮罩对「按框重建网格」没有用，丢掉省内存
				Result.Mask.Empty();
				Out->bSuccess = true;
				Out->Diagnostic = Result.Diagnostic;
				Out->Result = MoveTemp(Result);
			}
			else
			{
				Out->Error = FString::Printf(TEXT("提取失败：%s"), *Result.Diagnostic);
			}

			Out->Seconds = FPlatformTime::Seconds() - T0;
			UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 相机帧扫描耗时 %.0f ms（%d × %d）"),
				Out->Seconds * 1000.0, Width, Height);

			// 回游戏线程交结果
			AsyncTask(ENamedThreads::GameThread, [Out, WeakThis]()
			{
				if (ACalliScanActor* Actor = WeakThis.Get())
				{
					Actor->ApplyScanResult(Out->Generation, Out->bSuccess, Out->Error, Out->Diagnostic,
						Out->LineDiagnostic, MoveTemp(Out->OriginalColor), MoveTemp(Out->Result));
				}
			});
		});

	return true;
}

void ACalliScanActor::PushMrScanFrame(const TArray<FColor>& Pixels, int32 Width, int32 Height,
	float InMmPerPixel, const FTransform& InPaperWorld)
{
	if (!bUseMrRelief || !bEnableMrMultiFrameFusion)
	{
		return;
	}
	if (Width <= 0 || Height <= 0 || Pixels.Num() != Width * Height)
	{
		return;
	}

	const double Now = FPlatformTime::Seconds();

	// 位姿跳变 / 过期：旧帧全部作废，从这一帧重新累积。
	// 只在平面法线或沿法线的平面偏移上判，不用世界原点距离 ——
	// 重采样图的裁切区域每帧都可能变，原点在纸面内的平移是正常的（融合映射会自己吸收）。
	if (MrScanFrames.Num() > 0)
	{
		const FCalliMrScanFrame& Last = MrScanFrames.Last();
		const FVector LastNormal = Last.PaperWorld.GetUnitAxis(EAxis::X).GetSafeNormal();
		const FVector NewNormal = InPaperWorld.GetUnitAxis(EAxis::X).GetSafeNormal();

		float NormalDegrees = 0.f;
		if (!LastNormal.IsNearlyZero() && !NewNormal.IsNearlyZero())
		{
			const float Dot = FMath::Clamp(float(FVector::DotProduct(LastNormal, NewNormal)), -1.f, 1.f);
			NormalDegrees = FMath::RadiansToDegrees(FMath::Acos(Dot));
		}

		// 注意不要用 dot(法线, 世界原点) 判平面偏移：纸心离世界原点 1.3m 以上，
		// 法线抖 3~4° 就会算出 5~8cm 的「偏移」（真机日志里 -14.1 → -18.7 就是这个假跳变）。
		// 这里只比较两个真正稳定的量：纸心距离 + 法线夹角。
		const float CenterDeltaCm = float(FVector::Dist(
			Last.PaperWorld.GetLocation(), InPaperWorld.GetLocation()));

		const float AgeSeconds = float(Now - Last.Timestamp);
		if (AgeSeconds > FMath::Max(0.1f, MrFusionMaxAgeSeconds)
			|| NormalDegrees > 5.f || CenterDeltaCm > 2.0f)
		{
			MrScanFrames.Reset();
		}
	}

	FCalliMrScanFrame Frame;
	Frame.Pixels = Pixels;
	Frame.Width = Width;
	Frame.Height = Height;
	Frame.MmPerPixel = InMmPerPixel;
	Frame.PaperWorld = InPaperWorld;
	Frame.Timestamp = Now;
	MrScanFrames.Add(MoveTemp(Frame));

	const int32 MaxFrames = FMath::Clamp(MrFusionMaxFrames, 1, 16);
	if (MrScanFrames.Num() > MaxFrames)
	{
		MrScanFrames.RemoveAt(0, MrScanFrames.Num() - MaxFrames);
	}
}

void ACalliScanActor::ClearMrScanFrames()
{
	MrScanFrames.Reset();
}

void ACalliScanActor::SetMrScanCropBox(const FCalliGlyphBox& Box)
{
	MrScanCropBox = Box;
	bHasMrScanCropBox = Box.Width() > 0 && Box.Height() > 0;
}

void ACalliScanActor::ClearMrScanCropBox()
{
	MrScanCropBox = FCalliGlyphBox();
	bHasMrScanCropBox = false;
}

void ACalliScanActor::ApplyScanResult(
	int32 InGeneration, bool bSuccess, const FString& Error, const FString& Diagnostic,
	FString LineDiagnostic, FCalliColorImage&& InColor, FCalliExtractResult&& InResult)
{
	if (InGeneration != Generation)
	{
		// 回来晚的旧结果：这次扫描之后又发起过一次，直接丢弃
		return;
	}

	// 先把上一轮的选框、3D 字块和原图平面全部拆掉（失败时也要清干净）
	for (FCalliScanCandidate& Cand : Candidates)
	{
		if (Cand.Visual.IsValid())
		{
			Cand.Visual->DestroyComponent();
		}
		if (Cand.Glyph.IsValid() && !bKeepGeneratedGlyphsOnRescan)
		{
			// 先拆抓取组件，再拆字块：否则抓取组件里会留下指向已销毁组件的悬空引用
			DisableGlyphGrab(Cand.Glyph.Get());
			GeneratedGlyphMIDs.Remove(Cand.Glyph.Get());
			Cand.Glyph->DestroyComponent();
		}
	}

	// 逐字扫描会话（新功能，开关默认关，不影响老路径）：
	// 把上一轮已经 3D 化的字块转到「跨轮保留」列表，让它们留在纸面上
	if (bKeepGeneratedGlyphsOnRescan)
	{
		RetainGeneratedGlyphs();
	}
	Candidates.Reset();
	DestroyImagePlane();
	ActiveCandidateIndex = INDEX_NONE;
	DragMode = ECalliScanDragMode::None;
	DragCandidateIndex = INDEX_NONE;
	DragCorner = -1;
	bPointerWasPressed = false;

	bHasResult = true;

	if (!bSuccess)
	{
		CachedImageWidth = 0;
		CachedImageHeight = 0;
		CachedResult = FCalliExtractResult();
		CachedColor = FCalliColorImage();
		LastDiagnostic = Error;
		UE_LOG(LogCalliScan, Error, TEXT("[CalliScan] 扫描失败：%s"), *Error);
		return;
	}

	CachedResult = MoveTemp(InResult);
	CachedImageWidth = CachedResult.Width;
	CachedImageHeight = CachedResult.Height;

	// 源图留着给原图平面用；和提取结果同尺寸，框/uv 天然对齐
	CachedColor = MoveTemp(InColor);

	// 每个识别框变成一个「可调候选」：用户没动过时就是识别框本身
	Candidates.Reserve(CachedResult.Glyphs.Num());
	for (const FCalliGlyphBox& Box : CachedResult.Glyphs)
	{
		FCalliScanCandidate Cand;
		Cand.Box = Box;
		Cand.DetectedBox = Box;
		Candidates.Add(Cand);
	}

	LastDiagnostic = FString::Printf(TEXT("%s；%s；候选 %d 个"),
		*Diagnostic, *LineDiagnostic, Candidates.Num());

	// 先铺源图（在后面），再建选框（在前面）：有原图作参照，才看得出框准不准
	RebuildImagePlane();

	// 建选框组件并刷新（编辑器视口里不需要 Tick 也能看到）
	RefreshAllVisuals();

	UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 扫描完成：%d × %d，%s"),
		CachedImageWidth, CachedImageHeight, *LastDiagnostic);
	UE_LOG(LogCalliScan, Log,
		TEXT("[CalliScan] 调框方式：鼠标左键在框内按下=整块平移，在四角按下=改大小，松手立刻按当前框生成 3D 字块"));

	for (int32 Index = 0; Index < Candidates.Num(); ++Index)
	{
		const FCalliGlyphBox& Box = Candidates[Index].Box;
		UE_LOG(LogCalliScan, Verbose, TEXT("[CalliScan]   候选 #%d  (%d,%d)-(%d,%d)  %dx%d"),
			Index, Box.X0, Box.Y0, Box.X1, Box.Y1, Box.Width(), Box.Height());
	}
}

void ACalliScanActor::ClearCandidates()
{
	for (FCalliScanCandidate& Cand : Candidates)
	{
		if (Cand.Visual.IsValid())
		{
			Cand.Visual->DestroyComponent();
		}
		if (Cand.Glyph.IsValid())
		{
			// 先拆抓取组件，再拆字块：否则抓取组件里会留下指向已销毁组件的悬空引用
			DisableGlyphGrab(Cand.Glyph.Get());
			GeneratedGlyphMIDs.Remove(Cand.Glyph.Get());
			Cand.Glyph->DestroyComponent();
		}
	}

	// 跨轮保留的字块也一并销毁（新功能；老路径下这个列表是空的，不会有任何影响）
	DestroyRetainedGlyphs();

	Candidates.Reset();
	DestroyImagePlane();

	// 多帧融合缓冲跟着一起清：下一次扫描必须从新帧重新累积
	ClearMrScanFrames();

	CachedResult = FCalliExtractResult();
	CachedColor = FCalliColorImage();
	ActiveCandidateIndex = INDEX_NONE;
	DragMode = ECalliScanDragMode::None;
	DragCandidateIndex = INDEX_NONE;
	DragCorner = -1;
	bPointerWasPressed = false;

	bHasResult = false;
	LastDiagnostic.Reset();
	CachedImageWidth = 0;
	CachedImageHeight = 0;
	++Generation;
}

void ACalliScanActor::GenerateAllCandidates()
{
	for (int32 Index = 0; Index < Candidates.Num(); ++Index)
	{
		GenerateGlyphForCandidate(Index);
	}
}

bool ACalliScanActor::GenerateCandidate(int32 Index)
{
	return GenerateGlyphForCandidate(Index);
}

bool ACalliScanActor::IsCandidateGenerated(int32 Index) const
{
	return Candidates.IsValidIndex(Index) && Candidates[Index].bGenerated;
}

const FCalliGlyphBox& ACalliScanActor::GetCandidateBox(int32 Index) const
{
	static const FCalliGlyphBox EmptyBox;
	return Candidates.IsValidIndex(Index) ? Candidates[Index].Box : EmptyBox;
}

void ACalliScanActor::SetCandidateBox(int32 Index, const FCalliGlyphBox& Box)
{
	if (!Candidates.IsValidIndex(Index))
	{
		return;
	}

	FCalliScanCandidate& Cand = Candidates[Index];
	if (Cand.Box.X0 == Box.X0 && Cand.Box.Y0 == Box.Y0
		&& Cand.Box.X1 == Box.X1 && Cand.Box.Y1 == Box.Y1)
	{
		return;
	}

	// 和用户拖框走同一份状态：旧字块按新框重建，官方「恢复原始框」也能还原
	Cand.Box = Box;
	Cand.bAdjusted = true;
	if (Cand.Glyph.IsValid())
	{
		RemoveGeneratedGlyph(Index);
	}
	UpdateCandidateVisual(Index);
}

UCalliGlyphComponent* ACalliScanActor::GetGeneratedGlyph(int32 Index) const
{
	return Candidates.IsValidIndex(Index) ? Candidates[Index].Glyph.Get() : nullptr;
}

// ======================================================================
// 手势抓取
// ======================================================================

void ACalliScanActor::EnableGlyphGrab(UCalliGlyphComponent* Glyph)
{
	if (!IsValid(Glyph) || Glyph->GetOwner() != this)
	{
		return;
	}
	// 只有运行时世界才有 World 用于注册组件；编辑器里生成的字块不接抓取
	if (!GetWorld() || !GetWorld()->IsGameWorld())
	{
		return;
	}

	// 已经建过就复用（重复调用无副作用）
	if (const FCalliGlyphGrabSet* Existing = GlyphGrabSets.Find(Glyph))
	{
		if (Existing->Collider.IsValid())
		{
			return;
		}
	}
	ClearGlyphGrabSet(Glyph);

	// 1) 代理碰撞盒：字块的子组件，按字块局部包围盒放大。
	//    不用三角网格是因为字迹笔画细，捏合点容易从笔画缝隙漏过去。
	UBoxComponent* GrabBox = NewObject<UBoxComponent>(
		this, *FString::Printf(TEXT("GlyphGrabBox_%s"), *Glyph->GetName()));
	GrabBox->SetupAttachment(Glyph);
	GrabBox->SetMobility(EComponentMobility::Movable);
	GrabBox->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	GrabBox->SetCollisionObjectType(ECC_WorldDynamic);
	GrabBox->SetCollisionResponseToAllChannels(ECR_Overlap);
	GrabBox->SetGenerateOverlapEvents(true);
	GrabBox->SetHiddenInGame(true);
	GrabBox->RegisterComponent();

	const FBoxSphereBounds LocalBounds = Glyph->CalcBounds(FTransform::Identity);
	// 厚度方向（局部 X）每侧额外加厚：细笔画的字块原本很薄，捏合点很容易从侧面漏过去。
	// 平面方向各放大 10%，保证整字边缘也更容易碰到。
	FVector GrabExtent = LocalBounds.BoxExtent;
	GrabExtent.X += FMath::Max(0.0f, GlyphGrabPaddingCm);
	GrabExtent.Y *= FMath::Max(1.0f, GlyphGrabPlaneScale);
	GrabExtent.Z *= FMath::Max(1.0f, GlyphGrabPlaneScale);
	GrabBox->SetBoxExtent(GrabExtent, false);
	GrabBox->SetRelativeLocation(LocalBounds.Origin);

	// 2) 确保 PICO 捏合抓取组件存在，并登记这个字块
	if (!IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber = NewObject<UCalliPicoGrabComponent>(this, TEXT("GlyphPicoGrabber"));
		GlyphPicoGrabber->RegisterComponent();
	}
	GlyphPicoGrabber->RegisterGlyph(Glyph, GrabBox);

	FCalliGlyphGrabSet Set;
	Set.Collider = GrabBox;
	GlyphGrabSets.Add(Glyph, Set);
}

void ACalliScanActor::DisableGlyphGrab(UCalliGlyphComponent* Glyph)
{
	if (!Glyph)
	{
		return;
	}

	// 正被手抓着：先强制松开，否则字块被拆时手的变换还会往已销毁的组件上写
	if (IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber->ForceRelease(Glyph);
	}
	ClearGlyphGrabSet(Glyph);
}

bool ACalliScanActor::IsGlyphBeingGrabbed(const UCalliGlyphComponent* Glyph) const
{
	return IsValid(GlyphPicoGrabber) && GlyphPicoGrabber->IsGrabbed(Glyph);
}

bool ACalliScanActor::GetGlyphGrabHand(const UCalliGlyphComponent* Glyph, EControllerHand& OutHand) const
{
	return IsValid(GlyphPicoGrabber) && GlyphPicoGrabber->GetGrabbingHand(Glyph, OutHand);
}

void ACalliScanActor::SetGlyphRotationLock(const UCalliGlyphComponent* Glyph, bool bLocked)
{
	if (IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber->SetRotationLock(Glyph, bLocked);
	}
}

UMaterialInstanceDynamic* ACalliScanActor::GetGlyphMaterialInstance(UCalliGlyphComponent* Glyph) const
{
	if (!IsValid(Glyph))
	{
		return nullptr;
	}

	if (const TWeakObjectPtr<UMaterialInstanceDynamic>* Found = GeneratedGlyphMIDs.Find(Glyph))
	{
		if (Found->IsValid())
		{
			return Found->Get();
		}
	}

	// 兜底：生成时没记录（老数据 / 外部重建）就看槽位 0 是不是 MID
	return Cast<UMaterialInstanceDynamic>(Glyph->GetMaterial(0));
}

UBoxComponent* ACalliScanActor::GetGlyphHitCollider(UCalliGlyphComponent* Glyph) const
{
	if (!IsValid(Glyph))
	{
		return nullptr;
	}
	const FCalliGlyphGrabSet* Found = GlyphGrabSets.Find(Glyph);
	return Found ? Found->Collider.Get() : nullptr;
}

bool ACalliScanActor::GetGlyphCompareData(const UCalliGlyphComponent* Glyph, FCalliGlyphCompareData& OutData) const
{
	if (!Glyph)
	{
		return false;
	}
	const FCalliGlyphCompareData* Found = GlyphCompareData.Find(const_cast<UCalliGlyphComponent*>(Glyph));
	if (!Found || !Found->bValid)
	{
		return false;
	}
	OutData = *Found;
	return true;
}

float ACalliScanActor::GetGlyphSimilarity(UCalliGlyphComponent* GlyphA, UCalliGlyphComponent* GlyphB) const
{
	// 签名生成后就不再变，同一对字迹只算一次（旋转搜索比较贵）
	if (SimilarityCacheValue > -1.5f
		&& SimilarityCacheA.Get() == GlyphA
		&& SimilarityCacheB.Get() == GlyphB)
	{
		return SimilarityCacheValue;
	}

	const FCalliGlyphCompareData* A = GlyphCompareData.Find(GlyphA);
	const FCalliGlyphCompareData* B = GlyphCompareData.Find(GlyphB);
	if (!A || !B || !A->bValid || !B->bValid)
	{
		return -1.0f;
	}

	float BestAngle = 0.0f;
	const float Value = ComputeGlyphSignatureSimilarity(A->Signature, B->Signature, &BestAngle);
	SimilarityCacheA = GlyphA;
	SimilarityCacheB = GlyphB;
	SimilarityCacheValue = Value;

	UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 字迹相似度 %d%%（最佳旋转 %.0f°）"),
		FMath::RoundToInt(Value * 100.0f), BestAngle);
	return Value;
}

bool ACalliScanActor::DetachGlyphGrab(UCalliGlyphComponent* Glyph)
{
	if (!IsValid(Glyph) || !GlyphGrabSets.Contains(Glyph))
	{
		return false;
	}
	DisableGlyphGrab(Glyph);
	UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 已摘掉 3D 字块的抓取组件"));
	return true;
}

bool ACalliScanActor::RemoveGlyphComponent(UCalliGlyphComponent* Glyph)
{
	if (!IsValid(Glyph))
	{
		return false;
	}

	for (int32 Index = 0; Index < Candidates.Num(); ++Index)
	{
		if (Candidates[Index].Glyph.Get() == Glyph)
		{
			RemoveGeneratedGlyph(Index);
			UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 已销毁候选 #%d 的 3D 字块"), Index);
			return true;
		}
	}

	for (int32 Index = 0; Index < RetainedGlyphs.Num(); ++Index)
	{
		if (RetainedGlyphs[Index].Get() == Glyph)
		{
			RetainedGlyphs.RemoveAtSwap(Index);
			GeneratedGlyphMIDs.Remove(Glyph);
			GlyphCompareData.Remove(Glyph);
			DisableGlyphGrab(Glyph);
			Glyph->DestroyComponent();
			UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 已销毁跨轮保留的 3D 字块"));
			return true;
		}
	}

	return false;
}

void ACalliScanActor::ClearGlyphGrabSet(UCalliGlyphComponent* Glyph)
{
	FCalliGlyphGrabSet Set;
	if (!GlyphGrabSets.RemoveAndCopyValue(Glyph, Set))
	{
		return;
	}
	if (IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber->UnregisterGlyph(Glyph);
	}
	if (Set.Collider.IsValid())
	{
		Set.Collider->DestroyComponent();
	}
}

void ACalliScanActor::ClearAllGlyphGrabSets()
{
	if (IsValid(GlyphPicoGrabber))
	{
		GlyphPicoGrabber->ForceReleaseAll();
	}

	for (TPair<TWeakObjectPtr<UCalliGlyphComponent>, FCalliGlyphGrabSet>& Pair : GlyphGrabSets)
	{
		if (IsValid(GlyphPicoGrabber) && Pair.Key.IsValid())
		{
			GlyphPicoGrabber->UnregisterGlyph(Pair.Key.Get());
		}
		if (Pair.Value.Collider.IsValid())
		{
			Pair.Value.Collider->DestroyComponent();
		}
	}
	GlyphGrabSets.Reset();
}

void ACalliScanActor::DestroyAllGeneratedGlyphs()
{
	// 抓取组件都挂在字块上 / 指向字块，字块拆掉前必须先清掉
	ClearAllGlyphGrabSets();

	for (FCalliScanCandidate& Cand : Candidates)
	{
		if (Cand.Glyph.IsValid())
		{
			GeneratedGlyphMIDs.Remove(Cand.Glyph.Get());
			GlyphCompareData.Remove(Cand.Glyph.Get());
			Cand.Glyph->DestroyComponent();
		}
		Cand.Glyph.Reset();
		Cand.bGenerated = false;
	}

	DestroyRetainedGlyphs();
}

void ACalliScanActor::ResetCandidateBoxes()
{
	for (int32 Index = 0; Index < Candidates.Num(); ++Index)
	{
		FCalliScanCandidate& Cand = Candidates[Index];
		RemoveGeneratedGlyph(Index);
		Cand.Box = Cand.DetectedBox;
		Cand.bAdjusted = false;
		Cand.bGenerated = false;
	}
	ActiveCandidateIndex = INDEX_NONE;
	RefreshAllVisuals();
}

// ======================================================================
// 坐标换算
// ======================================================================

float ACalliScanActor::PixelsToCm() const
{
	// 有真实毫米/像素时优先用它：识别区域往往只是纸的一块，
	// 用「整幅图宽铺满 PaperWidthCm」会把位置和尺寸一起算错。
	if (SourceMmPerPixel > KINDA_SMALL_NUMBER)
	{
		return SourceMmPerPixel * 0.1f;
	}
	return (CachedImageWidth > 0) ? (PaperWidthCm / float(CachedImageWidth)) : 0.f;
}

FVector2D ACalliScanActor::PixelToPaperLocal(const FVector2D& Pixel) const
{
	const float PxToCm = PixelsToCm();
	const float HalfW = 0.5f * float(CachedImageWidth) * PxToCm;
	const float HalfH = 0.5f * float(CachedImageHeight) * PxToCm;

	// 局部空间：Y = 右，Z = 上；图像 y 向下，所以要反过来
	return FVector2D(Pixel.X * PxToCm - HalfW, HalfH - Pixel.Y * PxToCm);
}

bool ACalliScanActor::RayToPaperPixel(const FVector& WorldOrigin, const FVector& WorldDirection, FVector2D& OutPixel) const
{
	if (CachedImageWidth <= 0 || CachedImageHeight <= 0)
	{
		return false;
	}

	const FVector Dir = WorldDirection.GetSafeNormal();
	if (Dir.IsNearlyZero())
	{
		return false;
	}

	// 把射线变到 Actor 局部空间：纸面就是局部 X = PaperOffsetCm 的那个平面
	const FTransform Xf = GetActorTransform();
	const FVector O = Xf.InverseTransformPosition(WorldOrigin);
	const FVector D = Xf.InverseTransformVector(Dir);

	if (FMath::Abs(D.X) < KINDA_SMALL_NUMBER)
	{
		// 射线与纸面平行
		return false;
	}

	const float T = float((PaperOffsetCm - O.X) / D.X);
	if (T <= 0.f)
	{
		// 纸面在射线起点背后
		return false;
	}

	const float PxToCm = PixelsToCm();
	const float HalfW = 0.5f * float(CachedImageWidth) * PxToCm;
	const float HalfH = 0.5f * float(CachedImageHeight) * PxToCm;

	const float LocalY = float(O.Y + D.Y * T);
	const float LocalZ = float(O.Z + D.Z * T);

	OutPixel.X = (LocalY + HalfW) / PxToCm;
	OutPixel.Y = (HalfH - LocalZ) / PxToCm;
	return true;
}

FVector ACalliScanActor::GetCandidateWorldLocation(int32 Index) const
{
	if (!Candidates.IsValidIndex(Index))
	{
		return GetActorLocation();
	}

	const FCalliGlyphBox& Box = Candidates[Index].Box;
	const FVector2D Center = PixelToPaperLocal(FVector2D(Box.CenterX(), Box.CenterY()));
	const FVector Local(PaperOffsetCm, Center.X, Center.Y);
	return GetActorTransform().TransformPosition(Local);
}

// ======================================================================
// 指针交互
// ======================================================================

void ACalliScanActor::UpdatePointerRay(FVector RayOrigin, FVector RayDirection, bool bPrimaryPressed)
{
	if (!bEnableCandidateInteraction)
	{
		return;
	}
	HandlePointerRay(RayOrigin, RayDirection, bPrimaryPressed);
}

void ACalliScanActor::PollPointerFromViewport()
{
	if (!bEnableCandidateInteraction || !bAutoPointerFromViewport)
	{
		return;
	}

	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	// ---------------- 运行时（PIE / PICO）：直接用 PlayerController 的鼠标射线
	if (World->IsGameWorld())
	{
		APlayerController* PC = World->GetFirstPlayerController();
		if (!PC)
		{
			return;
		}

		FVector Origin = FVector::ZeroVector;
		FVector Direction = FVector::ForwardVector;
		if (!PC->DeprojectMousePositionToWorld(Origin, Direction))
		{
			if (!bWarnedNoMousePointer)
			{
				bWarnedNoMousePointer = true;
				UE_LOG(LogCalliScan, Warning,
					TEXT("[CalliScan] 运行时取不到鼠标位置：请在视口里显示鼠标指针（Show Mouse Cursor），"
						 "或关掉 bAutoPointerFromViewport 改调 UpdatePointerRay 传手柄射线"));
			}
			return;
		}

		HandlePointerRay(Origin, Direction, PC->IsInputKeyDown(EKeys::LeftMouseButton));
		return;
	}

#if WITH_EDITOR
	// ---------------- 编辑器视口：从当前正在操作的关卡视口取鼠标射线
	FEditorViewportClient* VC = GCurrentLevelEditingViewportClient;
	if (!GEditor || !VC || !VC->GetScene())
	{
		return;
	}

	FIntPoint ViewportOrigin(0, 0);
	FIntPoint ViewportSize(0, 0);
	VC->GetViewportDimensions(ViewportOrigin, ViewportSize);

	const FVector2D CursorPos = FSlateApplication::Get().GetCursorPos();
	const bool bInside =
		ViewportSize.X > 0 && ViewportSize.Y > 0 &&
		CursorPos.X >= float(ViewportOrigin.X) && CursorPos.Y >= float(ViewportOrigin.Y) &&
		CursorPos.X < float(ViewportOrigin.X + ViewportSize.X) &&
		CursorPos.Y < float(ViewportOrigin.Y + ViewportSize.Y);

	if (!bInside)
	{
		// 鼠标已经离开视口：当作松开，别让框一直被拖着
		if (bPointerWasPressed)
		{
			EndDragIfAny();
		}
		return;
	}

	const bool bPressed =
		FSlateApplication::Get().GetPressedMouseButtons().Contains(EKeys::LeftMouseButton);
	if (!bPressed && !bPointerWasPressed)
	{
		// 没按下也没拖：连射线都不用算
		return;
	}

	const FViewportCursorLocation Cursor = VC->GetCursorWorldLocationFromMousePos();
	HandlePointerRay(Cursor.GetOrigin(), Cursor.GetDirection(), bPressed);
#endif
}

void ACalliScanActor::HandlePointerRay(const FVector& WorldOrigin, const FVector& WorldDirection, bool bPrimaryPressed)
{
	FVector2D Pixel = FVector2D::ZeroVector;
	if (!RayToPaperPixel(WorldOrigin, WorldDirection, Pixel))
	{
		// 射线没打到纸面：只处理「松开」
		if (bPointerWasPressed && !bPrimaryPressed)
		{
			EndDragIfAny();
		}
		return;
	}

	HandlePointerPixel(Pixel, bPrimaryPressed);
}

void ACalliScanActor::HandlePointerPixel(const FVector2D& Pixel, bool bPrimaryPressed)
{
	if (Candidates.Num() == 0 || CachedImageWidth <= 0)
	{
		bPointerWasPressed = bPrimaryPressed;
		return;
	}

	if (bPrimaryPressed && !bPointerWasPressed)
	{
		// ---------------- 刚按下：做一次拾取
		ECalliScanDragMode Mode = ECalliScanDragMode::None;
		int32 Corner = -1;
		const int32 Hit = FindCandidateAtPixel(Pixel, Mode, Corner);

		if (Hit != INDEX_NONE)
		{
			SelectCandidate(Hit);
			DragCandidateIndex = Hit;
			DragMode = Mode;
			DragCorner = Corner;
			DragStartPixel = Pixel;
			DragStartBox = Candidates[Hit].Box;

			// 开始调框：先把这一块已有的 3D 字块拆掉，让用户看清原始墨迹（松手会按新框重建）
			RemoveGeneratedGlyph(Hit);
			Candidates[Hit].bGenerated = false;
			UpdateCandidateVisual(Hit);
		}
		else
		{
			// 点空白 = 取消选中
			SelectCandidate(INDEX_NONE);
		}
	}
	else if (bPrimaryPressed && bPointerWasPressed && DragCandidateIndex != INDEX_NONE)
	{
		ApplyBoxDrag(Pixel);
	}
	else if (!bPrimaryPressed && bPointerWasPressed)
	{
		// ---------------- 松手：立即按当前框生成这一块 3D 字块
		EndDragIfAny();
	}

	bPointerWasPressed = bPrimaryPressed;
}

void ACalliScanActor::EndDragIfAny()
{
	// 注意：即使「只是点了一下没拖动」也生成 —— 等于「单击确认这个框」
	if (DragCandidateIndex != INDEX_NONE)
	{
		const int32 Finished = DragCandidateIndex;
		DragCandidateIndex = INDEX_NONE;
		DragMode = ECalliScanDragMode::None;
		DragCorner = -1;
		GenerateGlyphForCandidate(Finished);
		UpdateCandidateVisual(Finished);
	}
	bPointerWasPressed = false;
}

int32 ACalliScanActor::FindCandidateAtPixel(const FVector2D& Pixel, ECalliScanDragMode& OutMode, int32& OutCorner) const
{
	const float PxToCm = PixelsToCm();
	if (PxToCm <= 0.f)
	{
		return INDEX_NONE;
	}

	const float PickRadiusPx = HandlePickRadiusCm / PxToCm;

	// ① 已选中的候选优先：先判四角把手（把手的抓取范围比整框优先，否则永远拖不到角）
	if (Candidates.IsValidIndex(ActiveCandidateIndex))
	{
		const FCalliGlyphBox& Box = Candidates[ActiveCandidateIndex].Box;
		const FVector2D Corners[4] = {
			FVector2D(Box.X0, Box.Y0),   // 0 左上
			FVector2D(Box.X1, Box.Y0),   // 1 右上
			FVector2D(Box.X1, Box.Y1),   // 2 右下
			FVector2D(Box.X0, Box.Y1)    // 3 左下
		};
		for (int32 Corner = 0; Corner < 4; ++Corner)
		{
			if (FVector2D::Distance(Pixel, Corners[Corner]) <= PickRadiusPx)
			{
				OutMode = ECalliScanDragMode::Corner;
				OutCorner = Corner;
				return ActiveCandidateIndex;
			}
		}

		// ② 选中的框内部 = 整块平移
		if (Pixel.X >= Box.X0 && Pixel.X <= Box.X1 && Pixel.Y >= Box.Y0 && Pixel.Y <= Box.Y1)
		{
			OutMode = ECalliScanDragMode::Move;
			OutCorner = -1;
			return ActiveCandidateIndex;
		}
	}

	// ③ 其它候选：后加的优先（和渲染顺序一致）
	for (int32 Index = Candidates.Num() - 1; Index >= 0; --Index)
	{
		const FCalliGlyphBox& Box = Candidates[Index].Box;
		if (Pixel.X >= Box.X0 && Pixel.X <= Box.X1 && Pixel.Y >= Box.Y0 && Pixel.Y <= Box.Y1)
		{
			OutMode = ECalliScanDragMode::Move;
			OutCorner = -1;
			return Index;
		}
	}

	return INDEX_NONE;
}

void ACalliScanActor::ApplyBoxDrag(const FVector2D& Pixel)
{
	if (!Candidates.IsValidIndex(DragCandidateIndex))
	{
		return;
	}

	FCalliScanCandidate& Cand = Candidates[DragCandidateIndex];
	const float MaxX = float(CachedImageWidth);
	const float MaxY = float(CachedImageHeight);
	const FVector2D Clamped(FMath::Clamp(float(Pixel.X), 0.f, MaxX), FMath::Clamp(float(Pixel.Y), 0.f, MaxY));

	FCalliGlyphBox NewBox = Cand.Box;

	if (DragMode == ECalliScanDragMode::Move)
	{
		// 整块平移：保持大小不变，只挪位置；挪出去的部分夹回图内
		int32 Dx = FMath::RoundToInt(float(Clamped.X - DragStartPixel.X));
		int32 Dy = FMath::RoundToInt(float(Clamped.Y - DragStartPixel.Y));
		Dx = FMath::Clamp(Dx, -DragStartBox.X0, CachedImageWidth - DragStartBox.X1);
		Dy = FMath::Clamp(Dy, -DragStartBox.Y0, CachedImageHeight - DragStartBox.Y1);

		NewBox.X0 = DragStartBox.X0 + Dx;
		NewBox.X1 = DragStartBox.X1 + Dx;
		NewBox.Y0 = DragStartBox.Y0 + Dy;
		NewBox.Y1 = DragStartBox.Y1 + Dy;
	}
	else if (DragMode == ECalliScanDragMode::Corner)
	{
		// 拖角：对角固定不动，被拖的角跟着指针走
		const bool bLeftSide = (DragCorner == 0 || DragCorner == 3);
		const bool bTopSide = (DragCorner == 0 || DragCorner == 1);
		const int32 AnchorX = bLeftSide ? DragStartBox.X1 : DragStartBox.X0;
		const int32 AnchorY = bTopSide ? DragStartBox.Y1 : DragStartBox.Y0;

		const int32 MinSize = FMath::Max(MinCandidateSizePixels, 2);
		int32 NewX = FMath::RoundToInt(float(Clamped.X));
		int32 NewY = FMath::RoundToInt(float(Clamped.Y));
		NewX = bLeftSide ? FMath::Min(NewX, AnchorX - MinSize) : FMath::Max(NewX, AnchorX + MinSize);
		NewY = bTopSide ? FMath::Min(NewY, AnchorY - MinSize) : FMath::Max(NewY, AnchorY + MinSize);

		NewBox.X0 = FMath::Clamp(FMath::Min(NewX, AnchorX), 0, CachedImageWidth);
		NewBox.X1 = FMath::Clamp(FMath::Max(NewX, AnchorX), 0, CachedImageWidth);
		NewBox.Y0 = FMath::Clamp(FMath::Min(NewY, AnchorY), 0, CachedImageHeight);
		NewBox.Y1 = FMath::Clamp(FMath::Max(NewY, AnchorY), 0, CachedImageHeight);

		if (NewBox.Width() < 2 || NewBox.Height() < 2)
		{
			return;
		}
	}
	else
	{
		return;
	}

	if (SameBox(NewBox, Cand.Box))
	{
		return;
	}

	Cand.Box = NewBox;
	Cand.bAdjusted = !SameBox(NewBox, Cand.DetectedBox);
	UpdateCandidateVisual(DragCandidateIndex);
}

void ACalliScanActor::SelectCandidate(int32 Index)
{
	if (Index == ActiveCandidateIndex)
	{
		return;
	}

	const int32 Old = ActiveCandidateIndex;
	ActiveCandidateIndex = Index;

	if (Candidates.IsValidIndex(Old))
	{
		UpdateCandidateVisual(Old);
	}
	if (Candidates.IsValidIndex(Index))
	{
		UpdateCandidateVisual(Index);
	}
}

// ======================================================================
// 选框可视化（半透明填充 + 细边框 + 选中时的四角把手）
// ======================================================================

void ACalliScanActor::RefreshAllVisuals()
{
	for (int32 Index = 0; Index < Candidates.Num(); ++Index)
	{
		UpdateCandidateVisual(Index);
	}
}

void ACalliScanActor::UpdateCandidateVisual(int32 Index)
{
	if (!Candidates.IsValidIndex(Index))
	{
		return;
	}

	FCalliScanCandidate& Cand = Candidates[Index];

	// 第一次用到才建组件（扫描之前一个都不会有）
	if (!Cand.Visual.IsValid())
	{
		UProceduralMeshComponent* Comp = NewObject<UProceduralMeshComponent>(this);
		Comp->SetupAttachment(RootComponent);
		Comp->SetMobility(EComponentMobility::Movable);
		Comp->RegisterComponent();
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Cand.Visual = Comp;
	}

	UProceduralMeshComponent* Comp = Cand.Visual.Get();
	if (!Comp)
	{
		return;
	}

	if (!bShowCandidateBoxes || Cand.Box.Width() <= 0 || Cand.Box.Height() <= 0)
	{
		Comp->ClearAllMeshSections();
		Comp->SetVisibility(false, true);
		return;
	}

	const float PxToCm = PixelsToCm();
	if (PxToCm <= 0.f)
	{
		return;
	}

	// 框的像素范围 -> 纸面局部厘米范围
	const FVector2D TopLeft = PixelToPaperLocal(FVector2D(Cand.Box.X0, Cand.Box.Y0));
	const FVector2D BottomRight = PixelToPaperLocal(FVector2D(Cand.Box.X1, Cand.Box.Y1));
	const float Y0 = float(TopLeft.X);
	const float Y1 = float(BottomRight.X);
	const float Z1 = float(TopLeft.Y);     // 上边
	const float Z0 = float(BottomRight.Y); // 下边

	// 稍微放到纸面「后面」（+X 是背离相机的方向），避免和已生成的浮雕字 z-fighting
	const float XFill = PaperOffsetCm + 0.10f;
	const float XLine = PaperOffsetCm + 0.05f;

	const bool bSelected = (Index == ActiveCandidateIndex);
	const FLinearColor LineColor = Cand.bGenerated
		? GeneratedColor
		: (bSelected ? SelectedColor : CandidateColor);
	const float FillOpacity = bSelected
		? SelectedFillOpacity
		: (Cand.bGenerated ? 0.f : CandidateFillOpacity);

	TArray<FVector> FillVerts;
	TArray<int32> FillTris;
	TArray<FVector2D> FillUVs;
	TArray<FVector> LineVerts;
	TArray<int32> LineTris;
	TArray<FVector2D> LineUVs;

	// 一块朝 -X（相机方向）的四边形；绕序和书法纸 Actor 里的原图平面一致
	auto AddQuad = [](TArray<FVector>& Verts, TArray<int32>& Tris, TArray<FVector2D>& UVs,
		float X, float QY0, float QY1, float QZ0, float QZ1)
	{
		const int32 Base = Verts.Num();
		Verts.Add(FVector(X, QY0, QZ1));
		Verts.Add(FVector(X, QY1, QZ1));
		Verts.Add(FVector(X, QY1, QZ0));
		Verts.Add(FVector(X, QY0, QZ0));
		UVs.Add(FVector2D(0.f, 0.f));
		UVs.Add(FVector2D(1.f, 0.f));
		UVs.Add(FVector2D(1.f, 1.f));
		UVs.Add(FVector2D(0.f, 1.f));
		Tris.Add(Base + 0);
		Tris.Add(Base + 3);
		Tris.Add(Base + 2);
		Tris.Add(Base + 0);
		Tris.Add(Base + 2);
		Tris.Add(Base + 1);
	};

	// ① 半透明填充（已经生成过字块时不再填，避免挡住墨迹）
	if (FillOpacity > 0.001f)
	{
		AddQuad(FillVerts, FillTris, FillUVs, XFill, Y0, Y1, Z0, Z1);
	}

	// ② 细边框：四条边各一个细长四边形（宽度是厘米，所以远近看着一致）
	const float SizeY = Y1 - Y0;
	const float SizeZ = Z1 - Z0;
	const float Border = FMath::Min(BoxBorderWidthCm, 0.45f * FMath::Min(SizeY, SizeZ));
	if (Border > 0.f)
	{
		AddQuad(LineVerts, LineTris, LineUVs, XLine, Y0, Y1, Z1 - Border, Z1); // 上
		AddQuad(LineVerts, LineTris, LineUVs, XLine, Y0, Y1, Z0, Z0 + Border); // 下
		AddQuad(LineVerts, LineTris, LineUVs, XLine, Y0, Y0 + Border, Z0, Z1); // 左
		AddQuad(LineVerts, LineTris, LineUVs, XLine, Y1 - Border, Y1, Z0, Z1); // 右
	}

	// ③ 选中时才画四角把手（没选中时画出来会显得很乱）
	if (bSelected)
	{
		const float HalfHandle = 0.5f * HandleSizeCm;
		// 稍微再往前一点，保证把手压在边框上面
		const float XHandle = PaperOffsetCm + 0.02f;
		const FVector2D Corners[4] = {
			FVector2D(Y0, Z1), FVector2D(Y1, Z1), FVector2D(Y1, Z0), FVector2D(Y0, Z0)
		};
		for (const FVector2D& Corner : Corners)
		{
			AddQuad(LineVerts, LineTris, LineUVs, XHandle,
				Corner.X - HalfHandle, Corner.X + HalfHandle,
				Corner.Y - HalfHandle, Corner.Y + HalfHandle);
		}
	}

	// 法线都朝 -X（相机）；材质是无光照半透明，绕序只需要保证正面朝相机
	TArray<FVector> FillNormals;
	FillNormals.Init(-FVector::ForwardVector, FillVerts.Num());
	TArray<FVector> LineNormals;
	LineNormals.Init(-FVector::ForwardVector, LineVerts.Num());

	TArray<FLinearColor> EmptyColors;
	TArray<FProcMeshTangent> EmptyTangents;

	Comp->ClearAllMeshSections();
	Comp->CreateMeshSection_LinearColor(0, FillVerts, FillTris, FillNormals, FillUVs,
		EmptyColors, EmptyTangents, false);
	Comp->CreateMeshSection_LinearColor(1, LineVerts, LineTris, LineNormals, LineUVs,
		EmptyColors, EmptyTangents, false);

	// 每个候选一份独立的 MID：填充和边框要分别控制颜色/透明度
	if (IsValid(CandidateBoxMaterial))
	{
		UMaterialInstanceDynamic* FillMID = Cast<UMaterialInstanceDynamic>(Comp->GetMaterial(0));
		if (!FillMID)
		{
			FillMID = UMaterialInstanceDynamic::Create(CandidateBoxMaterial, Comp);
		}
		if (FillMID)
		{
			FillMID->SetVectorParameterValue(TEXT("Color"), LineColor);
			FillMID->SetScalarParameterValue(TEXT("Opacity"), FillOpacity);
			Comp->SetMaterial(0, FillMID);
		}

		UMaterialInstanceDynamic* LineMID = Cast<UMaterialInstanceDynamic>(Comp->GetMaterial(1));
		if (!LineMID)
		{
			LineMID = UMaterialInstanceDynamic::Create(CandidateBoxMaterial, Comp);
		}
		if (LineMID)
		{
			LineMID->SetVectorParameterValue(TEXT("Color"), LineColor);
			LineMID->SetScalarParameterValue(TEXT("Opacity"), 1.f);
			Comp->SetMaterial(1, LineMID);
		}
	}
	else
	{
		UE_LOG(LogCalliScan, Warning,
			TEXT("[CalliScan] CandidateBoxMaterial 为空：选框会用默认灰格材质（请指定一个无光照半透明材质）"));
	}

	Comp->SetVisibility(true, true);
}

// ======================================================================
// 原图平面（调框时的参照物）
// ======================================================================

void ACalliScanActor::DestroyImagePlane()
{
	if (ImagePlaneComponent)
	{
		ImagePlaneComponent->DestroyComponent();
		ImagePlaneComponent = nullptr;
	}
	SourceTexture = nullptr;
}

UTexture2D* ACalliScanActor::EnsureSourceTexture()
{
	if (!CachedColor.IsValid())
	{
		return nullptr;
	}

	// 尺寸没变就复用：改纸张宽度、重调框时不该重新上传一张图
	if (SourceTexture
		&& SourceTexture->GetSizeX() == CachedColor.Width
		&& SourceTexture->GetSizeY() == CachedColor.Height)
	{
		return SourceTexture;
	}

	UTexture2D* Tex = UTexture2D::CreateTransient(CachedColor.Width, CachedColor.Height, PF_B8G8R8A8);
	if (!Tex)
	{
		UE_LOG(LogCalliScan, Warning, TEXT("[CalliScan] 源图纹理创建失败（%d × %d）"),
			CachedColor.Width, CachedColor.Height);
		return nullptr;
	}

	Tex->SRGB = true;
	Tex->Filter = TF_Bilinear;
	Tex->AddressX = TA_Clamp;
	Tex->AddressY = TA_Clamp;
	Tex->NeverStream = true;

	if (Tex->GetPlatformData() && Tex->GetPlatformData()->Mips.Num() > 0)
	{
		FTexture2DMipMap& Mip = Tex->GetPlatformData()->Mips[0];
		if (uint8* Dst = static_cast<uint8*>(Mip.BulkData.Lock(LOCK_READ_WRITE)))
		{
			// FColor 的内存布局就是 B,G,R,A，与 PF_B8G8R8A8 一致
			FMemory::Memcpy(Dst, CachedColor.Data.GetData(),
				int64(CachedColor.Width) * int64(CachedColor.Height) * 4);
			Mip.BulkData.Unlock();
		}
	}
	Tex->UpdateResource();
	SourceTexture = Tex;
	return Tex;
}

namespace
{
	/** 256 格直方图的累积中位数（Count 为落进直方图的总数） */
	int32 CalliHistMedian(const int32* Hist, int32 Count)
	{
		const int32 Half = FMath::Max(1, Count / 2);
		int32 Acc = 0;
		for (int32 V = 0; V < 256; ++V)
		{
			Acc += Hist[V];
			if (Acc >= Half)
			{
				return V;
			}
		}
		return 255;
	}
}

bool ACalliScanActor::EstimateMrInkColorFromCapture(const FCalliColorImage& Color, const FCalliGlyphBox& Box,
	float DarkRatio, FLinearColor& OutInk, FLinearColor& OutPaper) const
{
	const int32 W = Color.Width;
	const int32 H = Color.Height;
	if (W <= 0 || H <= 0 || Color.Data.Num() != W * H)
	{
		return false;
	}

	const int32 X0 = FMath::Clamp(Box.X0, 0, W);
	const int32 Y0 = FMath::Clamp(Box.Y0, 0, H);
	const int32 X1 = FMath::Clamp(Box.X1, 0, W);
	const int32 Y1 = FMath::Clamp(Box.Y1, 0, H);
	if (X1 - X0 < 2 || Y1 - Y0 < 2)
	{
		return false;
	}

	// 1) 亮度直方图：同时找「最暗 DarkRatio」和「最亮 20%」两条门限
	int32 LumaHist[256] = { 0 };
	int32 Total = 0;
	for (int32 Y = Y0; Y < Y1; ++Y)
	{
		const FColor* Row = Color.Data.GetData() + Y * W;
		for (int32 X = X0; X < X1; ++X)
		{
			const FColor& C = Row[X];
			const int32 L = (30 * int32(C.R) + 59 * int32(C.G) + 11 * int32(C.B)) / 100;
			++LumaHist[FMath::Clamp(L, 0, 255)];
			++Total;
		}
	}
	if (Total <= 0)
	{
		return false;
	}

	const int32 DarkTarget = FMath::Max(1,
		FMath::RoundToInt(FMath::Clamp(DarkRatio, 0.01f, 0.3f) * float(Total)));
	int32 DarkThreshold = 0;
	{
		int32 Acc = 0;
		for (int32 L = 0; L < 256; ++L)
		{
			Acc += LumaHist[L];
			if (Acc >= DarkTarget)
			{
				DarkThreshold = L;
				break;
			}
		}
	}

	const int32 PaperTarget = FMath::Max(1, FMath::RoundToInt(0.20f * float(Total)));
	int32 PaperThreshold = 0;
	{
		int32 Acc = 0;
		for (int32 L = 255; L >= 0; --L)
		{
			Acc += LumaHist[L];
			if (Acc >= PaperTarget)
			{
				PaperThreshold = L;
				break;
			}
		}
	}

	// 最暗的 5% 都还很亮（>110）说明框里几乎没墨（锁到纸边/阴影），不要用采集色
	if (DarkThreshold > 110)
	{
		return false;
	}

	// 2) 暗像素（墨）与亮像素（纸）各建三通道直方图，取中位；不再排序
	int32 DarkHist[3][256] = {};
	int32 DarkCount = 0;
	int32 PaperHist[3][256] = {};
	int32 PaperCount = 0;
	for (int32 Y = Y0; Y < Y1; ++Y)
	{
		const FColor* Row = Color.Data.GetData() + Y * W;
		for (int32 X = X0; X < X1; ++X)
		{
			const FColor& C = Row[X];
			const int32 L = (30 * int32(C.R) + 59 * int32(C.G) + 11 * int32(C.B)) / 100;

			if (L <= DarkThreshold)
			{
				const int32 MaxC = FMath::Max3(int32(C.R), int32(C.G), int32(C.B));
				const int32 MinC = FMath::Min3(int32(C.R), int32(C.G), int32(C.B));
				// 排掉高彩度像素，避免残留的格线/印章混进来
				if (MaxC - MinC <= 48)
				{
					++DarkHist[0][C.R];
					++DarkHist[1][C.G];
					++DarkHist[2][C.B];
					++DarkCount;
				}
			}
			else if (L >= PaperThreshold)
			{
				++PaperHist[0][C.R];
				++PaperHist[1][C.G];
				++PaperHist[2][C.B];
				++PaperCount;
			}
		}
	}

	if (DarkCount < 8)
	{
		return false;
	}

	const FColor InkSrgb(
		uint8(CalliHistMedian(DarkHist[0], DarkCount)),
		uint8(CalliHistMedian(DarkHist[1], DarkCount)),
		uint8(CalliHistMedian(DarkHist[2], DarkCount)), 255);

	FColor PaperSrgb;
	if (PaperCount >= 8)
	{
		PaperSrgb = FColor(
			uint8(CalliHistMedian(PaperHist[0], PaperCount)),
			uint8(CalliHistMedian(PaperHist[1], PaperCount)),
			uint8(CalliHistMedian(PaperHist[2], PaperCount)), 255);
	}
	else
	{
		// 兜底纸色（约 sRGB 195/188/180）
		PaperSrgb = FColor(195, 188, 180, 255);
	}

	// 合理性检查：只看「墨相对纸」是否更蓝。
	// 相机白平衡会让整幅画面一起偏蓝（纸上和墨上同时偏），那不是脏样本；
	// 只有墨明显比纸更蓝时，才说明框里混进了冷色物体/阴影。
	// （旧判据用绝对值 B > R + 8，本机白平衡下 100% 被拒 → 永远回退纯黑，
	//   逐像素浓淡/淡墨全部失效。）
	const int32 PaperBlueBias = int32(PaperSrgb.B) - int32(PaperSrgb.R);
	const int32 InkBlueBias = int32(InkSrgb.B) - int32(InkSrgb.R);
	if (InkBlueBias > PaperBlueBias + 20)
	{
		UE_LOG(LogCalliScan, Log,
			TEXT("[CalliScan] 墨色样本偏蓝，已丢弃：纸(%d,%d,%d) 墨(%d,%d,%d)"),
			PaperSrgb.R, PaperSrgb.G, PaperSrgb.B, InkSrgb.R, InkSrgb.G, InkSrgb.B);
		return false;
	}

	OutInk = FLinearColor::FromSRGBColor(InkSrgb);
	OutPaper = FLinearColor::FromSRGBColor(PaperSrgb);
	return true;
}

UTexture2D* ACalliScanActor::EnsureMrInkTexture(const TArray<float>& Density, int32 W, int32 H,
	bool bPerPixelColor, const FLinearColor& InkColor, const FLinearColor& PaperColor,
	const FCalliColorImage* ColorSource, const FCalliGlyphBox& Box)
{
	if (W <= 0 || H <= 0 || Density.Num() != W * H)
	{
		return nullptr;
	}

	// 每个字一张新纹理：两个字的框尺寸可能一样，复用对象会让先建好的字块贴图被后一个字覆盖。
	// 纹理由该字块的 MID 引用，字块销毁后自然被 GC。
	MrInkTexture = UTexture2D::CreateTransient(W, H, PF_B8G8R8A8);
	if (!MrInkTexture)
	{
		UE_LOG(LogCalliScan, Warning, TEXT("[CalliScan] MR 墨色纹理创建失败（%d × %d）"), W, H);
		return nullptr;
	}
	MrInkTexture->SRGB = true;
	MrInkTexture->Filter = TF_Bilinear;
	MrInkTexture->AddressX = TA_Clamp;
	MrInkTexture->AddressY = TA_Clamp;
	MrInkTexture->NeverStream = true;

	TArray<FColor> Pixels;
	Pixels.SetNumUninitialized(W * H);
	const float BevelLighten = FMath::Clamp(MrBevelLighten, 1.f, 2.5f);

	// 采集墨色保留色相，但设一个线性亮度上限——透视叠加会把暗色提亮；
	// 超过上限时按比例压回去，只保留色相。
	FLinearColor Ink = InkColor;
	const float MaxInkLinear = 0.010f;
	const float InkLum = Ink.GetLuminance();
	if (InkLum > MaxInkLinear)
	{
		Ink *= MaxInkLinear / InkLum;
	}
	const FColor InkSrgb = Ink.ToFColor(true);
	const FColor PaperSrgb = PaperColor.ToFColor(true);

	// 归一化端点用 sRGB 亮度，避免逐像素做线性转换
	const float InkLevel = 0.30f * InkSrgb.R + 0.59f * InkSrgb.G + 0.11f * InkSrgb.B;
	const float PaperLevel = 0.30f * PaperSrgb.R + 0.59f * PaperSrgb.G + 0.11f * PaperSrgb.B;
	const float LevelSpan = FMath::Max(8.f, PaperLevel - InkLevel);

	const bool bDoPerPixel = bPerPixelColor && ColorSource && ColorSource->IsValid()
		&& ColorSource->Data.Num() == ColorSource->Width * ColorSource->Height;

	UE_LOG(LogCalliScan, Log,
		TEXT("[CalliScan] MR 墨色纹理：%dx%d，%s，纸 sRGB=(%d,%d,%d)，墨 sRGB=(%d,%d,%d)"),
		W, H, bDoPerPixel ? TEXT("逐像素归一化") : TEXT("整字稳健色"),
		PaperSrgb.R, PaperSrgb.G, PaperSrgb.B, InkSrgb.R, InkSrgb.G, InkSrgb.B);

	for (int32 i = 0; i < Pixels.Num(); ++i)
	{
		if (bDoPerPixel)
		{
			// 逐像素：保留采集的浓淡/飞白，用这个字的纸色→墨芯色把对比度拉满。
			// 边缘像素本身混了纸色，归一化后自然变浅，不需要再额外加倒角。
			const int32 SrcX = FMath::Clamp(Box.X0 + (i % W), 0, ColorSource->Width - 1);
			const int32 SrcY = FMath::Clamp(Box.Y0 + (i / W), 0, ColorSource->Height - 1);
			const FColor& C = ColorSource->Data[SrcY * ColorSource->Width + SrcX];
			const float L = 0.30f * C.R + 0.59f * C.G + 0.11f * C.B;
			const float RawT = FMath::Clamp((PaperLevel - L) / LevelSpan, 0.f, 1.f);
			// 软门限：两笔之间被双目融合/重采样模糊的像素 RawT 只有 0.2~0.5，
			// 直接线性插值会变成灰，看起来空隙被填满。这里把 Low 以下压回纸色、
			// High 以上才完全当墨，飞白/枯笔仍在中间平滑过渡。两个端点可在细节面板调。
			const float T = FMath::SmoothStep(
				FMath::Clamp(MrInkGateLow, 0.f, 0.99f),
				FMath::Clamp(MrInkGateHigh, 0.01f, 1.f), RawT);
			Pixels[i] = FColor(
				uint8(FMath::RoundToInt(FMath::Lerp(float(PaperSrgb.R), float(InkSrgb.R), T))),
				uint8(FMath::RoundToInt(FMath::Lerp(float(PaperSrgb.G), float(InkSrgb.G), T))),
				uint8(FMath::RoundToInt(FMath::Lerp(float(PaperSrgb.B), float(InkSrgb.B), T))),
				255);
			continue;
		}

		const float D = FMath::Clamp(Density[i], 0.f, 1.f);

		// 芯最实最暗，越靠外越浅一点点：这是「弱倒角」，不是描边。
		// 反过来做（外缘更暗）会得到空心描边的观感，正是上一版的问题。
		const float Edge = 1.f - FMath::SmoothStep(0.10f, 0.80f, D);
		const float Tone = 1.f + (BevelLighten - 1.f) * Edge;

		// 兜底路径（没采到可靠墨色）也必须保留浓淡：
		// 直接用密度当「墨的浓度」，在纸色和墨色之间做一次软门限插值。
		// 以前这里是无条件 Ink*Tone → 整块纯黑，淡墨/枯笔全部看不出来。
		const float T = FMath::SmoothStep(
			FMath::Clamp(MrInkGateLow, 0.f, 0.99f),
			FMath::Clamp(MrInkGateHigh, 0.01f, 1.f), D);
		const FColor InkTone = (Ink * Tone).ToFColor(true);
		Pixels[i] = FColor(
			uint8(FMath::RoundToInt(FMath::Lerp(float(PaperSrgb.R), float(InkTone.R), T))),
			uint8(FMath::RoundToInt(FMath::Lerp(float(PaperSrgb.G), float(InkTone.G), T))),
			uint8(FMath::RoundToInt(FMath::Lerp(float(PaperSrgb.B), float(InkTone.B), T))),
			255);
	}

	if (MrInkTexture->GetPlatformData() && MrInkTexture->GetPlatformData()->Mips.Num() > 0)
	{
		FTexture2DMipMap& Mip = MrInkTexture->GetPlatformData()->Mips[0];
		if (uint8* Dst = static_cast<uint8*>(Mip.BulkData.Lock(LOCK_READ_WRITE)))
		{
			FMemory::Memcpy(Dst, Pixels.GetData(), int64(W) * int64(H) * 4);
			Mip.BulkData.Unlock();
		}
	}
	MrInkTexture->UpdateResource();
	return MrInkTexture;
}

void ACalliScanActor::RebuildImagePlane()
{
	if (!bShowSourceImage)
	{
		if (ImagePlaneComponent)
		{
			ImagePlaneComponent->SetVisibility(false, true);
		}
		return;
	}

	if (!CachedColor.IsValid() || CachedImageWidth <= 0 || CachedImageHeight <= 0)
	{
		return;
	}

	// 组件惰性创建（扫描之前一个都不存在）
	if (!ImagePlaneComponent)
	{
		UProceduralMeshComponent* Comp = NewObject<UProceduralMeshComponent>(this);
		Comp->SetupAttachment(RootComponent);
		Comp->SetMobility(EComponentMobility::Movable);
		Comp->RegisterComponent();
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		ImagePlaneComponent = Comp;
	}

	UProceduralMeshComponent* Comp = ImagePlaneComponent.Get();
	if (!Comp)
	{
		return;
	}

	// 纹理尺寸没变就复用：改纸张宽度时不该重新上传一张图
	UTexture2D* Tex = EnsureSourceTexture();
	if (!Tex)
	{
		Comp->SetVisibility(false, true);
		return;
	}

	if (!IsValid(ImagePlaneMaterial))
	{
		UE_LOG(LogCalliScan, Warning,
			TEXT("[CalliScan] ImagePlaneMaterial 为空：源图无法显示（请指定带 ImageTex 参数的材质）"));
		Comp->SetVisibility(false, true);
		return;
	}

	// 一份纸面大小的四边形，UV 整幅铺满；像素坐标系和候选框完全一致
	const float PxToCm = PixelsToCm();
	const float HalfW = 0.5f * float(CachedImageWidth) * PxToCm;
	const float HalfH = 0.5f * float(CachedImageHeight) * PxToCm;

	// 放在纸面「背后」（+X 背离相机），比选框填充(+0.10)和 3D 字块都靠后，不会被挡
	const float PlaneX = PaperOffsetCm + ImagePlaneOffsetCm;

	TArray<FVector> Verts;
	Verts.Add(FVector(PlaneX, -HalfW, HalfH));   // 左上
	Verts.Add(FVector(PlaneX, HalfW, HalfH));    // 右上
	Verts.Add(FVector(PlaneX, HalfW, -HalfH));   // 右下
	Verts.Add(FVector(PlaneX, -HalfW, -HalfH));  // 左下

	TArray<int32> Tris;
	Tris.Add(0); Tris.Add(3); Tris.Add(2);
	Tris.Add(0); Tris.Add(2); Tris.Add(1);

	TArray<FVector2D> UVs;
	UVs.Add(FVector2D(0.f, 0.f));
	UVs.Add(FVector2D(1.f, 0.f));
	UVs.Add(FVector2D(1.f, 1.f));
	UVs.Add(FVector2D(0.f, 1.f));

	TArray<FVector> Normals;
	Normals.Init(-FVector::ForwardVector, Verts.Num());

	Comp->ClearAllMeshSections();
	Comp->CreateMeshSection_LinearColor(0, Verts, Tris, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);

	// MID 复用（ClearAllMeshSections 不会清掉已有的 OverrideMaterials）；换材质时才新建
	UMaterialInstanceDynamic* PlaneMID = Cast<UMaterialInstanceDynamic>(Comp->GetMaterial(0));
	if (!PlaneMID || PlaneMID->Parent != ImagePlaneMaterial)
	{
		PlaneMID = UMaterialInstanceDynamic::Create(ImagePlaneMaterial, Comp);
	}
	if (PlaneMID)
	{
		PlaneMID->SetTextureParameterValue(TEXT("ImageTex"), SourceTexture);
		// 这里只是「把整张纸铺出来」，不玩书法纸 Actor 的隐藏文字三段遮罩：
		// 显式把三个隐藏量归零，材质默认值就算被改成 1 也不会导致整块平面透明
		PlaneMID->SetScalarParameterValue(TEXT("HideLeft"), 0.f);
		PlaneMID->SetScalarParameterValue(TEXT("HideMiddle"), 0.f);
		PlaneMID->SetScalarParameterValue(TEXT("HideRight"), 0.f);
		Comp->SetMaterial(0, PlaneMID);
	}

	Comp->SetVisibility(true, true);
}

// ======================================================================
// 3D 字块
// ======================================================================

void ACalliScanActor::SetGlyphLiftCm(float InLiftCm)
{
	GlyphLiftCm = InLiftCm;
	for (FCalliScanCandidate& Cand : Candidates)
	{
		UCalliGlyphComponent* Glyph = Cand.Glyph.Get();
		if (!Glyph)
		{
			continue;
		}
		const FVector Location = Glyph->GetRelativeLocation();
		// 局部 +X 背离观者（纸面法线），朝观者抬就是减小 X
		Glyph->SetRelativeLocation(FVector(PaperOffsetCm - GlyphLiftCm, Location.Y, Location.Z));
	}

	// 跨轮保留的字块也跟着抬（新功能；老路径下这个列表是空的）
	ApplyGlyphLiftToRetained();
}

void ACalliScanActor::RetainGeneratedGlyphs()
{
	for (FCalliScanCandidate& Cand : Candidates)
	{
		if (Cand.Glyph.IsValid())
		{
			RetainedGlyphs.AddUnique(Cand.Glyph);
		}
	}
}

void ACalliScanActor::DestroyRetainedGlyphs()
{
	for (TWeakObjectPtr<UCalliGlyphComponent>& Glyph : RetainedGlyphs)
	{
		if (Glyph.IsValid())
		{
			GeneratedGlyphMIDs.Remove(Glyph.Get());
			GlyphCompareData.Remove(Glyph.Get());
			DisableGlyphGrab(Glyph.Get());
			Glyph->DestroyComponent();
		}
	}
	RetainedGlyphs.Reset();
}

void ACalliScanActor::ApplyGlyphLiftToRetained()
{
	for (TWeakObjectPtr<UCalliGlyphComponent>& WeakGlyph : RetainedGlyphs)
	{
		UCalliGlyphComponent* Glyph = WeakGlyph.Get();
		if (!Glyph)
		{
			continue;
		}
		const FVector Location = Glyph->GetRelativeLocation();
		Glyph->SetRelativeLocation(FVector(PaperOffsetCm - GlyphLiftCm, Location.Y, Location.Z));
	}
}

void ACalliScanActor::RemoveGeneratedGlyph(int32 Index)
{
	if (!Candidates.IsValidIndex(Index))
	{
		return;
	}

	FCalliScanCandidate& Cand = Candidates[Index];
	if (Cand.Glyph.IsValid())
	{
		GeneratedGlyphMIDs.Remove(Cand.Glyph.Get());
		GlyphCompareData.Remove(Cand.Glyph.Get());
		// 先摘掉抓取组件，再销毁字块（代理盒是字块的子组件）
		DisableGlyphGrab(Cand.Glyph.Get());
		Cand.Glyph->DestroyComponent();
	}
	Cand.Glyph.Reset();
	Cand.bGenerated = false;
}

bool ACalliScanActor::GenerateGlyphForCandidate(int32 Index)
{
	if (!Candidates.IsValidIndex(Index))
	{
		return false;
	}

	FCalliScanCandidate& Cand = Candidates[Index];

	// 旧字块先拆掉：用户再调一次框，就按新框重建
	RemoveGeneratedGlyph(Index);

	if (!CachedResult.bSuccess || CachedResult.Density.Num() != CachedResult.Width * CachedResult.Height)
	{
		UE_LOG(LogCalliScan, Warning,
			TEXT("[CalliScan] 候选 #%d 无法生成：提取结果缓存无效（请重新 Scan）"), Index);
		return false;
	}

	const FCalliGlyphBox Box = Cand.Box;
	if (Box.Width() < 2 || Box.Height() < 2)
	{
		UE_LOG(LogCalliScan, Warning, TEXT("[CalliScan] 候选 #%d 无法生成：框太小（%dx%d）"),
			Index, Box.Width(), Box.Height());
		return false;
	}

	// 按**用户当前的框**取密度场：GlyphIndex 传 INDEX_NONE，
	// 表示不做「识别框中心距裁决」——框里的墨全归这个字（用户调过的框就是最终范围）
	TArray<float> GlyphDensity;
	int32 GlyphWidth = 0;
	int32 GlyphHeight = 0;
	FCalliExtractor::ExtractGlyphDensity(CachedResult, Box, INDEX_NONE, GlyphDensity, GlyphWidth, GlyphHeight);

	// 网格参数沿用 FCalliMeshParams 的默认值（和 ACalliCalligraphyActor 默认一致，
	// 厚度/肩宽/穹顶都按「这个字自己的实测笔画宽」自动缩放，不需要换图调参）
	FCalliMeshParams MeshParams;
	MeshParams.TriangleBudget = FMath::Max(TriangleBudgetPerGlyph, 64);

	FCalliMeshData Mesh;
	if (bUseMrRelief)
	{
		// MR 实时路径：和图片识别用同一套挤出拓扑（FCalliMeshBuilder::Build）。
		// 之前用的 BuildMrRelief 是「正面鼓、背面平、轮廓处高度归零」的薄壳，
		// 没有侧壁；0.3×笔画宽只有 0.5mm 左右，正面看就是一张贴纸。
		// 这里改成实体挤出：总厚度 = 笔画宽（和插件图片路径一致），正面平顶 + 垂直侧壁。
		// 轮廓高度阈值：默认 0.05（低阈值 → 笔画更满、空隙更少）。
		// 想要更清楚的笔画间隙，把 MrOutlineDensity 调到 0.15~0.30。
		MeshParams.OutlineDensity = FMath::Clamp(MrOutlineDensity, 0.05f, 0.70f);
		MeshParams.EdgeSmoothRatio = 0.2f;
		MeshParams.ReliefHeightRatio = MrGlyphThicknessRatio * GlyphReliefScale;
		MeshParams.BaseThicknessRatio = 0.1f * GlyphReliefScale;
		UE_LOG(LogCalliScan, Log,
			TEXT("[CalliScan] MR 空隙参数：轮廓 %.2f / 外扩 %.1f / 淡墨下限 %.2f / 软门限 %.2f-%.2f"),
			MeshParams.OutlineDensity, MrDensitySpillRatio, MrWeakDensityFloor, MrInkGateLow, MrInkGateHigh);
		// 细笔画上做内缩倒角会自交，插件实时路径默认就是直角边
		MeshParams.EdgeRoundRatio = 0.0f;

		if (!FCalliMeshBuilder::Build(GlyphDensity, GlyphWidth, GlyphHeight, MeshParams, Mesh))
		{
			// 极细/断裂的笔画下 Build 偶尔剖不出闭合轮廓，退回薄浮雕至少别丢字
			UE_LOG(LogCalliScan, Warning,
				TEXT("[CalliScan] 候选 #%d 实体挤出失败，退回混合浮雕"), Index);
			Mesh.Reset();
			MeshParams.ReliefWidthRatio = 1.0f;
			MeshParams.DomeHeightRatio = 0.0f;
			MeshParams.EdgeRoundRatio = 0.3f;
			MeshParams.MaxSampleStep = 3;
			// 薄浮雕没有侧壁，厚度回到 0.3 左右才不会被吹成胖枕头
			MeshParams.ReliefHeightRatio = FMath::Min(MrGlyphThicknessRatio, 0.5f) * GlyphReliefScale;
			if (!FCalliMeshBuilder::BuildMrRelief(GlyphDensity, GlyphWidth, GlyphHeight, MeshParams, Mesh))
			{
				UE_LOG(LogCalliScan, Warning,
					TEXT("[CalliScan] 候选 #%d 建网格失败：框内没有足够的墨迹（(%d,%d)-(%d,%d)）"),
					Index, Box.X0, Box.Y0, Box.X1, Box.Y1);
				return false;
			}
		}
	}
	else
	{
		// 图片识别路径：完全沿用插件 ACalliCalligraphyActor 的挤出拓扑，参数保持默认
		if (!FCalliMeshBuilder::Build(GlyphDensity, GlyphWidth, GlyphHeight, MeshParams, Mesh))
		{
			UE_LOG(LogCalliScan, Warning,
				TEXT("[CalliScan] 候选 #%d 建网格失败：框内没有足够的墨迹（(%d,%d)-(%d,%d)）"),
				Index, Box.X0, Box.Y0, Box.X1, Box.Y1);
			return false;
		}
	}

	UCalliGlyphComponent* Comp = NewObject<UCalliGlyphComponent>(this);
	Comp->GlyphIndex = Index;
	Comp->TriangleCount = Mesh.Triangles.Num() / 3;
	Comp->PixelStep = Mesh.PixelStep;
	Comp->SetupAttachment(RootComponent);
	Comp->SetMobility(EComponentMobility::Movable);
	Comp->RegisterComponent();

	// 给采样器一个标记：MR 字块的贴图是「纸色→墨色」渐变，顶点又大多落在笔画边缘，
	// 逐顶点采样只能得到灰边；采样时会改成整块用墨芯色。
	if (bUseMrRelief)
	{
		Comp->ComponentTags.AddUnique(TEXT("CalliMRGlyph"));
	}

	// 网格顶点单位是「源图像素」，X = 厚度（朝 -X 鼓），Y/Z 已按字块中心居中；
	// 所以这里只要把组件缩放到「像素 -> 厘米」，再把中心搬到纸面上对应位置
	const float PxToCm = PixelsToCm();
	const FVector2D Center = PixelToPaperLocal(FVector2D(Box.CenterX(), Box.CenterY()));
	Comp->SetRelativeLocation(FVector(PaperOffsetCm - GlyphLiftCm, Center.X, Center.Y));
	Comp->SetRelativeScale3D(FVector(PxToCm));

	// ---------- 贴图与材质（两条路径彻底分开） ----------
	//   MR 实时：用「这个字自己的密度场」生成墨色纹理——边缘由连续密度定义（亚像素），
	//            不把低分辨率照片里的纸色糊进笔画，外圈再乘一个弱压暗系数当倒角；
	//   图片识别：完全保持原样（整幅源图 + 整幅图坐标 UV + 原材质）。
	// MR 墨色：从采集图里估这个字的稳健墨色/纸色（整字统一，或逐像素归一化）；
	// 图片识别路径完全不用这套（它直接采样整幅源图）。
	FLinearColor GlyphInkColor = MrInkColor;
	FLinearColor GlyphPaperColor(0.55f, 0.52f, 0.47f);
	bool bCapturedInk = false;
	if (bUseMrRelief && CachedColor.IsValid())
	{
		bCapturedInk = EstimateMrInkColorFromCapture(CachedColor, Box, MrCapturedInkDarkRatio,
			GlyphInkColor, GlyphPaperColor);
		if (!bCapturedInk)
		{
			GlyphInkColor = MrInkColor;
		}
	}

	const bool bPerPixelColor = bCapturedInk && MrInkColorMode == ECalliMrInkColorMode::PerPixel;
	UTexture2D* MrTex = bUseMrRelief
		? EnsureMrInkTexture(GlyphDensity, GlyphWidth, GlyphHeight, bPerPixelColor,
			GlyphInkColor, GlyphPaperColor, bPerPixelColor ? &CachedColor : nullptr, Box)
		: nullptr;

	TArray<FVector2D> SourceUVs;
	const TArray<FVector2D>* UVToSend = &Mesh.UVs;
	UTexture2D* SourceTex = nullptr;
	bool bUseSourceGlyphUV = false;

	if (!bUseMrRelief)
	{
		// 插件里的既有经验（原注释）：MID 必须直接从基础材质复制，不能套在别的 MID 上再复制，
		// 否则贴图参数不会按预期继承，字块会发灰/发白。
		SourceTex = EnsureSourceTexture();
		bUseSourceGlyphUV = IsValid(GlyphSourceMaterial) && IsValid(SourceTex) && CachedColor.IsValid();
		if (bUseSourceGlyphUV && Mesh.UVs.Num() > 0)
		{
			// 网格 UV 是「字块内 0~1」，原点在字块左上；把 bbox 的像素偏移加回去再除以整幅图宽高
			const float InvW = 1.f / float(FMath::Max(1, CachedColor.Width));
			const float InvH = 1.f / float(FMath::Max(1, CachedColor.Height));
			const float BoxW = float(FMath::Max(1, Box.Width()));
			const float BoxH = float(FMath::Max(1, Box.Height()));
			SourceUVs.Reserve(Mesh.UVs.Num());
			for (const FVector2D& UV : Mesh.UVs)
			{
				SourceUVs.Add(FVector2D(
					(float(Box.X0) + UV.X * BoxW) * InvW,
					(float(Box.Y0) + UV.Y * BoxH) * InvH));
			}
			UVToSend = &SourceUVs;
		}
	}

	UMaterialInstanceDynamic* GlyphMID = nullptr;
	FString MaterialNote = TEXT("无材质（引擎默认灰）");

	if (bUseMrRelief)
	{
		// 优先：用户指定的 MR 材质 > M_CalliGlyphInk > M_CalliInk 兜底
		UMaterialInterface* BaseMat = IsValid(MrGlyphMaterial)
			? MrGlyphMaterial
			: (IsValid(GlyphSourceMaterial) ? GlyphSourceMaterial.Get() : GlyphMaterial.Get());

		if (IsValid(BaseMat))
		{
			GlyphMID = UMaterialInstanceDynamic::Create(BaseMat, Comp);
		}

		if (IsValid(GlyphMID))
		{
			if (IsValid(MrTex))
			{
				GlyphMID->SetTextureParameterValue(TEXT("ImageTex"), MrTex);
			}

			if (!IsValid(MrGlyphMaterial) && bMrTuneGlyphMaterial)
			{
				// 白边的根因：M_CalliGlyphInk 的提亮项打在陡峭侧壁上。这里把它压掉；
				// 不存在的参数会被静默忽略，所以可以同时给 M_CalliInk 那组参数。
				GlyphMID->SetScalarParameterValue(TEXT("InkGlow"), 0.f);
				GlyphMID->SetScalarParameterValue(TEXT("InkSpecular"), 0.02f);
				GlyphMID->SetScalarParameterValue(TEXT("InkRoughness"), 0.92f);

				// 墨色已经烘进 ImageTex（采集墨色或合成黑），这里不要再乘一层墨色，
				// 只把同名的边缘/提亮项压掉。
				GlyphMID->SetVectorParameterValue(TEXT("InkRimColor"), MrInkColor * 1.6f);
				GlyphMID->SetScalarParameterValue(TEXT("InkRimStrength"), 0.18f);
			}
			// 自定义材质：不动它的任何参数，颜色完全由 ImageTex 决定

			MaterialNote = IsValid(MrGlyphMaterial)
				? TEXT("MR 自定义材质")
				: (IsValid(GlyphSourceMaterial)
					? TEXT("M_CalliGlyphInk + 密度墨色纹理（MR）")
					: TEXT("M_CalliInk（近黑单色墨）"));
		}
	}
	else
	{
		if (bUseSourceGlyphUV)
		{
			GlyphMID = UMaterialInstanceDynamic::Create(GlyphSourceMaterial, Comp);
			if (IsValid(GlyphMID))
			{
				GlyphMID->SetTextureParameterValue(TEXT("ImageTex"), SourceTex);
				MaterialNote = TEXT("M_CalliGlyphInk + 整幅源图（插件同款）");
			}
		}
		else if (IsValid(GlyphMaterial))
		{
			GlyphMID = UMaterialInstanceDynamic::Create(GlyphMaterial, Comp);
			if (IsValid(GlyphMID))
			{
				MaterialNote = TEXT("M_CalliInk（近黑单色墨）");
			}
		}
	}

	if (GlyphMID)
	{
		Comp->SetMaterial(0, GlyphMID);
		GeneratedGlyphMIDs.Add(Comp, GlyphMID);
	}

	UE_LOG(LogCalliScan, Log, TEXT("[CalliScan] 字块 #%d 材质：%s（框 %d×%d，%s）"),
		Index, *MaterialNote,
		Box.Width(), Box.Height(),
		bUseMrRelief
			? *FString::Printf(TEXT("MR 密度纹理 %dx%d"), GlyphWidth, GlyphHeight)
			: *FString::Printf(TEXT("源图 %dx%d"), CachedColor.Width, CachedColor.Height));

	Comp->CreateMeshSection_LinearColor(0, Mesh.Vertices, Mesh.Triangles, Mesh.Normals, *UVToSend,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), bEnableGlyphCollision);

	if (bEnableGlyphCollision)
	{
		Comp->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
		Comp->SetCollisionObjectType(ECC_WorldDynamic);
		Comp->SetCollisionResponseToAllChannels(ECR_Block);
	}
	else
	{
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	}

	Comp->SetVisibility(true, true);

	Cand.Glyph = Comp;
	Cand.bGenerated = true;

	// 比对快照：用刚取到的密度场算，之后玩家再调框重建时会跟着 RemoveGeneratedGlyph 一起换掉
	FCalliGlyphCompareData CompareData;
	BuildGlyphCompareData(GlyphDensity, GlyphWidth, GlyphHeight, CompareData);
	if (CompareData.bValid)
	{
		GlyphCompareData.Add(Comp, MoveTemp(CompareData));
	}
	else
	{
		GlyphCompareData.Remove(Comp);
	}
	// 新增/替换了字块：可能复用了旧组件地址，相似度缓存必须作废
	SimilarityCacheValue = -2.0f;

	// 框的颜色跟着状态换（已生成 = 只留一条细边）
	UpdateCandidateVisual(Index);

	UE_LOG(LogCalliScan, Log,
		TEXT("[CalliScan] 按用户框生成字块 #%d：bbox=(%d,%d)-(%d,%d) 步长=%d 三角面=%d"),
		Index, Box.X0, Box.Y0, Box.X1, Box.Y1, Mesh.PixelStep, Comp->TriangleCount);

	return true;
}

bool ACalliScanActor::MakeStickerRecord(int32 Index, FCalliStickerRecord& OutRecord) const
{
	if (!Candidates.IsValidIndex(Index))
	{
		return false;
	}

	const FCalliGlyphBox& Box = Candidates[Index].Box;
	if (Box.Width() < 2 || Box.Height() < 2)
	{
		return false;
	}

	if (!CachedResult.bSuccess
		|| CachedResult.Width <= 0 || CachedResult.Height <= 0
		|| CachedResult.Density.Num() != CachedResult.Width * CachedResult.Height)
	{
		return false;
	}

	// 和生成 3D 字块完全同一套取密度的方式：贴纸与 3D 字迹的笔画形状永远一致
	TArray<float> Density;
	int32 Width = 0;
	int32 Height = 0;
	FCalliExtractor::ExtractGlyphDensity(CachedResult, Box, INDEX_NONE, Density, Width, Height);
	if (Width <= 0 || Height <= 0 || Density.Num() != Width * Height)
	{
		return false;
	}

	OutRecord.Reset();
	OutRecord.Width = Width;
	OutRecord.Height = Height;
	OutRecord.Density.SetNumUninitialized(Density.Num());
	for (int32 i = 0; i < Density.Num(); ++i)
	{
		OutRecord.Density[i] = uint8(FMath::Clamp(
			FMath::RoundToInt(Density[i] * 255.0f), 0, 255));
	}

	FLinearColor Ink = MrInkColor;
	FLinearColor Paper(0.55f, 0.52f, 0.47f, 1.0f);
	if (bUseMrRelief)
	{
		FLinearColor EstimatedInk = Ink;
		FLinearColor EstimatedPaper = Paper;
		if (EstimateMrInkColorFromCapture(CachedColor, Box, MrCapturedInkDarkRatio,
			EstimatedInk, EstimatedPaper))
		{
			Ink = EstimatedInk;
			Paper = EstimatedPaper;
		}
	}
	OutRecord.InkColor = Ink;
	OutRecord.PaperColor = Paper;

	const float PxToCm = PixelsToCm();
	OutRecord.PixelToCm = PxToCm;
	OutRecord.SizeCm = FVector2D(Box.Width() * PxToCm, Box.Height() * PxToCm);

	// 3D 参数快照：贴纸被凝视揭下时，用这份参数原地重建 3D 字迹
	OutRecord.bUseMrRelief = bUseMrRelief;
	OutRecord.TriangleBudget = FMath::Max(64, TriangleBudgetPerGlyph);
	OutRecord.OutlineDensity = MrOutlineDensity;
	OutRecord.EdgeSmoothRatio = bUseMrRelief ? 0.2f : 0.3f;
	OutRecord.ReliefHeightRatio = MrGlyphThicknessRatio * GlyphReliefScale;
	OutRecord.BaseThicknessRatio = 0.1f * GlyphReliefScale;
	OutRecord.ReliefWidthRatio = 1.0f;
	OutRecord.EdgeRoundRatio = 0.0f;
	OutRecord.DomeHeightRatio = 0.0f;
	OutRecord.DensityHeightGamma = 1.0f;
	OutRecord.MinDensityHeightFactor = 0.15f;
	OutRecord.MaxSampleStep = 3;

	OutRecord.LocalId = FGuid::NewGuid();
	OutRecord.CreatedUtc = FDateTime::UtcNow();
	return true;
}
