// 运行时网格采样 Data Interface 实现（CPU VM + GPU Shader 双路）

#include "NiagaraRuntimeMesh/NiagaraDataInterfaceRuntimeMesh.h"

#include "NiagaraShaderParametersBuilder.h"
#include "NiagaraSystemInstance.h"
#include "NiagaraComponent.h"
#include "NiagaraParameterStore.h"
#include "NiagaraTypeRegistry.h"
#include "NiagaraRenderer.h"
#include "NiagaraCompileHashVisitor.h"
#include "RHIUtilities.h"
#include "VectorVM.h"
#include "RuntimeMeshSampler.h"

#include "Components/PrimitiveComponent.h"
#include "Containers/ResourceArray.h"

namespace RuntimeMeshDILocal
{
	static const FName IsValidName("IsValid");
	static const FName GetVertexCountName("GetVertexCount");
	static const FName GetTriangleCountName("GetTriangleCount");
	static const FName IsValidTriangleName("IsValidTriangle");
	static const FName RandomTriangleName("RandomTriangle");
	static const FName RandomTriangleNearPointsName("RandomTriangleNearPoints");
	static const FName GetTriangleIndicesName("GetTriangleIndices");
	static const FName GetTriangleName("GetTriangle");
	static const FName GetTriangleWSName("GetTriangleWS");
	static const FName GetTriangleOrientationName("GetTriangleOrientation");
	static const FName GetTriangleOrientationWSName("GetTriangleOrientationWS");
	static const FName GetTriangleColorName("GetTriangleColor");
	static const FName GetTriangleUVName("GetTriangleUV");
	static const FName GetMeshBoundsWSName("GetMeshBoundsWS");

	/** GPU 侧 HLSL 模板（工程 Shaders 目录映射为 /Project） */
	static const TCHAR* TemplateShaderFile = TEXT("/Project/Private/NiagaraDataInterfaceRuntimeMeshTemplate.ush");

	/** RandomTriangleNearPoints 的拒绝采样最大尝试次数（CPU/GPU 保持一致） */
	static constexpr int32 NearPointSampleAttempts = 16;

	/** 接口上没有显式填绑定时使用的默认用户参数名，与 UCalliMeshSamplingLibrary 的默认值保持一致 */
	static const FName DefaultSourceMeshParameterName("User.MeshComponent");

	BEGIN_SHADER_PARAMETER_STRUCT(FShaderParameters,)
		SHADER_PARAMETER(int,		NumVertices)
		SHADER_PARAMETER(int,		NumTriangles)
		SHADER_PARAMETER(uint32,	HasColors)
		SHADER_PARAMETER(uint32,	HasUniformSampling)
		SHADER_PARAMETER_SRV(Buffer<uint>,		IndexBuffer)
		SHADER_PARAMETER_SRV(Buffer<float>,		PositionBuffer)
		SHADER_PARAMETER_SRV(Buffer<float>,		NormalBuffer)
		SHADER_PARAMETER_SRV(Buffer<float>,		TangentBuffer)
		SHADER_PARAMETER_SRV(Buffer<float2>,	UVBuffer)
		SHADER_PARAMETER_SRV(Buffer<float4>,	ColorBuffer)
		SHADER_PARAMETER_SRV(Buffer<uint>,			TriangleSamplerBuffer)
		SHADER_PARAMETER(FMatrix44f,	LocalToWorld)
		SHADER_PARAMETER(FMatrix44f,	LocalToWorldInverseTransposed)
		SHADER_PARAMETER(FVector3f,		MeshBoundsWSCenter)
		SHADER_PARAMETER(FVector3f,		MeshBoundsWSExtents)
	END_SHADER_PARAMETER_STRUCT()

	/** 游戏线程侧的每实例数据 */
	struct FInstanceData_GameThread
	{
		FNiagaraParameterDirectBinding<UObject*> SourceMeshBinding;
		TWeakObjectPtr<UPrimitiveComponent> ResolvedComponent;
		FRuntimeMeshSamplingData MeshData;
		FMatrix44f LocalToWorld = FMatrix44f::Identity;
		FMatrix44f LocalToWorldInverseTransposed = FMatrix44f::Identity;
		FVector3f BoundsCenter = FVector3f::ZeroVector;
		FVector3f BoundsExtents = FVector3f::ZeroVector;
		uint32 MeshFingerprint = 0;
		uint32 DataVersion = 0;
		/** 只在 GPU 使用时不保留 CPU 采样数据，节省内存 */
		bool bGpuOnly = false;
		/** 诊断用：避免无采样源/构建失败的日志刷屏 */
		bool bLoggedMissingSource = false;
		FString LastBuildError;
	};

	/** 游戏线程 → 渲染线程的小数据（矩阵 / 包围盒） */
	struct FInstanceData_ToRT
	{
		FMatrix44f LocalToWorld = FMatrix44f::Identity;
		FMatrix44f LocalToWorldInverseTransposed = FMatrix44f::Identity;
		FVector3f BoundsCenter = FVector3f::ZeroVector;
		FVector3f BoundsExtents = FVector3f::ZeroVector;
	};

	/** 渲染线程侧的每实例数据（持有网格采样数据的 GPU Buffer） */
	struct FInstanceData_RenderThread
	{
		FReadBuffer IndexBuffer;
		FReadBuffer PositionBuffer;
		FReadBuffer NormalBuffer;
		FReadBuffer TangentBuffer;
		FReadBuffer UVBuffer;
		FReadBuffer ColorBuffer;
		FReadBuffer TriangleSamplerBuffer;

		int32 NumVertices = 0;
		int32 NumTriangles = 0;
		uint32 HasColors = 0;
		uint32 HasUniformSampling = 0;

		FMatrix44f LocalToWorld = FMatrix44f::Identity;
		FMatrix44f LocalToWorldInverseTransposed = FMatrix44f::Identity;
		FVector3f BoundsCenter = FVector3f::ZeroVector;
		FVector3f BoundsExtents = FVector3f::ZeroVector;

		void Release()
		{
			IndexBuffer.Release();
			PositionBuffer.Release();
			NormalBuffer.Release();
			TangentBuffer.Release();
			UVBuffer.Release();
			ColorBuffer.Release();
			TriangleSamplerBuffer.Release();
			NumVertices = 0;
			NumTriangles = 0;
			HasColors = 0;
			HasUniformSampling = 0;
		}
	};

	struct FNDIProxy : public FNiagaraDataInterfaceProxy
	{
		virtual int32 PerInstanceDataPassedToRenderThreadSize() const override
		{
			return sizeof(FInstanceData_ToRT);
		}

		virtual void ConsumePerInstanceDataFromGameThread(void* InFromGameThreadData, const FNiagaraSystemInstanceID& InstanceID) override
		{
			check(IsInRenderingThread());
			FInstanceData_ToRT* FromGameThread = static_cast<FInstanceData_ToRT*>(InFromGameThreadData);
			FInstanceData_RenderThread& RenderThreadData = InstanceData_RT.FindOrAdd(InstanceID);

			RenderThreadData.LocalToWorld = FromGameThread->LocalToWorld;
			RenderThreadData.LocalToWorldInverseTransposed = FromGameThread->LocalToWorldInverseTransposed;
			RenderThreadData.BoundsCenter = FromGameThread->BoundsCenter;
			RenderThreadData.BoundsExtents = FromGameThread->BoundsExtents;

			FromGameThread->~FInstanceData_ToRT();
		}

		TMap<FNiagaraSystemInstanceID, FInstanceData_RenderThread> InstanceData_RT;
	};

	/** 在渲染线程把采样数据上传成 RHI Buffer（一次构建只做一次） */
	static void UploadMeshData_RT(FRHICommandListBase& RHICmdList, FInstanceData_RenderThread& RTData, const FRuntimeMeshSamplingData& Data)
	{
		RTData.Release();

		RTData.NumVertices = Data.NumVertices();
		RTData.NumTriangles = Data.NumTriangles();
		RTData.HasColors = Data.HasColors() ? 1u : 0u;
		RTData.HasUniformSampling = Data.HasUniformSampling() ? 1u : 0u;

		if (Data.NumVertices() > 0)
		{
			FResourceArrayUploadArrayView PositionArray(Data.Positions.GetData(), Data.Positions.Num() * sizeof(FVector3f));
			RTData.PositionBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_Positions"), sizeof(float), Data.Positions.Num() * 3, PF_R32_FLOAT, BUF_Static, &PositionArray);

			FResourceArrayUploadArrayView NormalArray(Data.Normals.GetData(), Data.Normals.Num() * sizeof(FVector3f));
			RTData.NormalBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_Normals"), sizeof(float), Data.Normals.Num() * 3, PF_R32_FLOAT, BUF_Static, &NormalArray);

			FResourceArrayUploadArrayView TangentArray(Data.Tangents.GetData(), Data.Tangents.Num() * sizeof(FVector3f));
			RTData.TangentBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_Tangents"), sizeof(float), Data.Tangents.Num() * 3, PF_R32_FLOAT, BUF_Static, &TangentArray);

			if (Data.UVs.Num() > 0)
			{
				FResourceArrayUploadArrayView UVArray(Data.UVs.GetData(), Data.UVs.Num() * sizeof(FVector2f));
				RTData.UVBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_UVs"), sizeof(FVector2f), Data.UVs.Num(), PF_G32R32F, BUF_Static, &UVArray);
			}

			if (Data.HasColors())
			{
				FResourceArrayUploadArrayView ColorArray(Data.Colors.GetData(), Data.Colors.Num() * sizeof(FLinearColor));
				RTData.ColorBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_Colors"), sizeof(FLinearColor), Data.Colors.Num(), PF_A32B32G32R32F, BUF_Static, &ColorArray);
			}
		}

		if (Data.NumTriangles() > 0)
		{
			FResourceArrayUploadArrayView IndexArray(Data.Indices.GetData(), Data.Indices.Num() * sizeof(int32));
			RTData.IndexBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_Indices"), sizeof(uint32), Data.Indices.Num(), PF_R32_UINT, BUF_Static, &IndexArray);

			if (Data.HasUniformSampling())
			{
				FResourceArrayUploadArrayView SamplerArray(Data.TriangleProbAlias.GetData(), Data.TriangleProbAlias.Num() * sizeof(uint32));
				RTData.TriangleSamplerBuffer.Initialize(RHICmdList, TEXT("RuntimeMesh_TriangleSampler"), sizeof(uint32), Data.TriangleProbAlias.Num(), PF_R32_UINT, BUF_Static, &SamplerArray);
			}
		}
	}

	/** 无有效网格数据时的安全默认值（dummy SRV + 单位矩阵），避免 GPU 读到未初始化内存 */
	static void SetDefaultShaderParameters(FShaderParameters& Out)
	{
		FMemory::Memzero(&Out, sizeof(FShaderParameters));
		Out.IndexBuffer = FNiagaraRenderer::GetDummyUIntBuffer();
		Out.PositionBuffer = FNiagaraRenderer::GetDummyFloatBuffer();
		Out.NormalBuffer = FNiagaraRenderer::GetDummyFloatBuffer();
		Out.TangentBuffer = FNiagaraRenderer::GetDummyFloatBuffer();
		Out.UVBuffer = FNiagaraRenderer::GetDummyFloat2Buffer();
		Out.ColorBuffer = FNiagaraRenderer::GetDummyWhiteColorBuffer();
		Out.TriangleSamplerBuffer = FNiagaraRenderer::GetDummyUIntBuffer();
		Out.LocalToWorld = FMatrix44f::Identity;
		Out.LocalToWorldInverseTransposed = FMatrix44f::Identity;
	}

	/** CPU 侧行向量约定（与 HLSL mul(float4(V,1), M) 一致） */
	FORCEINLINE FVector3f TransformPosition(const FMatrix44f& Matrix, const FVector3f& Position)
	{
		return FVector3f(
			Position.X * Matrix.M[0][0] + Position.Y * Matrix.M[1][0] + Position.Z * Matrix.M[2][0] + Matrix.M[3][0],
			Position.X * Matrix.M[0][1] + Position.Y * Matrix.M[1][1] + Position.Z * Matrix.M[2][1] + Matrix.M[3][1],
			Position.X * Matrix.M[0][2] + Position.Y * Matrix.M[1][2] + Position.Z * Matrix.M[2][2] + Matrix.M[3][2]);
	}

	FORCEINLINE FVector3f TransformVector(const FMatrix44f& Matrix, const FVector3f& Vector)
	{
		return FVector3f(
			Vector.X * Matrix.M[0][0] + Vector.Y * Matrix.M[1][0] + Vector.Z * Matrix.M[2][0],
			Vector.X * Matrix.M[0][1] + Vector.Y * Matrix.M[1][1] + Vector.Z * Matrix.M[2][1],
			Vector.X * Matrix.M[0][2] + Vector.Y * Matrix.M[1][2] + Vector.Z * Matrix.M[2][2]);
	}

	/**
	 * 由法线/切线构造正交基：X = 法线、Y = 切线、Z = 副切线（右手系，X × Y = Z）。
	 * 与引擎 Particles.MeshOrientation 的约定一致，故可直接配 AlignSpriteToMeshOrientation 模块的默认值使用。
	 */
	FORCEINLINE void ComputeTriangleAxes(const FVector3f& InNormal, const FVector3f& InTangent, FVector3f& OutX, FVector3f& OutY, FVector3f& OutZ)
	{
		OutX = InNormal.GetSafeNormal();
		if (OutX.IsNearlyZero())
		{
			OutX = FVector3f(0.0f, 0.0f, 1.0f);
		}

		FVector3f Tangent = InTangent.GetSafeNormal();
		Tangent -= OutX * FVector3f::DotProduct(Tangent, OutX);
		if (!Tangent.Normalize())
		{
			Tangent = FVector3f::CrossProduct(OutX, FVector3f(0.0f, 0.0f, 1.0f)).GetSafeNormal();
			if (Tangent.IsNearlyZero())
			{
				Tangent = FVector3f::CrossProduct(OutX, FVector3f(0.0f, 1.0f, 0.0f)).GetSafeNormal();
			}
			if (Tangent.IsNearlyZero())
			{
				Tangent = FVector3f(1.0f, 0.0f, 0.0f);
			}
		}

		OutY = Tangent;
		OutZ = FVector3f::CrossProduct(OutX, OutY);
	}

	/** 由正交基构造四元数（UE 约定：矩阵的行是该基的像） */
	FORCEINLINE FQuat4f OrientationFromAxes(const FVector3f& AxisX, const FVector3f& AxisY, const FVector3f& AxisZ)
	{
		FMatrix44f Matrix = FMatrix44f::Identity;
		Matrix.M[0][0] = AxisX.X; Matrix.M[0][1] = AxisX.Y; Matrix.M[0][2] = AxisX.Z;
		Matrix.M[1][0] = AxisY.X; Matrix.M[1][1] = AxisY.Y; Matrix.M[1][2] = AxisY.Z;
		Matrix.M[2][0] = AxisZ.X; Matrix.M[2][1] = AxisZ.Y; Matrix.M[2][2] = AxisZ.Z;
		return FQuat4f(Matrix);
	}
}

UNiagaraDataInterfaceRuntimeMesh::UNiagaraDataInterfaceRuntimeMesh(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, SourceMeshComponent(nullptr)
	, bBakeColorFromTexture(true)
	, ColorTextureParameterName(TEXT("ImageTex"))
	, bFlipSurfaceV(false)
	, bRebuildEveryTick(false)
{
	Proxy.Reset(new RuntimeMeshDILocal::FNDIProxy());
}

void UNiagaraDataInterfaceRuntimeMesh::PostInitProperties()
{
	Super::PostInitProperties();

	if (!SourceMeshUserParameter.Parameter.IsValid())
	{
		SourceMeshUserParameter.Parameter =
			FNiagaraVariable(FNiagaraTypeDefinition::GetUObjectDef(), RuntimeMeshDILocal::DefaultSourceMeshParameterName);
	}

	if (HasAnyFlags(RF_ClassDefaultObject))
	{
		ENiagaraTypeRegistryFlags DIFlags =
			ENiagaraTypeRegistryFlags::AllowAnyVariable |
			ENiagaraTypeRegistryFlags::AllowParameter;
		FNiagaraTypeRegistry::Register(FNiagaraTypeDefinition(GetClass()), DIFlags);
	}
}

FNiagaraVariable UNiagaraDataInterfaceRuntimeMesh::GetEffectiveSourceVariable() const
{
	using namespace RuntimeMeshDILocal;

	// 资产里这个绑定可能是空的（旧资产或没手动选），此时按默认名去解析，避免"有绑定却没生效"
	if (SourceMeshUserParameter.Parameter.IsValid())
	{
		return SourceMeshUserParameter.Parameter;
	}
	return FNiagaraVariable(FNiagaraTypeDefinition::GetUObjectDef(), DefaultSourceMeshParameterName);
}

bool UNiagaraDataInterfaceRuntimeMesh::InitPerInstanceData(void* PerInstanceData, FNiagaraSystemInstance* SystemInstance)
{
	using namespace RuntimeMeshDILocal;

	const FNiagaraVariable SourceVariable = GetEffectiveSourceVariable();

	// 系统里声明这个 User 参数时可能选的是具体类（如 ProceduralMeshComponent），而这里默认按 UObject 类型绑定。
	// 参数存储按“名字 + 类型”精确匹配，所以先按名字找到实际声明的类型，避免类型不一致导致绑定静默失效。
	FNiagaraParameterStore& InstanceParameters = SystemInstance->GetInstanceParameters();
	FNiagaraVariable BindVariable = SourceVariable;
	if (const FNiagaraVariableWithOffset* DeclaredVariable = InstanceParameters.FindParameterVariable(SourceVariable, /*IgnoreType=*/true))
	{
		if (DeclaredVariable->GetType().IsUObject())
		{
			BindVariable = FNiagaraVariable(DeclaredVariable->GetType(), SourceVariable.GetName());
		}
		else
		{
			UE_LOG(LogRuntimeMeshSampling, Warning,
				TEXT("[运行时网格采样] 用户参数 %s 的类型是 %s，不是 Object 类型，无法绑定采样源（请在 Niagara 系统里把该参数类型改成 Object）"),
				*SourceVariable.GetName().ToString(),
				*DeclaredVariable->GetType().GetName());
		}
	}

	FInstanceData_GameThread* InstanceData = new (PerInstanceData) FInstanceData_GameThread();
	InstanceData->SourceMeshBinding.Init(InstanceParameters, BindVariable);
	InstanceData->bGpuOnly = IsUsedWithGPUScript() && !IsUsedWithCPUScript();
	InstanceData->ResolvedComponent = SourceMeshComponent;

	UE_LOG(LogRuntimeMeshSampling, Log,
		TEXT("[运行时网格采样] DI 初始化：用户参数绑定=%s（类型=%s，已绑定=%d），直接指定的组件=%s，CPU=%d，GPU=%d"),
		*BindVariable.GetName().ToString(),
		*BindVariable.GetType().GetName(),
		InstanceData->SourceMeshBinding.IsBound() ? 1 : 0,
		SourceMeshComponent ? *SourceMeshComponent->GetName() : TEXT("None"),
		IsUsedWithCPUScript() ? 1 : 0,
		IsUsedWithGPUScript() ? 1 : 0);
	return true;
}

void UNiagaraDataInterfaceRuntimeMesh::DestroyPerInstanceData(void* PerInstanceData, FNiagaraSystemInstance* SystemInstance)
{
	using namespace RuntimeMeshDILocal;

	if (FInstanceData_GameThread* InstanceData = static_cast<FInstanceData_GameThread*>(PerInstanceData))
	{
		InstanceData->~FInstanceData_GameThread();
	}

	ENQUEUE_RENDER_COMMAND(FNDIRuntimeMeshDestroy)(
		[DataInterfaceProxy = GetProxyAs<FNDIProxy>(), InstanceID = SystemInstance->GetId()](FRHICommandListImmediate& RHICmdList)
		{
			if (FInstanceData_RenderThread* RTData = DataInterfaceProxy->InstanceData_RT.Find(InstanceID))
			{
				RTData->Release();
			}
			DataInterfaceProxy->InstanceData_RT.Remove(InstanceID);
		});
}

int32 UNiagaraDataInterfaceRuntimeMesh::PerInstanceDataSize() const
{
	return sizeof(RuntimeMeshDILocal::FInstanceData_GameThread);
}

bool UNiagaraDataInterfaceRuntimeMesh::PerInstanceTick(void* PerInstanceData, FNiagaraSystemInstance* SystemInstance, float DeltaSeconds)
{
	using namespace RuntimeMeshDILocal;

	FInstanceData_GameThread* InstanceData = static_cast<FInstanceData_GameThread*>(PerInstanceData);
	if (!InstanceData)
	{
		return false;
	}

	// 解析采样源：优先用户参数绑定；其次“挂载父组件”（SpawnMeshParticles 的 bAttachToMesh 会挂在字块上）；最后接口上的直接引用
	UPrimitiveComponent* Component = nullptr;
	UObject* BoundObject = nullptr;
	if (InstanceData->SourceMeshBinding.IsBound())
	{
		BoundObject = InstanceData->SourceMeshBinding.GetValue();
		Component = Cast<UPrimitiveComponent>(BoundObject);
	}
	if (!Component)
	{
		// 没有绑定参数时，直接看这个粒子系统挂在哪：SpawnMeshParticles(bAttachToMesh=true) 会把它挂到字块组件上
		if (USceneComponent* AttachComponent = SystemInstance->GetAttachComponent())
		{
			USceneComponent* ParentComponent = AttachComponent;
			if (Cast<UNiagaraComponent>(ParentComponent))
			{
				ParentComponent = ParentComponent->GetAttachParent();
			}
			Component = Cast<UPrimitiveComponent>(ParentComponent);
		}
	}
	if (!Component)
	{
		Component = SourceMeshComponent;
	}

	if (!Component)
	{
		if (!InstanceData->bLoggedMissingSource)
		{
			InstanceData->bLoggedMissingSource = true;

			UE_LOG(LogRuntimeMeshSampling, Warning,
				TEXT("[运行时网格采样] 没有采样源：绑定参数=%s（当前值=%s，绑定有效=%d），也没有挂载在可采样的组件上。")
				TEXT("用 UCalliMeshSamplingLibrary::SpawnMeshParticles(..., bAttachToMesh=true) 挂到字块上，或在系统里声明 User 参数并调用 SetSourceMesh"),
				*GetEffectiveSourceVariable().GetName().ToString(),
				BoundObject ? *BoundObject->GetName() : TEXT("None"),
				InstanceData->SourceMeshBinding.IsBound() ? 1 : 0);
		}
		return false;
	}
	InstanceData->bLoggedMissingSource = false;

	// 变换与包围盒每帧刷新（网格本身通常不需要重建）
	const FTransform& ComponentTransform = Component->GetComponentTransform();
	const FMatrix ComponentMatrix = ComponentTransform.ToMatrixWithScale();
	InstanceData->LocalToWorld = FMatrix44f(ComponentMatrix);
	InstanceData->LocalToWorldInverseTransposed = FMatrix44f(ComponentMatrix.Inverse().GetTransposed());
	InstanceData->BoundsCenter = FVector3f(Component->Bounds.Origin);
	InstanceData->BoundsExtents = FVector3f(Component->Bounds.BoxExtent);

	const uint32 Fingerprint = FRuntimeMeshSampler::ComputeMeshFingerprint(Component);
	const bool bComponentChanged = (InstanceData->ResolvedComponent.Get() != Component);
	const bool bMeshChanged = (Fingerprint != InstanceData->MeshFingerprint);

	if (!bComponentChanged && !bMeshChanged && !bRebuildEveryTick)
	{
		return false;
	}

	FRuntimeMeshSamplingSettings Settings;
	Settings.bBakeColorFromTexture = bBakeColorFromTexture;
	Settings.ColorTextureParameterName = ColorTextureParameterName;
	Settings.bFlipSurfaceV = bFlipSurfaceV;

	FRuntimeMeshSamplingData NewData;
	FString Error;
	if (!FRuntimeMeshSampler::BuildFromComponent(Component, Settings, NewData, Error))
	{
		// 组件已换但网格还没建好（例如字块网格正在生成），下次 Tick 再试；错误只在变化时打印，避免刷屏
		if (InstanceData->LastBuildError != Error)
		{
			InstanceData->LastBuildError = Error;
			UE_LOG(LogRuntimeMeshSampling, Warning,
				TEXT("[运行时网格采样] 构建采样数据失败：%s（组件 %s，类型 %s）"),
				*Error, *Component->GetName(), *Component->GetClass()->GetName());
		}
		if (bComponentChanged)
		{
			InstanceData->ResolvedComponent = nullptr;
			InstanceData->MeshFingerprint = 0;
		}
		return false;
	}
	InstanceData->LastBuildError.Reset();

	if (bComponentChanged)
	{
		UE_LOG(LogRuntimeMeshSampling, Log,
			TEXT("[运行时网格采样] 采样源已解析：%s（%s），局部包围盒 Min=%s Max=%s"),
			*Component->GetName(), *Component->GetClass()->GetName(),
			*NewData.LocalBounds.Min.ToString(), *NewData.LocalBounds.Max.ToString());
	}

	InstanceData->ResolvedComponent = Component;
	InstanceData->MeshFingerprint = Fingerprint;
	++InstanceData->DataVersion;

	if (!InstanceData->bGpuOnly)
	{
		InstanceData->MeshData = NewData;
	}

	if (IsUsedWithGPUScript())
	{
		TSharedPtr<FRuntimeMeshSamplingData, ESPMode::ThreadSafe> UploadData =
			MakeShared<FRuntimeMeshSamplingData, ESPMode::ThreadSafe>(MoveTemp(NewData));

		ENQUEUE_RENDER_COMMAND(FNDIRuntimeMeshUpload)(
			[DataInterfaceProxy = GetProxyAs<FNDIProxy>(), InstanceID = SystemInstance->GetId(), UploadData](FRHICommandListImmediate& RHICmdList)
			{
				FInstanceData_RenderThread& RTData = DataInterfaceProxy->InstanceData_RT.FindOrAdd(InstanceID);
				UploadMeshData_RT(RHICmdList, RTData, *UploadData);

				// 诊断：上传到渲染线程的颜色数据（只打印前几次，避免刷屏）
				static int32 UploadLogCount = 0;
				if (UploadLogCount++ < 5)
				{
					const FLinearColor FirstColor = UploadData->Colors.Num() > 0
						? UploadData->Colors[0] : FLinearColor::White;
					UE_LOG(LogRuntimeMeshSampling, Warning,
						TEXT("[运行时网格采样] 上传 GPU 数据：顶点=%d 三角形=%d HasColors=%d 颜色数=%d 首色=(%.3f,%.3f,%.3f,%.3f)"),
						RTData.NumVertices, RTData.NumTriangles, static_cast<int32>(RTData.HasColors),
						UploadData->Colors.Num(), FirstColor.R, FirstColor.G, FirstColor.B, FirstColor.A);
				}
			});
	}

	return false;
}

void UNiagaraDataInterfaceRuntimeMesh::ProvidePerInstanceDataForRenderThread(void* DataForRenderThread, void* PerInstanceData, const FNiagaraSystemInstanceID& SystemInstance)
{
	using namespace RuntimeMeshDILocal;

	const FInstanceData_GameThread* InstanceData = static_cast<const FInstanceData_GameThread*>(PerInstanceData);
	FInstanceData_ToRT* ToRenderThread = new (DataForRenderThread) FInstanceData_ToRT();

	ToRenderThread->LocalToWorld = InstanceData->LocalToWorld;
	ToRenderThread->LocalToWorldInverseTransposed = InstanceData->LocalToWorldInverseTransposed;
	ToRenderThread->BoundsCenter = InstanceData->BoundsCenter;
	ToRenderThread->BoundsExtents = InstanceData->BoundsExtents;
}

void UNiagaraDataInterfaceRuntimeMesh::BuildShaderParameters(FNiagaraShaderParametersBuilder& ShaderParametersBuilder) const
{
	ShaderParametersBuilder.AddNestedStruct<RuntimeMeshDILocal::FShaderParameters>();
}

void UNiagaraDataInterfaceRuntimeMesh::SetShaderParameters(const FNiagaraDataInterfaceSetShaderParametersContext& Context) const
{
	using namespace RuntimeMeshDILocal;

	// 注意：GetParameterNestedStruct 必须恰好推进一次，顺序与 BuildShaderParameters 一致，
	// 否则同一 Shader 里其它 DI 的参数会错位。
	FShaderParameters* ShaderParameters = Context.GetParameterNestedStruct<FShaderParameters>();

	const FNDIProxy& DataInterfaceProxy = Context.GetProxy<FNDIProxy>();
	const FInstanceData_RenderThread* InstanceData = DataInterfaceProxy.InstanceData_RT.Find(Context.GetSystemInstanceID());
	if (!InstanceData)
	{
		SetDefaultShaderParameters(*ShaderParameters);

		// 诊断：GPU 侧还没拿到上传数据（只打印前几次，避免刷屏）
		static int32 MissingDataLogCount = 0;
		if (MissingDataLogCount++ < 3)
		{
			UE_LOG(LogRuntimeMeshSampling, Warning,
				TEXT("[运行时网格采样] GPU 设置参数时还没有网格数据（第 %d 次）：说明网格数据没有上传到渲染线程"),
				MissingDataLogCount);
		}
		return;
	}

	ShaderParameters->NumVertices = InstanceData->NumVertices;
	ShaderParameters->NumTriangles = InstanceData->NumTriangles;
	ShaderParameters->HasColors = InstanceData->HasColors;
	ShaderParameters->HasUniformSampling = InstanceData->HasUniformSampling;

	// 诊断：GPU 侧颜色缓冲是否真的绑定上了（只打印前几次，避免刷屏）
	static int32 ColorParamLogCount = 0;
	if (ColorParamLogCount++ < 5)
	{
		UE_LOG(LogRuntimeMeshSampling, Warning,
			TEXT("[运行时网格采样] GPU 参数：顶点=%d 三角形=%d HasColors=%d 颜色缓冲=%s"),
			InstanceData->NumVertices, InstanceData->NumTriangles, static_cast<int32>(InstanceData->HasColors),
			InstanceData->ColorBuffer.SRV.IsValid() ? TEXT("有效") : TEXT("无效"));
	}
	ShaderParameters->IndexBuffer = InstanceData->IndexBuffer.SRV.IsValid() ? InstanceData->IndexBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyUIntBuffer();
	ShaderParameters->PositionBuffer = InstanceData->PositionBuffer.SRV.IsValid() ? InstanceData->PositionBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyFloatBuffer();
	ShaderParameters->NormalBuffer = InstanceData->NormalBuffer.SRV.IsValid() ? InstanceData->NormalBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyFloatBuffer();
	ShaderParameters->TangentBuffer = InstanceData->TangentBuffer.SRV.IsValid() ? InstanceData->TangentBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyFloatBuffer();
	ShaderParameters->UVBuffer = InstanceData->UVBuffer.SRV.IsValid() ? InstanceData->UVBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyFloat2Buffer();
	ShaderParameters->ColorBuffer = InstanceData->ColorBuffer.SRV.IsValid() ? InstanceData->ColorBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyWhiteColorBuffer();
	ShaderParameters->TriangleSamplerBuffer = InstanceData->TriangleSamplerBuffer.SRV.IsValid() ? InstanceData->TriangleSamplerBuffer.SRV.GetReference() : FNiagaraRenderer::GetDummyUIntBuffer();
	ShaderParameters->LocalToWorld = InstanceData->LocalToWorld;
	ShaderParameters->LocalToWorldInverseTransposed = InstanceData->LocalToWorldInverseTransposed;
	ShaderParameters->MeshBoundsWSCenter = InstanceData->BoundsCenter;
	ShaderParameters->MeshBoundsWSExtents = InstanceData->BoundsExtents;
}

bool UNiagaraDataInterfaceRuntimeMesh::Equals(const UNiagaraDataInterface* Other) const
{
	if (!Super::Equals(Other))
	{
		return false;
	}

	const UNiagaraDataInterfaceRuntimeMesh* OtherTyped = CastChecked<const UNiagaraDataInterfaceRuntimeMesh>(Other);
	return OtherTyped->SourceMeshComponent == SourceMeshComponent
		&& OtherTyped->SourceMeshUserParameter == SourceMeshUserParameter
		&& OtherTyped->bBakeColorFromTexture == bBakeColorFromTexture
		&& OtherTyped->ColorTextureParameterName == ColorTextureParameterName
		&& OtherTyped->bFlipSurfaceV == bFlipSurfaceV
		&& OtherTyped->bRebuildEveryTick == bRebuildEveryTick;
}

void UNiagaraDataInterfaceRuntimeMesh::GetVMExternalFunction(const FVMExternalFunctionBindingInfo& BindingInfo, void* InstanceData, FVMExternalFunction& OutFunc)
{
	using namespace RuntimeMeshDILocal;

	if (BindingInfo.Name == IsValidName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMIsValid(Context); });
	}
	else if (BindingInfo.Name == GetVertexCountName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetVertexCount(Context); });
	}
	else if (BindingInfo.Name == GetTriangleCountName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleCount(Context); });
	}
	else if (BindingInfo.Name == IsValidTriangleName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMIsValidTriangle(Context); });
	}
	else if (BindingInfo.Name == RandomTriangleName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMRandomTriangle(Context); });
	}
	else if (BindingInfo.Name == RandomTriangleNearPointsName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMRandomTriangleNearPoints(Context); });
	}
	else if (BindingInfo.Name == GetTriangleIndicesName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleIndices(Context); });
	}
	else if (BindingInfo.Name == GetTriangleName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangle(Context); });
	}
	else if (BindingInfo.Name == GetTriangleWSName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleWS(Context); });
	}
	else if (BindingInfo.Name == GetTriangleOrientationName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleOrientation(Context); });
	}
	else if (BindingInfo.Name == GetTriangleOrientationWSName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleOrientationWS(Context); });
	}
	else if (BindingInfo.Name == GetTriangleColorName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleColor(Context); });
	}
	else if (BindingInfo.Name == GetTriangleUVName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetTriangleUV(Context); });
	}
	else if (BindingInfo.Name == GetMeshBoundsWSName)
	{
		OutFunc = FVMExternalFunction::CreateLambda([this](FVectorVMExternalFunctionContext& Context) { VMGetMeshBoundsWS(Context); });
	}
}

//////////////////////////////////////////////////////////////////////////
// CPU VM 实现

void UNiagaraDataInterfaceRuntimeMesh::VMIsValid(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIOutputParam<FNiagaraBool> OutValid(Context);

	const bool bValid = InstanceData->MeshData.IsValid();
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		OutValid.SetAndAdvance(FNiagaraBool(bValid));
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetVertexCount(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIOutputParam<int32> OutCount(Context);

	const int32 Count = InstanceData->MeshData.NumVertices();
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		OutCount.SetAndAdvance(Count);
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleCount(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIOutputParam<int32> OutCount(Context);

	const int32 Count = InstanceData->MeshData.NumTriangles();
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		OutCount.SetAndAdvance(Count);
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMIsValidTriangle(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIOutputParam<FNiagaraBool> OutValid(Context);

	const int32 NumTriangles = InstanceData->MeshData.NumTriangles();
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		OutValid.SetAndAdvance(FNiagaraBool(Triangle >= 0 && Triangle < NumTriangles));
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMRandomTriangle(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIRandomHelper RandHelper(Context);
	FNDIOutputParam<int32> OutTriangleParam(Context);
	FNDIOutputParam<FVector3f> OutBaryCoordParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	const int32 NumTriangles = MeshData.NumTriangles();

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		RandHelper.GetAndAdvance();
		const FVector2f Rand2 = RandHelper.Rand2(i);
		const FVector3f BaryCoord = RuntimeMeshSampling::RandomBarycentricCoord(Rand2.X, Rand2.Y);
		OutTriangleParam.SetAndAdvance(NumTriangles > 0 ? RuntimeMeshSampling::SampleTriangleIndex(MeshData, RandHelper.Rand(i), Rand2.Y) : INDEX_NONE);
		OutBaryCoordParam.SetAndAdvance(BaryCoord);
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMRandomTriangleNearPoints(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIRandomHelper RandHelper(Context);
	FNDIInputParam<FVector3f> TriggerPosAParam(Context);
	FNDIInputParam<FVector3f> TriggerPosBParam(Context);
	FNDIInputParam<float> TriggerRadiusParam(Context);
	FNDIInputParam<FNiagaraBool> bDistanceWeightedParam(Context);
	FNDIOutputParam<FNiagaraBool> OutValidParam(Context);
	FNDIOutputParam<int32> OutTriangleParam(Context);
	FNDIOutputParam<FVector3f> OutBaryCoordParam(Context);
	FNDIOutputParam<FVector3f> OutPositionParam(Context);
	FNDIOutputParam<FVector3f> OutNormalParam(Context);
	FNDIOutputParam<FVector3f> OutTangentParam(Context);
	FNDIOutputParam<FVector2f> OutUVParam(Context);
	FNDIOutputParam<FLinearColor> OutColorParam(Context);

	// 全局部空间：触发点按网格局部坐标直接使用，三角面质心、输出位置/法线/切线都不做世界变换（配合 Local Space 发射器）
	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	const int32 NumTriangles = MeshData.NumTriangles();

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		RandHelper.GetAndAdvance();
		const FVector3f TriggerPosA = TriggerPosAParam.GetAndAdvance();
		const FVector3f TriggerPosB = TriggerPosBParam.GetAndAdvance();
		const float Radius = TriggerRadiusParam.GetAndAdvance();
		const bool bDistanceWeighted = bDistanceWeightedParam.GetAndAdvance();
		const float RadiusSq = Radius * Radius;

		bool bFound = false;
		int32 FoundTriangle = INDEX_NONE;
		FVector3f FoundBaryCoord(1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f);

		if (NumTriangles > 0 && RadiusSq > 0.0f)
		{
			if (bDistanceWeighted)
			{
				// 一次遍历求出全部三角面的距离权重 w = 1 - minDist/Radius（越近越大），再按累计权重随机命中
				float TotalWeight = 0.0f;
				TArray<float> Weights;
				Weights.SetNumUninitialized(NumTriangles);
				for (int32 T = 0; T < NumTriangles; ++T)
				{
					const FVector3f& C0 = MeshData.Positions[MeshData.Indices[T * 3 + 0]];
					const FVector3f& C1 = MeshData.Positions[MeshData.Indices[T * 3 + 1]];
					const FVector3f& C2 = MeshData.Positions[MeshData.Indices[T * 3 + 2]];
					const FVector3f Centroid = (C0 + C1 + C2) * (1.0f / 3.0f);

					const float MinDist = FMath::Min(FVector3f::Dist(Centroid, TriggerPosA), FVector3f::Dist(Centroid, TriggerPosB));
					if (MinDist > Radius)
					{
						Weights[T] = 0.0f;
						continue;
					}
					const float W = FMath::Max(1.0f - MinDist / Radius, 0.0f);
					Weights[T] = W;
					TotalWeight += W;
				}

				if (TotalWeight > KINDA_SMALL_NUMBER)
				{
					const float Target = RandHelper.Rand(i) * TotalWeight;
					float Accum = 0.0f;
					for (int32 T = 0; T < NumTriangles; ++T)
					{
						Accum += Weights[T];
						if (Accum >= Target)
						{
							FoundTriangle = T;
							FoundBaryCoord = RuntimeMeshSampling::RandomBarycentricCoord(RandHelper.Rand(i), RandHelper.Rand(i));
							bFound = true;
							break;
						}
					}
				}
			}
			else
			{
				// 拒绝采样：随机试若干次，取第一个质心落在任一触发点半径内的三角面
				for (int32 Attempt = 0; Attempt < NearPointSampleAttempts; ++Attempt)
				{
					const FVector2f Rand2 = RandHelper.Rand2(i);
					const int32 Triangle = RuntimeMeshSampling::SampleTriangleIndex(MeshData, Rand2.X, Rand2.Y);
					if (Triangle < 0 || Triangle >= NumTriangles)
					{
						continue;
					}

					const FVector3f& C0 = MeshData.Positions[MeshData.Indices[Triangle * 3 + 0]];
					const FVector3f& C1 = MeshData.Positions[MeshData.Indices[Triangle * 3 + 1]];
					const FVector3f& C2 = MeshData.Positions[MeshData.Indices[Triangle * 3 + 2]];
					const FVector3f Centroid = (C0 + C1 + C2) * (1.0f / 3.0f);

					if (FVector3f::DistSquared(Centroid, TriggerPosA) <= RadiusSq
						|| FVector3f::DistSquared(Centroid, TriggerPosB) <= RadiusSq)
					{
						FoundTriangle = Triangle;
						FoundBaryCoord = RuntimeMeshSampling::RandomBarycentricCoord(RandHelper.Rand(i), RandHelper.Rand(i));
						bFound = true;
						break;
					}
				}
			}
		}

		FVector3f OutPosition(0.0f);
		FVector3f OutNormal(0.0f, 0.0f, 1.0f);
		FVector3f OutTangent(1.0f, 0.0f, 0.0f);
		FVector2f OutUV(0.0f);
		FLinearColor OutColor(1.0f, 1.0f, 1.0f, 1.0f);

		if (bFound && FoundTriangle >= 0)
		{
			RuntimeMeshSampling::SampleTriangleLocal(MeshData, FoundTriangle, FoundBaryCoord, OutPosition, OutNormal, OutTangent, OutUV, OutColor);
			OutNormal = OutNormal.GetSafeNormal();
			OutTangent = OutTangent.GetSafeNormal();
		}

		OutValidParam.SetAndAdvance(FNiagaraBool(bFound));
		OutTriangleParam.SetAndAdvance(FoundTriangle);
		OutBaryCoordParam.SetAndAdvance(FoundBaryCoord);
		OutPositionParam.SetAndAdvance(OutPosition);
		OutNormalParam.SetAndAdvance(OutNormal);
		OutTangentParam.SetAndAdvance(OutTangent);
		OutUVParam.SetAndAdvance(OutUV);
		OutColorParam.SetAndAdvance(OutColor);
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleIndices(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIOutputParam<int32> OutIndex0Param(Context);
	FNDIOutputParam<int32> OutIndex1Param(Context);
	FNDIOutputParam<int32> OutIndex2Param(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	const int32 NumTriangles = MeshData.NumTriangles();

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = FMath::Clamp(TriangleParam.GetAndAdvance(), 0, FMath::Max(NumTriangles - 1, 0));
		if (NumTriangles > 0)
		{
			OutIndex0Param.SetAndAdvance(MeshData.Indices[Triangle * 3 + 0]);
			OutIndex1Param.SetAndAdvance(MeshData.Indices[Triangle * 3 + 1]);
			OutIndex2Param.SetAndAdvance(MeshData.Indices[Triangle * 3 + 2]);
		}
		else
		{
			OutIndex0Param.SetAndAdvance(0);
			OutIndex1Param.SetAndAdvance(0);
			OutIndex2Param.SetAndAdvance(0);
		}
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangle(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIInputParam<FVector3f> BaryCoordParam(Context);
	FNDIOutputParam<FVector3f> OutPositionParam(Context);
	FNDIOutputParam<FVector3f> OutVelocityParam(Context);
	FNDIOutputParam<FVector3f> OutNormalParam(Context);
	FNDIOutputParam<FVector3f> OutBitangentParam(Context);
	FNDIOutputParam<FVector3f> OutTangentParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		const FVector3f BaryCoord = BaryCoordParam.GetAndAdvance();

		FVector3f Position, Normal, Tangent;
		FVector2f UV;
		FLinearColor Color;
		RuntimeMeshSampling::SampleTriangleLocal(MeshData, Triangle, BaryCoord, Position, Normal, Tangent, UV, Color);

		OutPositionParam.SetAndAdvance(Position);
		OutVelocityParam.SetAndAdvance(FVector3f::ZeroVector);
		OutNormalParam.SetAndAdvance(Normal);
		OutBitangentParam.SetAndAdvance(FVector3f::CrossProduct(Normal, Tangent));
		OutTangentParam.SetAndAdvance(Tangent);
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleWS(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIInputParam<FVector3f> BaryCoordParam(Context);
	FNDIOutputParam<FVector3f> OutPositionParam(Context);
	FNDIOutputParam<FVector3f> OutVelocityParam(Context);
	FNDIOutputParam<FVector3f> OutNormalParam(Context);
	FNDIOutputParam<FVector3f> OutBitangentParam(Context);
	FNDIOutputParam<FVector3f> OutTangentParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	const FMatrix44f LocalToWorld = InstanceData->LocalToWorld;
	const FMatrix44f LocalToWorldInverseTransposed = InstanceData->LocalToWorldInverseTransposed;

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		const FVector3f BaryCoord = BaryCoordParam.GetAndAdvance();

		FVector3f Position, Normal, Tangent;
		FVector2f UV;
		FLinearColor Color;
		RuntimeMeshSampling::SampleTriangleLocal(MeshData, Triangle, BaryCoord, Position, Normal, Tangent, UV, Color);

		const FVector3f WorldPosition = TransformPosition(LocalToWorld, Position);
		const FVector3f WorldNormal = TransformVector(LocalToWorldInverseTransposed, Normal).GetSafeNormal();
		const FVector3f WorldTangent = TransformVector(LocalToWorldInverseTransposed, Tangent).GetSafeNormal();

		OutPositionParam.SetAndAdvance(WorldPosition);
		OutVelocityParam.SetAndAdvance(FVector3f::ZeroVector);
		OutNormalParam.SetAndAdvance(WorldNormal);
		OutBitangentParam.SetAndAdvance(TransformVector(LocalToWorldInverseTransposed, FVector3f::CrossProduct(Normal, Tangent)).GetSafeNormal());
		OutTangentParam.SetAndAdvance(WorldTangent);
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleOrientation(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIInputParam<FVector3f> BaryCoordParam(Context);
	FNDIOutputParam<FQuat4f> OutOrientationParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		const FVector3f BaryCoord = BaryCoordParam.GetAndAdvance();

		FVector3f Position, LocalNormal, LocalTangent;
		FVector2f UV;
		FLinearColor Color;
		RuntimeMeshSampling::SampleTriangleLocal(MeshData, Triangle, BaryCoord, Position, LocalNormal, LocalTangent, UV, Color);

		FVector3f AxisX, AxisY, AxisZ;
		ComputeTriangleAxes(LocalNormal, LocalTangent, AxisX, AxisY, AxisZ);
		OutOrientationParam.SetAndAdvance(OrientationFromAxes(AxisX, AxisY, AxisZ));
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleOrientationWS(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIInputParam<FVector3f> BaryCoordParam(Context);
	FNDIOutputParam<FQuat4f> OutOrientationParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	const FMatrix44f LocalToWorld = InstanceData->LocalToWorld;

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		const FVector3f BaryCoord = BaryCoordParam.GetAndAdvance();

		FVector3f Position, LocalNormal, LocalTangent;
		FVector2f UV;
		FLinearColor Color;
		RuntimeMeshSampling::SampleTriangleLocal(MeshData, Triangle, BaryCoord, Position, LocalNormal, LocalTangent, UV, Color);

		FVector3f LocalAxisX, LocalAxisY, LocalAxisZ;
		ComputeTriangleAxes(LocalNormal, LocalTangent, LocalAxisX, LocalAxisY, LocalAxisZ);

		const FVector3f AxisX = TransformVector(LocalToWorld, LocalAxisX).GetSafeNormal();
		const FVector3f AxisY = TransformVector(LocalToWorld, LocalAxisY).GetSafeNormal();
		const FVector3f AxisZ = TransformVector(LocalToWorld, LocalAxisZ).GetSafeNormal();
		OutOrientationParam.SetAndAdvance(OrientationFromAxes(AxisX, AxisY, AxisZ));
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleColor(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIInputParam<FVector3f> BaryCoordParam(Context);
	FNDIOutputParam<FLinearColor> OutColorParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;
	const bool bHasColors = MeshData.HasColors();

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		const FVector3f BaryCoord = BaryCoordParam.GetAndAdvance();

		if (bHasColors)
		{
			FVector3f Position, Normal, Tangent;
			FVector2f UV;
			FLinearColor Color;
			RuntimeMeshSampling::SampleTriangleLocal(MeshData, Triangle, BaryCoord, Position, Normal, Tangent, UV, Color);
			OutColorParam.SetAndAdvance(Color);
		}
		else
		{
			OutColorParam.SetAndAdvance(FLinearColor::White);
		}
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetTriangleUV(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIInputParam<int32> TriangleParam(Context);
	FNDIInputParam<FVector3f> BaryCoordParam(Context);
	FNDIInputParam<int32> UVSetParam(Context);
	FNDIOutputParam<FVector2f> OutUVParam(Context);

	const FRuntimeMeshSamplingData& MeshData = InstanceData->MeshData;

	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		const int32 Triangle = TriangleParam.GetAndAdvance();
		const FVector3f BaryCoord = BaryCoordParam.GetAndAdvance();
		UVSetParam.GetAndAdvance();

		if (MeshData.NumTriangles() > 0 && MeshData.UVs.Num() > 0)
		{
			FVector3f Position, Normal, Tangent;
			FVector2f UV;
			FLinearColor Color;
			RuntimeMeshSampling::SampleTriangleLocal(MeshData, Triangle, BaryCoord, Position, Normal, Tangent, UV, Color);
			OutUVParam.SetAndAdvance(UV);
		}
		else
		{
			OutUVParam.SetAndAdvance(FVector2f::ZeroVector);
		}
	}
}

void UNiagaraDataInterfaceRuntimeMesh::VMGetMeshBoundsWS(FVectorVMExternalFunctionContext& Context)
{
	using namespace RuntimeMeshDILocal;

	VectorVM::FUserPtrHandler<FInstanceData_GameThread> InstanceData(Context);
	FNDIOutputParam<FVector3f> OutCenterParam(Context);
	FNDIOutputParam<FVector3f> OutExtentsParam(Context);

	const FVector3f Center = InstanceData->BoundsCenter;
	const FVector3f Extents = InstanceData->BoundsExtents;
	for (int32 i = 0; i < Context.GetNumInstances(); ++i)
	{
		OutCenterParam.SetAndAdvance(Center);
		OutExtentsParam.SetAndAdvance(Extents);
	}
}

//////////////////////////////////////////////////////////////////////////
// 编辑器侧：函数签名与 HLSL 生成

#if WITH_EDITORONLY_DATA
bool UNiagaraDataInterfaceRuntimeMesh::AppendCompileHash(FNiagaraCompileHashVisitor* InVisitor) const
{
	bool bSuccess = Super::AppendCompileHash(InVisitor);
	bSuccess &= InVisitor->UpdateShaderFile(RuntimeMeshDILocal::TemplateShaderFile);
	bSuccess &= InVisitor->UpdateShaderParameters<RuntimeMeshDILocal::FShaderParameters>();
	return bSuccess;
}

void UNiagaraDataInterfaceRuntimeMesh::GetFunctionsInternal(TArray<FNiagaraFunctionSignature>& OutFunctions) const
{
	using namespace RuntimeMeshDILocal;

	FNiagaraFunctionSignature BaseSignature;
	BaseSignature.Inputs.Emplace(FNiagaraTypeDefinition(GetClass()), TEXT("RuntimeMesh"));
	BaseSignature.bMemberFunction = true;
	BaseSignature.bRequiresContext = false;
	BaseSignature.FunctionVersion = 0;

	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = IsValidName;
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetBoolDef(), TEXT("Valid"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = GetVertexCountName;
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Count"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = GetTriangleCountName;
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Count"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = IsValidTriangleName;
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetBoolDef(), TEXT("Valid"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = RandomTriangleName;
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetRandInfoDef(), TEXT("RandomInfo"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("BaryCoord"));
	}
	{
		// 只在两触发点半径范围内随机撒点：拒绝采样直到命中（质心到任一触发点距离 <= 半径）
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = RandomTriangleNearPointsName;
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetPositionDef(), TEXT("TriggerPosA"))).SetValue(FVector3f::ZeroVector);
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetPositionDef(), TEXT("TriggerPosB"))).SetValue(FVector3f::ZeroVector);
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetFloatDef(), TEXT("TriggerRadius"))).SetValue(100.0f);
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetBoolDef(), TEXT("bDistanceWeighted"))).SetValue(false);
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetRandInfoDef(), TEXT("RandomInfo"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetBoolDef(), TEXT("Valid"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("BaryCoord"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetPositionDef(), TEXT("Position"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Normal"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Tangent"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec2Def(), TEXT("UV"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetColorDef(), TEXT("Color"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = GetTriangleIndicesName;
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Index0"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Index1"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Index2"));
	}
	{
		FNiagaraFunctionSignature Sig = BaseSignature;
		Sig.Name = GetTriangleName;
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetVec3Def(), TEXT("BaryCoord"))).SetValue(FVector3f(1.0f / 3.0f));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetPositionDef(), TEXT("Position"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Velocity"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Normal"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Bitangent"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Tangent"));

		// 局部空间版本（Local Space 发射器用这个）
		(void)OutFunctions.Add_GetRef(Sig);

		// 世界空间版本
		FNiagaraFunctionSignature& WsSig = OutFunctions.Add_GetRef(Sig);
		WsSig.Name = GetTriangleWSName;

		// 三角面朝向四元数（配合 AlignSpriteToMeshOrientation / Mesh Renderer 用）
		FNiagaraFunctionSignature OrientationSig = BaseSignature;
		OrientationSig.Name = GetTriangleOrientationName;
		OrientationSig.Inputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		OrientationSig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetVec3Def(), TEXT("BaryCoord"))).SetValue(FVector3f(1.0f / 3.0f));
		OrientationSig.Outputs.Emplace(FNiagaraTypeDefinition::GetQuatDef(), TEXT("Orientation"));
		(void)OutFunctions.Add_GetRef(OrientationSig);

		FNiagaraFunctionSignature& OrientationWsSig = OutFunctions.Add_GetRef(OrientationSig);
		OrientationWsSig.Name = GetTriangleOrientationWSName;
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = GetTriangleColorName;
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetVec3Def(), TEXT("BaryCoord"))).SetValue(FVector3f(1.0f / 3.0f));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetColorDef(), TEXT("Color"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = GetTriangleUVName;
		Sig.Inputs.Emplace(FNiagaraTypeDefinition::GetIntDef(), TEXT("Triangle"));
		Sig.Inputs.Emplace_GetRef(FNiagaraVariable(FNiagaraTypeDefinition::GetVec3Def(), TEXT("BaryCoord"))).SetValue(FVector3f(1.0f / 3.0f));
		Sig.Inputs.Emplace_GetRef(FNiagaraTypeDefinition::GetIntDef(), TEXT("UV Set")).SetValue(0);
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec2Def(), TEXT("UV"));
	}
	{
		FNiagaraFunctionSignature& Sig = OutFunctions.Add_GetRef(BaseSignature);
		Sig.Name = GetMeshBoundsWSName;
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetPositionDef(), TEXT("Center"));
		Sig.Outputs.Emplace(FNiagaraTypeDefinition::GetVec3Def(), TEXT("Extents"));
	}
}

void UNiagaraDataInterfaceRuntimeMesh::GetParameterDefinitionHLSL(const FNiagaraDataInterfaceGPUParamInfo& ParamInfo, FString& OutHLSL)
{
	const TMap<FString, FStringFormatArg> TemplateArgs =
	{
		{ TEXT("ParameterName"), ParamInfo.DataInterfaceHLSLSymbol },
	};
	AppendTemplateHLSL(OutHLSL, RuntimeMeshDILocal::TemplateShaderFile, TemplateArgs);
}

bool UNiagaraDataInterfaceRuntimeMesh::GetFunctionHLSL(const FNiagaraDataInterfaceGPUParamInfo& ParamInfo, const FNiagaraDataInterfaceGeneratedFunction& FunctionInfo, int FunctionInstanceIndex, FString& OutHLSL)
{
	using namespace RuntimeMeshDILocal;

	// 模板里已按 "<函数名>_{ParameterName}" 定义好全部 GPU 实现，名字与 FunctionInfo.InstanceName 完全一致，
	// 因此这里不能再生成同名包装函数（会 redefinition），只需裁决"是否支持 GPU"。
	const FName DefinitionName = FunctionInfo.DefinitionName;
	return DefinitionName == IsValidName
		|| DefinitionName == GetVertexCountName
		|| DefinitionName == GetTriangleCountName
		|| DefinitionName == IsValidTriangleName
		|| DefinitionName == RandomTriangleName
		|| DefinitionName == RandomTriangleNearPointsName
		|| DefinitionName == GetTriangleIndicesName
		|| DefinitionName == GetTriangleName
		|| DefinitionName == GetTriangleWSName
		|| DefinitionName == GetTriangleOrientationName
		|| DefinitionName == GetTriangleOrientationWSName
		|| DefinitionName == GetTriangleColorName
		|| DefinitionName == GetTriangleUVName
		|| DefinitionName == GetMeshBoundsWSName;
}
#endif // WITH_EDITORONLY_DATA
