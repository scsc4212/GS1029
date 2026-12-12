// 运行时网格（本项目的 3D 字迹 ProceduralMesh）表面采样数据
// 供 Niagara 自定义 DataInterface 使用（CPU 与 GPU 模拟共用同一份数据布局）

#pragma once

#include "CoreMinimal.h"
#include "Math/Box.h"
#include "Math/Color.h"

/**
 * 采样数据：顶点按角点拆分（每个三角形 3 个顶点），全部位于网格局部空间。
 * 这样 UV / 法线接缝天然正确，GPU 端只需按索引取值后做重心插值。
 */
struct FRuntimeMeshSamplingData
{
	/** 顶点位置（局部空间） */
	TArray<FVector3f> Positions;
	/** 顶点法线（局部空间，已归一化） */
	TArray<FVector3f> Normals;
	/** 顶点切线（局部空间，已归一化） */
	TArray<FVector3f> Tangents;
	/** 顶点 UV0 */
	TArray<FVector2f> UVs;
	/** 逐顶点颜色（线性空间；字块网格没有顶点色，默认白色，可按需开贴图烘焙） */
	TArray<FLinearColor> Colors;
	/** 索引，每 3 个构成一个三角形 */
	TArray<int32> Indices;
	/** 每个三角形的面积加权采样表：每三角形 2 个 uint（[0] 概率位模式、[1] alias 索引） */
	TArray<uint32> TriangleProbAlias;
	/** 逐三角形材质槽（与 GPU 无关，仅 CPU 侧取色用） */
	TArray<int32> TriangleMaterialSlot;
	/** 局部空间包围盒 */
	FBox LocalBounds = FBox(ForceInit);

	int32 NumVertices() const { return Positions.Num(); }
	int32 NumTriangles() const { return Indices.Num() / 3; }
	bool HasColors() const { return Colors.Num() > 0 && Colors.Num() == Positions.Num(); }
	bool HasUniformSampling() const { return NumTriangles() > 0 && TriangleProbAlias.Num() == NumTriangles() * 2; }
	bool IsValid() const { return NumVertices() > 0 && Normals.Num() == NumVertices() && Tangents.Num() == NumVertices() && NumTriangles() > 0; }

	void Reset()
	{
		Positions.Reset();
		Normals.Reset();
		Tangents.Reset();
		UVs.Reset();
		Colors.Reset();
		Indices.Reset();
		TriangleProbAlias.Reset();
		TriangleMaterialSlot.Reset();
		LocalBounds.Init();
	}
};

/** 采样数据构建设置 */
struct FRuntimeMeshSamplingSettings
{
	/** 用源材质贴图按顶点 UV 烘焙逐顶点颜色（字块网格没有顶点色，靠这一步才能让粒子取到网格对应位置的颜色） */
	bool bBakeColorFromTexture = true;
	/** 指定取色贴图参数名，留空则按名字启发式挑选 */
	FName ColorTextureParameterName;
	/** glTF 与 UE 的 V 方向差异导致颜色上下错位时打开 */
	bool bFlipSurfaceV = false;
};

/** CPU 侧采样查询（与 GPU HLSL 保持同样的数学） */
namespace RuntimeMeshSampling
{
	/** 重心插值：BaryCoord 对应 (V0, V1, V2) 的权重 */
	FORCEINLINE FVector3f BarycentricInterpolate(const FVector3f& BaryCoord, const FVector3f& V0, const FVector3f& V1, const FVector3f& V2)
	{
		return V0 * BaryCoord.X + V1 * BaryCoord.Y + V2 * BaryCoord.Z;
	}

	/** 三角形内均匀随机重心坐标（与 GPU 端 NiagaraRandomBaryCoord 同构） */
	FORCEINLINE FVector3f RandomBarycentricCoord(float R0, float R1)
	{
		const float Sqrt0 = FMath::Sqrt(R0);
		return FVector3f(1.0f - Sqrt0, Sqrt0 * (1.0f - R1), R1 * Sqrt0);
	}

	/** 面积加权随机三角形（别名表，O(1)），返回 -1 表示数据无效 */
	FORCEINLINE int32 SampleTriangleIndex(const FRuntimeMeshSamplingData& Data, float R0, float R1)
	{
		const int32 NumTriangles = Data.NumTriangles();
		if (NumTriangles <= 0)
		{
			return INDEX_NONE;
		}
		int32 Index = FMath::Clamp(int32(R0 * float(NumTriangles)), 0, NumTriangles - 1);
		if (Data.HasUniformSampling())
		{
			const float Probability = FMath::AsFloat(Data.TriangleProbAlias[Index * 2 + 0]);
			if (R1 > Probability)
			{
				Index = int32(Data.TriangleProbAlias[Index * 2 + 1]);
			}
		}
		return FMath::Clamp(Index, 0, NumTriangles - 1);
	}

	/** 在三角形上插值出位置/法线/切线/UV/颜色（局部空间） */
	inline void SampleTriangleLocal(const FRuntimeMeshSamplingData& Data, int32 Triangle, const FVector3f& BaryCoord,
		FVector3f& OutPosition, FVector3f& OutNormal, FVector3f& OutTangent, FVector2f& OutUV, FLinearColor& OutColor)
	{
		const int32 NumTriangles = Data.NumTriangles();
		if (NumTriangles <= 0)
		{
			OutPosition = FVector3f::ZeroVector;
			OutNormal = FVector3f(0.0f, 0.0f, 1.0f);
			OutTangent = FVector3f(1.0f, 0.0f, 0.0f);
			OutUV = FVector2f::ZeroVector;
			OutColor = FLinearColor::White;
			return;
		}

		Triangle = FMath::Clamp(Triangle, 0, NumTriangles - 1);

		const int32 I0 = Data.Indices[Triangle * 3 + 0];
		const int32 I1 = Data.Indices[Triangle * 3 + 1];
		const int32 I2 = Data.Indices[Triangle * 3 + 2];

		OutPosition = BarycentricInterpolate(BaryCoord, Data.Positions[I0], Data.Positions[I1], Data.Positions[I2]);
		OutNormal = BarycentricInterpolate(BaryCoord, Data.Normals[I0], Data.Normals[I1], Data.Normals[I2]).GetSafeNormal();
		OutTangent = BarycentricInterpolate(BaryCoord, Data.Tangents[I0], Data.Tangents[I1], Data.Tangents[I2]).GetSafeNormal();
		OutUV = Data.UVs.Num() > 0
			? Data.UVs[I0] * BaryCoord.X + Data.UVs[I1] * BaryCoord.Y + Data.UVs[I2] * BaryCoord.Z
			: FVector2f::ZeroVector;
		OutColor = Data.HasColors()
			? FLinearColor(
				Data.Colors[I0].R * BaryCoord.X + Data.Colors[I1].R * BaryCoord.Y + Data.Colors[I2].R * BaryCoord.Z,
				Data.Colors[I0].G * BaryCoord.X + Data.Colors[I1].G * BaryCoord.Y + Data.Colors[I2].G * BaryCoord.Z,
				Data.Colors[I0].B * BaryCoord.X + Data.Colors[I1].B * BaryCoord.Y + Data.Colors[I2].B * BaryCoord.Z,
				Data.Colors[I0].A * BaryCoord.X + Data.Colors[I1].A * BaryCoord.Y + Data.Colors[I2].A * BaryCoord.Z)
			: FLinearColor::White;
	}
}
