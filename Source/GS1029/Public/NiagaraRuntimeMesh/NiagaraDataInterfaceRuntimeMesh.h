// 运行时网格采样 Data Interface：把 ProceduralMesh（本项目的 3D 字迹 UCalliGlyphComponent）作为 Niagara 表面撒点采样源
// 支持 CPU 模拟（VM 实现）与 GPU 模拟（Shader 参数 + RDG/RHI Buffer）

#pragma once

#include "CoreMinimal.h"
#include "NiagaraCommon.h"
#include "NiagaraDataInterface.h"
#include "NiagaraTypes.h"
#include "NiagaraRuntimeMesh/RuntimeMeshSamplingTypes.h"
#include "NiagaraDataInterfaceRuntimeMesh.generated.h"

class UPrimitiveComponent;

/**
 * 运行时网格采样接口。
 * 提供三角形面积加权随机采样与位置/法线/切线/UV/颜色的重心插值取值，
 * 与引擎 StaticMesh DI 的同名函数（RandomTriangle / GetTriangleWS / GetTriangleColor / GetTriangleUV）语义一致。
 * GetTriangleOrientation(WS) 输出的四元数遵循引擎 Particles.MeshOrientation 约定（X = 法线、Y = 切线、Z = 副切线），
 * 可直接配 AlignSpriteToMeshOrientation 模块的默认相对向量使用。
 */
UCLASS(EditInlineNew, Category = "Mesh", CollapseCategories, meta = (DisplayName = "Calli Runtime Mesh"))
class UNiagaraDataInterfaceRuntimeMesh : public UNiagaraDataInterface
{
	GENERATED_UCLASS_BODY()

public:
	/** 采样源组件（编辑器里预览用；运行时由蓝图/代码给下面的用户参数赋值，决定哪个字块消散就传哪个） */
	UPROPERTY(EditAnywhere, Category = "Runtime Mesh")
	TObjectPtr<UPrimitiveComponent> SourceMeshComponent;

	/** 绑定到 Niagara 对象类型用户参数（默认 User.MeshComponent），运行时指定采样源时使用 */
	UPROPERTY(EditAnywhere, Category = "Runtime Mesh")
	FNiagaraUserParameterBinding SourceMeshUserParameter;

	/**
	 * 用源材质贴图按顶点 UV 烘焙逐顶点颜色，让每个粒子取到它在网格对应位置的颜色。
	 * 字块网格本身没有顶点色，只有 UV（已重映射到源图像素坐标），所以必须靠这一步取色。
	 * 材质里找不到可用贴图时自动回落到白色，不会报错。
	 */
	UPROPERTY(EditAnywhere, Category = "Runtime Mesh|Color")
	bool bBakeColorFromTexture;

	/** 取色贴图参数名。本项目字块材质（M_CalliGlyphInk）固定是 ImageTex；留空则按名字启发式挑选 */
	UPROPERTY(EditAnywhere, Category = "Runtime Mesh|Color")
	FName ColorTextureParameterName;

	/** glTF 与 UE 的 V 方向差异导致颜色上下错位时打开 */
	UPROPERTY(EditAnywhere, Category = "Runtime Mesh|Color")
	bool bFlipSurfaceV;

	/** 每帧重建采样数据（默认只在网格指纹变化时重建，性能更好） */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = "Runtime Mesh")
	bool bRebuildEveryTick;

public:
	//~ UNiagaraDataInterface interface
	virtual void PostInitProperties() override;

	virtual bool InitPerInstanceData(void* PerInstanceData, FNiagaraSystemInstance* SystemInstance) override;
	virtual void DestroyPerInstanceData(void* PerInstanceData, FNiagaraSystemInstance* SystemInstance) override;
	virtual int32 PerInstanceDataSize() const override;
	virtual bool PerInstanceTick(void* PerInstanceData, FNiagaraSystemInstance* SystemInstance, float DeltaSeconds) override;
	virtual bool HasPreSimulateTick() const override { return true; }
	virtual bool CanExecuteOnTarget(ENiagaraSimTarget Target) const override { return true; }

	virtual void ProvidePerInstanceDataForRenderThread(void* DataForRenderThread, void* PerInstanceData, const FNiagaraSystemInstanceID& SystemInstance) override;

	virtual void GetVMExternalFunction(const FVMExternalFunctionBindingInfo& BindingInfo, void* InstanceData, FVMExternalFunction& OutFunc) override;

	virtual void BuildShaderParameters(FNiagaraShaderParametersBuilder& ShaderParametersBuilder) const override;
	virtual void SetShaderParameters(const FNiagaraDataInterfaceSetShaderParametersContext& Context) const override;

	virtual bool Equals(const UNiagaraDataInterface* Other) const override;

#if WITH_EDITORONLY_DATA
	virtual bool AppendCompileHash(FNiagaraCompileHashVisitor* InVisitor) const override;
	virtual void GetFunctionsInternal(TArray<FNiagaraFunctionSignature>& OutFunctions) const override;
	virtual void GetParameterDefinitionHLSL(const FNiagaraDataInterfaceGPUParamInfo& ParamInfo, FString& OutHLSL) override;
	virtual bool GetFunctionHLSL(const FNiagaraDataInterfaceGPUParamInfo& ParamInfo, const FNiagaraDataInterfaceGeneratedFunction& FunctionInfo, int FunctionInstanceIndex, FString& OutHLSL) override;
#endif

protected:
	/** 实际用于解析采样源的用户参数：显式绑定优先，为空时回落 User.MeshComponent */
	FNiagaraVariable GetEffectiveSourceVariable() const;

	//~ CPU VM 实现
	void VMIsValid(FVectorVMExternalFunctionContext& Context);
	void VMGetVertexCount(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleCount(FVectorVMExternalFunctionContext& Context);
	void VMIsValidTriangle(FVectorVMExternalFunctionContext& Context);
	void VMRandomTriangle(FVectorVMExternalFunctionContext& Context);
	void VMRandomTriangleNearPoints(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleIndices(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangle(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleWS(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleOrientation(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleOrientationWS(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleColor(FVectorVMExternalFunctionContext& Context);
	void VMGetTriangleUV(FVectorVMExternalFunctionContext& Context);
	void VMGetMeshBoundsWS(FVectorVMExternalFunctionContext& Context);
};
