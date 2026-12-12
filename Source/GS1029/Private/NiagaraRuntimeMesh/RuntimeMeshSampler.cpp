// 运行时网格采样数据构建器实现（游戏线程执行）

#include "RuntimeMeshSampler.h"

#include "Components/PrimitiveComponent.h"
#include "ProceduralMeshComponent.h"

#include "Materials/MaterialInterface.h"
#include "Materials/MaterialInstance.h"
#include "Engine/Texture2D.h"
#include "TextureResource.h"

DEFINE_LOG_CATEGORY(LogRuntimeMeshSampling);

namespace RuntimeMeshSamplerPrivate
{
	/** 源贴图的 CPU 采样器（与 RuntimeVoxelization 一致：只支持 8 位未压缩格式） */
	struct FTextureColorReader
	{
		FByteBulkData* BulkData = nullptr;
		const uint8* Pixels = nullptr;
		int32 SizeX = 0;
		int32 SizeY = 0;
		EPixelFormat Format = PF_Unknown;
		bool bSRGB = false;
		bool bValid = false;

		~FTextureColorReader()
		{
			if (BulkData && Pixels)
			{
				BulkData->Unlock();
			}
		}

		static float SRGBToLinear(float Value)
		{
			return (Value <= 0.04045f) ? (Value / 12.92f) : FMath::Pow((Value + 0.055f) / 1.055f, 2.4f);
		}

		bool Init(UTexture2D* Texture)
		{
			if (!Texture)
			{
				return false;
			}

			bSRGB = Texture->SRGB != 0;

			FTexturePlatformData* PlatformData = Texture->GetPlatformData();
			if (!PlatformData || PlatformData->Mips.Num() == 0)
			{
				return false;
			}

			Format = PlatformData->PixelFormat;
			if (Format != PF_B8G8R8A8 && Format != PF_R8G8B8A8)
			{
				return false;
			}

			FTexture2DMipMap& Mip = PlatformData->Mips[0];
			SizeX = Mip.SizeX;
			SizeY = Mip.SizeY;
			if (SizeX <= 0 || SizeY <= 0 || !Mip.BulkData.IsBulkDataLoaded() || Mip.BulkData.GetBulkDataSize() <= 0)
			{
				return false;
			}

			BulkData = &Mip.BulkData;
			Pixels = static_cast<const uint8*>(BulkData->Lock(LOCK_READ_ONLY));
			bValid = (Pixels != nullptr);
			return bValid;
		}

		/** 按 UV 环绕采样一个纹素并转到线性空间（alpha 不转换） */
		FLinearColor Sample(double U, double V) const
		{
			if (!bValid)
			{
				return FLinearColor::White;
			}

			const double WrappedU = U - FMath::FloorToDouble(U);
			const double WrappedV = V - FMath::FloorToDouble(V);
			const int32 X = FMath::Clamp(int32(WrappedU * SizeX), 0, SizeX - 1);
			const int32 Y = FMath::Clamp(int32(WrappedV * SizeY), 0, SizeY - 1);
			const int64 Index = int64(Y) * SizeX + X;

			float R = 1.0f, G = 1.0f, B = 1.0f, A = 1.0f;
			const uint8* Texel = Pixels + Index * 4;
			if (Format == PF_B8G8R8A8)
			{
				B = Texel[0] / 255.0f;
				G = Texel[1] / 255.0f;
				R = Texel[2] / 255.0f;
				A = Texel[3] / 255.0f;
			}
			else
			{
				R = Texel[0] / 255.0f;
				G = Texel[1] / 255.0f;
				B = Texel[2] / 255.0f;
				A = Texel[3] / 255.0f;
			}

			if (bSRGB)
			{
				R = SRGBToLinear(R);
				G = SRGBToLinear(G);
				B = SRGBToLinear(B);
			}
			return FLinearColor(R, G, B, A);
		}
	};

	/** 一眼能看出不是颜色贴图的名字：兜底时避开法线/AO/粗糙度这类本身灰白的图 */
	bool LooksLikeNonColorTexture(const FString& LowerName)
	{
		static const TCHAR* NonColorKeywords[] =
		{
			TEXT("normal"), TEXT("bump"), TEXT("rough"), TEXT("metal"), TEXT("orm"), TEXT("ao"),
			TEXT("occlusion"), TEXT("mask"), TEXT("opacity"), TEXT("alpha"), TEXT("height"),
			TEXT("specular"), TEXT("gloss"), TEXT("displacement")
		};
		for (const TCHAR* Keyword : NonColorKeywords)
		{
			if (LowerName.Contains(Keyword))
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * 从材质实例里找出颜色贴图：先按用户指定参数名，再按名字启发式，最后兜底第一个"不像灰白贴图"的。
	 * OutReason/OutCandidates 仅用于日志，方便判断是不是选错了贴图。
	 */
	UTexture2D* ResolveColorTexture(UMaterialInterface* Material, FName RequestedParameterName,
		FString& OutReason, TArray<FString>& OutCandidates)
	{
		OutReason.Reset();
		OutCandidates.Reset();

		const UMaterialInstance* Instance = Cast<UMaterialInstance>(Material);
		if (!Instance)
		{
			OutReason = Material ? TEXT("材质不是 MaterialInstance，读不到贴图参数") : TEXT("材质为空");
			return nullptr;
		}

		UTexture2D* FallbackTexture = nullptr;
		FString FallbackParameterName;
		for (const FTextureParameterValue& Parameter : Instance->TextureParameterValues)
		{
			UTexture2D* Texture = Cast<UTexture2D>(Parameter.ParameterValue);
			if (!Texture)
			{
				continue;
			}

			const FString ParameterName = Parameter.ParameterInfo.Name.ToString();
			OutCandidates.Add(FString::Printf(TEXT("%s(%dx%d)"), *ParameterName, Texture->GetSizeX(), Texture->GetSizeY()));

			if (!RequestedParameterName.IsNone() && Parameter.ParameterInfo.Name == RequestedParameterName)
			{
				OutReason = FString::Printf(TEXT("用户指定参数 %s"), *ParameterName);
				return Texture;
			}

			const FString LowerName = ParameterName.ToLower();
			if (LowerName.Contains(TEXT("base")) || LowerName.Contains(TEXT("color"))
				|| LowerName.Contains(TEXT("colour")) || LowerName.Contains(TEXT("diffuse"))
				|| LowerName.Contains(TEXT("albedo")))
			{
				OutReason = FString::Printf(TEXT("名字匹配颜色参数 %s"), *ParameterName);
				return Texture;
			}

			if (!FallbackTexture && !LooksLikeNonColorTexture(LowerName))
			{
				FallbackTexture = Texture;
				FallbackParameterName = ParameterName;
			}
		}

		if (FallbackTexture)
		{
			OutReason = FString::Printf(TEXT("兜底第一个非灰白类参数 %s"), *FallbackParameterName);
		}
		else if (OutCandidates.Num() > 0)
		{
			OutReason = TEXT("只有法线/AO/遮罩类贴图，未选中（请显式指定 ColorTextureParameterName）");
		}
		else
		{
			OutReason = TEXT("材质没有贴图参数");
		}
		return FallbackTexture;
	}

	/** 由位置/UV 现算三角形切线 */
	FVector3f ComputeTriangleTangent(const FVector3f& P0, const FVector3f& P1, const FVector3f& P2,
		const FVector2f& UV0, const FVector2f& UV1, const FVector2f& UV2)
	{
		const FVector3f E1 = P1 - P0;
		const FVector3f E2 = P2 - P0;
		const FVector2f D1 = UV1 - UV0;
		const FVector2f D2 = UV2 - UV0;

		const float Det = D1.X * D2.Y - D2.X * D1.Y;
		if (FMath::Abs(Det) < KINDA_SMALL_NUMBER)
		{
			// UV 退化（无 UV / 图集挤成一点）时用第一条边兜底，至少保证切线落在三角形平面内
			const FVector3f Edge = (P1 - P0).GetSafeNormal();
			return Edge.IsNearlyZero() ? FVector3f(1.0f, 0.0f, 0.0f) : Edge;
		}

		FVector3f Tangent = (E1 * D2.Y - E2 * D1.Y) / Det;
		Tangent.Normalize();
		return Tangent;
	}

	/** 用 Vose 别名法构建按面积加权的三角形采样表（概率位模式 + alias 索引） */
	void BuildTriangleAliasTable(FRuntimeMeshSamplingData& Data)
	{
		const int32 NumTriangles = Data.NumTriangles();
		Data.TriangleProbAlias.Reset();
		if (NumTriangles <= 0)
		{
			return;
		}

		TArray<float> Areas;
		Areas.SetNumUninitialized(NumTriangles);
		float TotalArea = 0.0f;
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			const FVector3f& P0 = Data.Positions[Data.Indices[Triangle * 3 + 0]];
			const FVector3f& P1 = Data.Positions[Data.Indices[Triangle * 3 + 1]];
			const FVector3f& P2 = Data.Positions[Data.Indices[Triangle * 3 + 2]];
			const float Area = 0.5f * FVector3f::CrossProduct(P1 - P0, P2 - P0).Size();
			Areas[Triangle] = Area;
			TotalArea += Area;
		}

		Data.TriangleProbAlias.SetNumUninitialized(NumTriangles * 2);
		if (TotalArea <= KINDA_SMALL_NUMBER)
		{
			// 面积全为 0（退化网格）：退化为均匀采样
			for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
			{
				Data.TriangleProbAlias[Triangle * 2 + 0] = FMath::AsUInt(1.0f);
				Data.TriangleProbAlias[Triangle * 2 + 1] = uint32(Triangle);
			}
			return;
		}

		TArray<float> Scaled;
		Scaled.SetNumUninitialized(NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			Scaled[Triangle] = Areas[Triangle] * float(NumTriangles) / TotalArea;
		}

		TArray<int32> Small, Large;
		Small.Reserve(NumTriangles);
		Large.Reserve(NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			(Scaled[Triangle] < 1.0f ? Small : Large).Add(Triangle);
		}

		TArray<float> Prob;
		Prob.Init(1.0f, NumTriangles);
		TArray<int32> Alias;
		Alias.SetNumUninitialized(NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			Alias[Triangle] = Triangle;
		}

		while (Small.Num() > 0 && Large.Num() > 0)
		{
			const int32 SmallIndex = Small.Pop(EAllowShrinking::No);
			const int32 LargeIndex = Large.Pop(EAllowShrinking::No);

			Prob[SmallIndex] = Scaled[SmallIndex];
			Alias[SmallIndex] = LargeIndex;

			Scaled[LargeIndex] = (Scaled[LargeIndex] + Scaled[SmallIndex]) - 1.0f;
			(Scaled[LargeIndex] < 1.0f ? Small : Large).Add(LargeIndex);
		}

		while (Large.Num() > 0)
		{
			const int32 Index = Large.Pop(EAllowShrinking::No);
			Prob[Index] = 1.0f;
			Alias[Index] = Index;
		}
		while (Small.Num() > 0)
		{
			const int32 Index = Small.Pop(EAllowShrinking::No);
			Prob[Index] = 1.0f;
			Alias[Index] = Index;
		}

		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			Data.TriangleProbAlias[Triangle * 2 + 0] = FMath::AsUInt(Prob[Triangle]);
			Data.TriangleProbAlias[Triangle * 2 + 1] = uint32(Alias[Triangle]);
		}
	}

	/** 从 ProceduralMeshComponent 抽取（每个 Section 一个材质槽，按 Section 顺序对应） */
	bool GatherFromProceduralMesh(UPrimitiveComponent* Component, FRuntimeMeshSamplingData& OutData, FString& OutError)
	{
		UProceduralMeshComponent* ProcMesh = Cast<UProceduralMeshComponent>(Component);
		if (!ProcMesh)
		{
			OutError = TEXT("组件不是 UProceduralMeshComponent");
			return false;
		}

		const int32 SectionCount = ProcMesh->GetNumSections();
		if (SectionCount <= 0)
		{
			OutError = TEXT("ProceduralMesh 没有任何 Mesh Section");
			return false;
		}

		OutData.Reset();

		// 诊断计数：源网格法线/切线退化会让朝向采样变成常量，必须能从日志看出来
		int32 DegenerateNormalCount = 0;
		int32 DegenerateTangentCount = 0;

		// 源顶点法线/切线很可能没被填充：蓝图用 CreateMeshSection 只喂位置/UV/三角形时，
		// 顶点法线就是 FProcMeshVertex 的默认值（恒为 (0,0,1)、切线恒为 (1,0,0)）。
		// 这种"常量"数据必须丢弃并自己按几何算，否则每个粒子的朝向都一样。
		// 判定：至少 1% 的顶点方向与首个顶点不同，才算可用。
		const auto AreVertexDirectionsUsable = [](const TArray<FVector3f>& InVectors) -> bool
		{
			int32 ValidCount = 0;
			int32 DifferentCount = 0;
			FVector3f First = FVector3f::ZeroVector;
			bool bFirstSet = false;
			for (const FVector3f& Value : InVectors)
			{
				const FVector3f Direction = Value.GetSafeNormal();
				if (Direction.IsNearlyZero())
				{
					continue;
				}
				if (!bFirstSet)
				{
					First = Direction;
					bFirstSet = true;
					++ValidCount;
					continue;
				}
				++ValidCount;
				if (FVector3f::DotProduct(First, Direction) < 0.999f)
				{
					++DifferentCount;
				}
			}
			return ValidCount > 0 && DifferentCount * 100 > ValidCount;
		};

		TArray<FVector3f> SourceNormals;
		TArray<FVector3f> SourceTangents;
		for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
		{
			const FProcMeshSection* Section = ProcMesh->GetProcMeshSection(SectionIndex);
			if (!Section)
			{
				continue;
			}
			SourceNormals.Reserve(SourceNormals.Num() + Section->ProcVertexBuffer.Num());
			SourceTangents.Reserve(SourceTangents.Num() + Section->ProcVertexBuffer.Num());
			for (const FProcMeshVertex& Vertex : Section->ProcVertexBuffer)
			{
				SourceNormals.Add(FVector3f(Vertex.Normal));
				SourceTangents.Add(FVector3f(Vertex.Tangent.TangentX));
			}
		}

		const bool bHasSourceNormals = AreVertexDirectionsUsable(SourceNormals);
		const bool bHasSourceTangents = AreVertexDirectionsUsable(SourceTangents);

		for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
		{
			const FProcMeshSection* Section = ProcMesh->GetProcMeshSection(SectionIndex);
			if (!Section || Section->ProcVertexBuffer.Num() == 0 || Section->ProcIndexBuffer.Num() < 3)
			{
				continue;
			}

			const int32 VertexOffset = OutData.NumVertices();

			for (const FProcMeshVertex& Vertex : Section->ProcVertexBuffer)
			{
				const FVector3f Position = FVector3f(Vertex.Position);
				OutData.Positions.Add(Position);
				OutData.LocalBounds += FVector(Position);

				if (bHasSourceNormals)
				{
					FVector3f Normal = FVector3f(Vertex.Normal);
					if (!Normal.Normalize())
					{
						++DegenerateNormalCount;
						Normal = FVector3f(0.0f, 0.0f, 1.0f);
					}
					OutData.Normals.Add(Normal);
				}
				else
				{
					// 源法线不可信（空/常量），先留空，后面按三角形面法线面积加权累加
					OutData.Normals.Add(FVector3f::ZeroVector);
				}

				if (bHasSourceTangents)
				{
					FVector3f Tangent = FVector3f(Vertex.Tangent.TangentX);
					if (!Tangent.Normalize())
					{
						Tangent = FVector3f(1.0f, 0.0f, 0.0f);
					}
					OutData.Tangents.Add(Tangent);
				}
				else
				{
					// 先留空，后面按三角形累加 UV 切线
					OutData.Tangents.Add(FVector3f::ZeroVector);
				}

				OutData.UVs.Add(FVector2f(Vertex.UV0));
				OutData.Colors.Add(FLinearColor(Vertex.Color));
			}

			const int32 TriangleCount = Section->ProcIndexBuffer.Num() / 3;
			for (int32 Triangle = 0; Triangle < TriangleCount; ++Triangle)
			{
				const int32 I0 = Section->ProcIndexBuffer[Triangle * 3 + 0];
				const int32 I1 = Section->ProcIndexBuffer[Triangle * 3 + 1];
				const int32 I2 = Section->ProcIndexBuffer[Triangle * 3 + 2];
				if (I0 < 0 || I1 < 0 || I2 < 0
					|| I0 >= Section->ProcVertexBuffer.Num()
					|| I1 >= Section->ProcVertexBuffer.Num()
					|| I2 >= Section->ProcVertexBuffer.Num())
				{
					continue;
				}

				if (!bHasSourceNormals)
				{
					const int32 V0 = VertexOffset + I0;
					const int32 V1 = VertexOffset + I1;
					const int32 V2 = VertexOffset + I2;
					// 叉积长度 = 2 倍三角形面积，天然面积加权
					const FVector3f FaceNormal = FVector3f::CrossProduct(
						OutData.Positions[V1] - OutData.Positions[V0],
						OutData.Positions[V2] - OutData.Positions[V0]);
					OutData.Normals[V0] += FaceNormal;
					OutData.Normals[V1] += FaceNormal;
					OutData.Normals[V2] += FaceNormal;
				}

				if (!bHasSourceTangents)
				{
					const int32 V0 = VertexOffset + I0;
					const int32 V1 = VertexOffset + I1;
					const int32 V2 = VertexOffset + I2;
					const FVector3f TriangleTangent = ComputeTriangleTangent(
						OutData.Positions[V0], OutData.Positions[V1], OutData.Positions[V2],
						OutData.UVs[V0], OutData.UVs[V1], OutData.UVs[V2]);
					OutData.Tangents[V0] += TriangleTangent;
					OutData.Tangents[V1] += TriangleTangent;
					OutData.Tangents[V2] += TriangleTangent;
				}

				OutData.Indices.Add(VertexOffset + I0);
				OutData.Indices.Add(VertexOffset + I1);
				OutData.Indices.Add(VertexOffset + I2);
				OutData.TriangleMaterialSlot.Add(SectionIndex);
			}
		}

		if (!bHasSourceNormals)
		{
			// 累加后的面法线归一化；孤立顶点（无有效三角形）再用 (0,0,1) 兜底
			for (int32 VertexIndex = 0; VertexIndex < OutData.Normals.Num(); ++VertexIndex)
			{
				FVector3f& Normal = OutData.Normals[VertexIndex];
				if (!Normal.Normalize())
				{
					++DegenerateNormalCount;
					Normal = FVector3f(0.0f, 0.0f, 1.0f);
				}
			}

			// glTF 与 UE 的绕序可能相反，用包围盒中心整体判一次朝内/朝外并统一翻转
			const FVector3f Center(
				float(OutData.LocalBounds.Min.X + OutData.LocalBounds.Max.X) * 0.5f,
				float(OutData.LocalBounds.Min.Y + OutData.LocalBounds.Max.Y) * 0.5f,
				float(OutData.LocalBounds.Min.Z + OutData.LocalBounds.Max.Z) * 0.5f);
			float OutwardScore = 0.0f;
			for (int32 VertexIndex = 0; VertexIndex < OutData.Normals.Num(); ++VertexIndex)
			{
				const FVector3f Radial = (OutData.Positions[VertexIndex] - Center).GetSafeNormal();
				OutwardScore += FVector3f::DotProduct(Radial, OutData.Normals[VertexIndex]);
			}

			const bool bFlipped = OutwardScore < 0.0f;
			if (bFlipped)
			{
				for (FVector3f& Normal : OutData.Normals)
				{
					Normal = -Normal;
				}
			}

			UE_LOG(LogRuntimeMeshSampling, Log,
				TEXT("[运行时网格采样] 源法线不可用，已按几何重算：外法向评分=%.2f（%s）"),
				OutwardScore, bFlipped ? TEXT("已整体翻转") : TEXT("保持原绕序"));
		}

		if (!bHasSourceTangents)
		{
			// 累加后归一化；UV 退化导致为零的顶点再用任意正交方向兜底
			for (int32 VertexIndex = 0; VertexIndex < OutData.Tangents.Num(); ++VertexIndex)
			{
				FVector3f& Tangent = OutData.Tangents[VertexIndex];
				if (!Tangent.Normalize())
				{
					++DegenerateTangentCount;
					Tangent = FVector3f::CrossProduct(OutData.Normals[VertexIndex], FVector3f(0.0f, 0.0f, 1.0f)).GetSafeNormal();
					if (Tangent.IsNearlyZero())
					{
						Tangent = FVector3f::CrossProduct(OutData.Normals[VertexIndex], FVector3f(0.0f, 1.0f, 0.0f)).GetSafeNormal();
					}
					if (Tangent.IsNearlyZero())
					{
						Tangent = FVector3f(1.0f, 0.0f, 0.0f);
					}
				}
			}
		}

		UE_LOG(LogRuntimeMeshSampling, Log,
			TEXT("[运行时网格采样] 源网格检查：源法线=%s，源切线=%s，零长度法线 %d/%d 个，UV切线退化 %d/%d 个"),
			bHasSourceNormals ? TEXT("用") : TEXT("弃（按几何重算）"),
			bHasSourceTangents ? TEXT("用") : TEXT("弃（按UV重算）"),
			DegenerateNormalCount, OutData.NumVertices(),
			DegenerateTangentCount, OutData.NumVertices());

		if (!OutData.IsValid())
		{
			OutError = TEXT("ProceduralMesh 采样数据为空（无有效顶点或三角形）");
			return false;
		}
		return true;
	}

	/** 用源材质贴图按顶点 UV 烘焙逐顶点颜色；失败时保留原有顶点色 */
	void BakeVertexColorsFromTexture(UPrimitiveComponent* Component, const FRuntimeMeshSamplingSettings& Settings, FRuntimeMeshSamplingData& Data)
	{
		const int32 NumTriangles = Data.NumTriangles();
		if (NumTriangles <= 0)
		{
			return;
		}

		TMap<int32, TUniquePtr<FTextureColorReader>> Readers;
		auto GetReader = [&](int32 MaterialSlot) -> FTextureColorReader*
		{
			if (TUniquePtr<FTextureColorReader>* Found = Readers.Find(MaterialSlot))
			{
				return Found->Get();
			}

			UMaterialInterface* Material = Component->GetMaterial(MaterialSlot);
			FString Reason;
			TArray<FString> Candidates;
			UTexture2D* Texture = ResolveColorTexture(Material, Settings.ColorTextureParameterName, Reason, Candidates);

			TUniquePtr<FTextureColorReader> Reader = MakeUnique<FTextureColorReader>();
			if (Texture && Reader->Init(Texture))
			{
				UE_LOG(LogRuntimeMeshSampling, Log,
					TEXT("[运行时网格采样] 颜色贴图：材质槽%d 材质=%s → 选中 %s（%dx%d，%s），原因：%s；候选=[%s]"),
					MaterialSlot, Material ? *Material->GetName() : TEXT("None"), *Texture->GetName(),
					Texture->GetSizeX(), Texture->GetSizeY(),
					Reader->bSRGB ? TEXT("sRGB") : TEXT("线性"),
					*Reason, *FString::Join(Candidates, TEXT("、")));
			}
			else
			{
				UE_LOG(LogRuntimeMeshSampling, Warning,
					TEXT("[运行时网格采样] 颜色贴图：材质槽%d 材质=%s 不可用（原因：%s），保留源顶点色/白色；候选=[%s]"),
					MaterialSlot, Material ? *Material->GetName() : TEXT("None"), *Reason,
					*FString::Join(Candidates, TEXT("、")));
				Reader.Reset();
			}
			FTextureColorReader* Result = Reader.Get();
			Readers.Add(MaterialSlot, MoveTemp(Reader));
			return Result;
		};

		// 逐三角形按材质槽采样；同一顶点被多个三角形共享 UV，所以按三角形写回即可（角点已拆分）
		bool bAnySampled = false;
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			const int32 MaterialSlot = Data.TriangleMaterialSlot.IsValidIndex(Triangle) ? Data.TriangleMaterialSlot[Triangle] : 0;
			FTextureColorReader* Reader = GetReader(MaterialSlot);
			if (!Reader)
			{
				continue;
			}

			bAnySampled = true;
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const int32 VertexIndex = Data.Indices[Triangle * 3 + Corner];
				const FVector2f UV = Data.UVs.IsValidIndex(VertexIndex) ? Data.UVs[VertexIndex] : FVector2f::ZeroVector;
				const double SampleV = Settings.bFlipSurfaceV ? 1.0 - double(UV.Y) : double(UV.Y);
				Data.Colors[VertexIndex] = Reader->Sample(double(UV.X), SampleV);
			}
		}

		if (!bAnySampled)
		{
			UE_LOG(LogRuntimeMeshSampling, Warning,
				TEXT("[运行时网格采样] 未能从源材质解析出可用贴图（仅支持 8 位未压缩贴图），保留源顶点色/白色"));
			return;
		}

		// 诊断：打印前几个三角形的采样色，便于和原贴图逐点对照（发白/发灰一眼能看出来）
		const auto ColorToString = [](const FLinearColor& Value)
		{
			return FString::Printf(TEXT("(%.3f,%.3f,%.3f)"), Value.R, Value.G, Value.B);
		};
		const int32 DumpCount = FMath::Min(3, NumTriangles);
		for (int32 Triangle = 0; Triangle < DumpCount; ++Triangle)
		{
			const int32 I0 = Data.Indices[Triangle * 3 + 0];
			const int32 I1 = Data.Indices[Triangle * 3 + 1];
			const int32 I2 = Data.Indices[Triangle * 3 + 2];
			UE_LOG(LogRuntimeMeshSampling, Log,
				TEXT("[运行时网格采样] 三角形%d 采样色=%s %s %s（UV=(%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f)）"),
				Triangle,
				*ColorToString(Data.Colors[I0]), *ColorToString(Data.Colors[I1]), *ColorToString(Data.Colors[I2]),
				Data.UVs[I0].X, Data.UVs[I0].Y, Data.UVs[I1].X, Data.UVs[I1].Y, Data.UVs[I2].X, Data.UVs[I2].Y);
		}
	}

	/**
	 * MR 字块专用：贴图是「纸色→墨色」渐变，而网格顶点大多落在笔画边缘，
	 * 逐顶点采样只能拿到纸边/抗锯齿的灰。这里从整张贴图里找最暗的墨芯色，统一刷给所有顶点。
	 */
	void ApplyMrInkCoreColor(UPrimitiveComponent* Component, const FRuntimeMeshSamplingSettings& Settings,
		FRuntimeMeshSamplingData& Data)
	{
		UMaterialInstance* Instance = Cast<UMaterialInstance>(Component->GetMaterial(0));
		if (!Instance)
		{
			return;
		}

		UTexture* Texture = nullptr;
		for (const FTextureParameterValue& Value : Instance->TextureParameterValues)
		{
			if (!Value.ParameterValue)
			{
				continue;
			}
			if (!Settings.ColorTextureParameterName.IsNone()
				&& Value.ParameterInfo.Name == Settings.ColorTextureParameterName)
			{
				Texture = Value.ParameterValue;
				break;
			}
			if (!Texture)
			{
				Texture = Value.ParameterValue;
			}
		}

		UTexture2D* Texture2D = Cast<UTexture2D>(Texture);
		FTextureColorReader Reader;
		if (!Texture2D || !Reader.Init(Texture2D))
		{
			return;
		}

		// 网格采样找最暗（最接近墨芯）的纹素
		const int32 Steps = 96;
		FLinearColor InkColor(1.0f, 1.0f, 1.0f, 1.0f);
		float MinLuminance = TNumericLimits<float>::Max();
		bool bFound = false;
		for (int32 Y = 0; Y < Steps; ++Y)
		{
			for (int32 X = 0; X < Steps; ++X)
			{
				const FLinearColor Sample = Reader.Sample((X + 0.5) / Steps, (Y + 0.5) / Steps);
				if (Sample.A < 0.5f)
				{
					continue;
				}
				const float Luminance = Sample.GetLuminance();
				if (Luminance < MinLuminance)
				{
					MinLuminance = Luminance;
					InkColor = Sample;
					bFound = true;
				}
			}
		}

		if (!bFound)
		{
			return;
		}

		InkColor.A = 1.0f;
		for (FLinearColor& Color : Data.Colors)
		{
			Color = InkColor;
		}

		UE_LOG(LogRuntimeMeshSampling, Log,
			TEXT("[运行时网格采样] MR 字块改用墨芯色=(%.3f,%.3f,%.3f)（逐顶点采样会落在笔画边缘发灰）"),
			InkColor.R, InkColor.G, InkColor.B);
	}
}

bool FRuntimeMeshSampler::BuildFromComponent(UPrimitiveComponent* Component, const FRuntimeMeshSamplingSettings& Settings,
	FRuntimeMeshSamplingData& OutData, FString& OutError)
{
	OutError.Reset();
	OutData.Reset();

	if (!Component)
	{
		OutError = TEXT("采样源组件为空");
		return false;
	}

	const double StartTime = FPlatformTime::Seconds();

	bool bSuccess = false;
	if (Cast<UProceduralMeshComponent>(Component))
	{
		bSuccess = RuntimeMeshSamplerPrivate::GatherFromProceduralMesh(Component, OutData, OutError);
	}
	else
	{
		OutError = FString::Printf(TEXT("暂不支持的组件类型：%s（仅支持 ProceduralMeshComponent）"),
			*Component->GetClass()->GetName());
		return false;
	}

	if (!bSuccess)
	{
		return false;
	}

	RuntimeMeshSamplerPrivate::BuildTriangleAliasTable(OutData);

	if (Settings.bBakeColorFromTexture)
	{
		RuntimeMeshSamplerPrivate::BakeVertexColorsFromTexture(Component, Settings, OutData);

		// MR 字块：顶点贴着笔画边缘，逐顶点色会偏灰，改用整块墨芯色
		if (Component->ComponentHasTag(TEXT("CalliMRGlyph")))
		{
			RuntimeMeshSamplerPrivate::ApplyMrInkCoreColor(Component, Settings, OutData);
		}
	}

	UE_LOG(LogRuntimeMeshSampling, Log,
		TEXT("[运行时网格采样] 构建完成：%d 顶点 / %d 三角形，耗时 %.2f ms"),
		OutData.NumVertices(), OutData.NumTriangles(), (FPlatformTime::Seconds() - StartTime) * 1000.0);

	// 诊断：抽样打印前几个三角形的角点法线/切线，用于确认朝向采样数据不是常量
	const auto VecToString = [](const FVector3f& Value)
	{
		return FString::Printf(TEXT("(%.2f,%.2f,%.2f)"), Value.X, Value.Y, Value.Z);
	};
	const bool bHasTangents = OutData.Tangents.Num() == OutData.NumVertices();
	const int32 DumpTriangleCount = FMath::Min(3, OutData.NumTriangles());
	for (int32 Triangle = 0; Triangle < DumpTriangleCount; ++Triangle)
	{
		const int32 I0 = OutData.Indices[Triangle * 3 + 0];
		const int32 I1 = OutData.Indices[Triangle * 3 + 1];
		const int32 I2 = OutData.Indices[Triangle * 3 + 2];
		UE_LOG(LogRuntimeMeshSampling, Log,
			TEXT("[运行时网格采样] 三角形%d 法线=%s %s %s%s"),
			Triangle,
			*VecToString(OutData.Normals[I0]), *VecToString(OutData.Normals[I1]), *VecToString(OutData.Normals[I2]),
			bHasTangents
				? *FString::Printf(TEXT(" 切线=%s %s %s"),
					*VecToString(OutData.Tangents[I0]), *VecToString(OutData.Tangents[I1]), *VecToString(OutData.Tangents[I2]))
				: TEXT(""));
	}
	return true;
}

uint32 FRuntimeMeshSampler::ComputeMeshFingerprint(UPrimitiveComponent* Component)
{
	if (!Component)
	{
		return 0;
	}

	uint32 Hash = GetTypeHash(Component->GetClass()->GetFName());
	if (UProceduralMeshComponent* ProcMesh = Cast<UProceduralMeshComponent>(Component))
	{
		Hash = HashCombine(Hash, uint32(ProcMesh->GetNumSections()));
		for (int32 SectionIndex = 0; SectionIndex < ProcMesh->GetNumSections(); ++SectionIndex)
		{
			if (const FProcMeshSection* Section = ProcMesh->GetProcMeshSection(SectionIndex))
			{
				Hash = HashCombine(Hash, uint32(Section->ProcVertexBuffer.Num()));
				Hash = HashCombine(Hash, uint32(Section->ProcIndexBuffer.Num()));
			}
		}
	}
	return Hash;
}
