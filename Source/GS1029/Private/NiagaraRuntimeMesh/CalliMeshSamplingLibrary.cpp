// 3D 字迹 → Niagara 网格采样：把某个字块的 ProceduralMesh 组件传给粒子系统

#include "NiagaraRuntimeMesh/CalliMeshSamplingLibrary.h"

#include "Components/PrimitiveComponent.h"
#include "Engine/World.h"
#include "NiagaraComponent.h"
#include "NiagaraFunctionLibrary.h"
#include "NiagaraSystem.h"

DEFINE_LOG_CATEGORY_STATIC(LogCalliMeshSampling, Log, All);

namespace
{
	/** 默认对象用户参数名：粒子系统里 Runtime Mesh 接口的 Source Mesh User Parameter 填这个名字 */
	const FName DefaultMeshParameterName(TEXT("User.MeshComponent"));

	FName ResolveParameterName(FName ParameterName)
	{
		return ParameterName.IsNone() ? DefaultMeshParameterName : ParameterName;
	}
}

void UCalliMeshSamplingLibrary::SetSourceMesh(UNiagaraComponent* NiagaraComponent, UPrimitiveComponent* SourceMesh,
	FName ParameterName)
{
	if (!IsValid(NiagaraComponent) || !IsValid(SourceMesh))
	{
		UE_LOG(LogCalliMeshSampling, Warning,
			TEXT("[字迹粒子] SetSourceMesh 参数无效：Niagara=%s，Mesh=%s"),
			IsValid(NiagaraComponent) ? TEXT("有效") : TEXT("空"),
			IsValid(SourceMesh) ? TEXT("有效") : TEXT("空"));
		return;
	}

	const FName ResolvedName = ResolveParameterName(ParameterName);
	NiagaraComponent->SetVariableObject(ResolvedName, SourceMesh);

	UE_LOG(LogCalliMeshSampling, Log,
		TEXT("[字迹粒子] 采样源已绑定：%s → %s（参数 %s）"),
		*SourceMesh->GetName(), *NiagaraComponent->GetName(), *ResolvedName.ToString());
}

UNiagaraComponent* UCalliMeshSamplingLibrary::SpawnMeshParticles(UNiagaraSystem* SystemTemplate,
	UPrimitiveComponent* SourceMesh, bool bAttachToMesh, FVector LocationOffset, FRotator RotationOffset,
	FVector Scale, FName ParameterName)
{
	if (!SystemTemplate || !IsValid(SourceMesh))
	{
		UE_LOG(LogCalliMeshSampling, Warning,
			TEXT("[字迹粒子] SpawnMeshParticles 参数无效：System=%s，Mesh=%s"),
			SystemTemplate ? TEXT("有效") : TEXT("空"),
			IsValid(SourceMesh) ? TEXT("有效") : TEXT("空"));
		return nullptr;
	}

	UNiagaraComponent* Spawned = nullptr;
	if (bAttachToMesh)
	{
		// 先不激活：否则首帧粒子会在 User.MeshComponent 还没绑定时就 spawn，采样不到网格/颜色
		Spawned = UNiagaraFunctionLibrary::SpawnSystemAttached(SystemTemplate, SourceMesh, NAME_None,
			LocationOffset, RotationOffset, EAttachLocation::KeepRelativeOffset, false);
		if (Spawned)
		{
			Spawned->SetRelativeScale3D(Scale);
		}
	}
	else
	{
		const FVector SpawnLocation = SourceMesh->GetComponentLocation()
			+ SourceMesh->GetComponentRotation().RotateVector(LocationOffset);
		const FRotator SpawnRotation = SourceMesh->GetComponentRotation() + RotationOffset;
		Spawned = UNiagaraFunctionLibrary::SpawnSystemAtLocation(SourceMesh, SystemTemplate,
			SpawnLocation, SpawnRotation, Scale, false);
	}

	if (!Spawned)
	{
		UE_LOG(LogCalliMeshSampling, Warning, TEXT("[字迹粒子] 粒子系统创建失败（System=%s）"), *SystemTemplate->GetName());
		return nullptr;
	}

	// 先绑定采样源，再激活：保证第一帧 spawn 的粒子就能拿到网格和颜色
	SetSourceMesh(Spawned, SourceMesh, ParameterName);
	Spawned->Activate();
	return Spawned;
}
