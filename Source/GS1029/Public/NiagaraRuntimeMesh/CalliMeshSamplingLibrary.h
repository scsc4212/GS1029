// 3D 字迹 → Niagara 网格采样：把某个字块的 ProceduralMesh 组件传给粒子系统
// 只提供「传参」这一个能力；粒子数量、消散效果全部在 Niagara 资源里自己搭

#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "CalliMeshSamplingLibrary.generated.h"

class UNiagaraComponent;
class UNiagaraSystem;
class UPrimitiveComponent;

UCLASS()
class GS1029_API UCalliMeshSamplingLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/**
	 * 把采样源网格绑到 Niagara 的对象用户参数上（ParameterName 留空 = User.MeshComponent）。
	 * 粒子系统里 Runtime Mesh 接口的 Source Mesh User Parameter 填同一个名字即可拿到这个网格的三角形/顶点数据。
	 * 什么时候调、给哪个字块调，由你决定（例如某个字块要消散时）。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|Mesh Sampling")
	static void SetSourceMesh(UNiagaraComponent* NiagaraComponent, UPrimitiveComponent* SourceMesh,
		FName ParameterName = NAME_None);

	/**
	 * 生成一个粒子系统实例，并立刻把 SourceMesh 绑上（内部就是 Spawn + SetSourceMesh）。
	 * 返回的组件可以自己保存，用来停止/销毁特效。
	 */
	UFUNCTION(BlueprintCallable, Category = "Calli|Mesh Sampling", meta = (AdvancedDisplay = "ParameterName"))
	static UNiagaraComponent* SpawnMeshParticles(UNiagaraSystem* SystemTemplate, UPrimitiveComponent* SourceMesh,
		bool bAttachToMesh = false, FVector LocationOffset = FVector::ZeroVector,
		FRotator RotationOffset = FRotator::ZeroRotator, FVector Scale = FVector(1.f),
		FName ParameterName = NAME_None);
};
