// 运行时网格采样数据构建器：把 3D 字迹的 ProceduralMesh 转成 Niagara 可采样的数据
#pragma once

#include "CoreMinimal.h"
#include "NiagaraRuntimeMesh/RuntimeMeshSamplingTypes.h"

class UPrimitiveComponent;

DECLARE_LOG_CATEGORY_EXTERN(LogRuntimeMeshSampling, Log, All);

struct FRuntimeMeshSampler
{
	/**
	 * 从组件构建采样数据。
	 * 支持 UProceduralMeshComponent（本项目的字块是它的子类）；数据在组件局部空间。
	 * 取色策略：优先用源材质贴图按顶点 UV 烘焙，失败时退回源顶点色/白色。
	 */
	static bool BuildFromComponent(UPrimitiveComponent* Component, const FRuntimeMeshSamplingSettings& Settings,
		FRuntimeMeshSamplingData& OutData, FString& OutError);

	/** 轻量指纹：网格顶点/三角形数量变化时返回值变化，用于判断是否需要重建采样数据 */
	static uint32 ComputeMeshFingerprint(UPrimitiveComponent* Component);
};
