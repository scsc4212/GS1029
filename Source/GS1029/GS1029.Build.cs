// Fill out your copyright notice in the Description page of Project Settings.

using UnrealBuildTool;

public class GS1029 : ModuleRules
{
	public GS1029(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
	
		// PICO：引擎 PICOOpenXR 插件提供透视相机（PICO Camera）与手部追踪（PICO Hand Tracking）
		// Niagara 相关：Public/NiagaraRuntimeMesh 下的采样 DataInterface 头文件直接用到 Niagara 类型
		PublicDependencyModuleNames.AddRange(new string[] {
			"Core", "CoreUObject", "Engine", "InputCore",
			"PICOOpenXRHMD",           // UPICOCameraFunctionLibrary：透视相机取帧
			"PICOOpenXRHandTracking",  // UPICOHandTrackingFunctionLibrary：手部关节
			"PICOOpenXRRuntimeSettings", // PICO 运行时设置（手部追踪开关）
			"Niagara",                 // UNiagaraDataInterface / FNiagaraUserParameterBinding
			"NiagaraCore",             // FNiagaraDataInterfaceProxy 等
			"NiagaraShader",           // GPU 模拟的 Shader 参数结构
			"VectorVM",                // CPU 模拟的 VM 外部函数
		});

		PrivateDependencyModuleNames.AddRange(new string[] {
			"Calli3D",                 // 复用 ACalliScanActor 的识别 / 候选框 / 3D 字块
			"ProceduralMeshComponent", // ACalliScanActor 公开头文件里用到的类型 + 字块网格采样
			"AndroidPermission",       // 蓝图 BP_Passthrough 运行时申请 CAMERA / SPATIAL_DATA
			"HeadMountedDisplay",      // IXRTrackingSystem：相机外参 + HMD 世界位姿
			"EyeTracker",              // FEyeTrackerGazeData（眼动射线结构体）
			"PICOOpenXRMovement",      // UMovementFunctionLibraryPICO：眼动追踪数据
			"PICOOpenXRLoader",        // openxr/openxr.h（PICO_MovementFunctionLibrary.h 的公开头文件依赖）
			"RHI",                     // 采样数据上传
			"RenderCore",              // ENQUEUE_RENDER_COMMAND 的渲染线程指令
			"Text3D",                  // 纸面提示词（中文 Text3D 显示）
			"SlateCore",               // FFontData / FTypefaceEntry（运行时拼中文字体给 Text3D 用）
		});

		// Uncomment if you are using Slate UI
		// PrivateDependencyModuleNames.AddRange(new string[] { "Slate", "SlateCore" });
		
		// Uncomment if you are using online features
		// PrivateDependencyModuleNames.Add("OnlineSubsystem");

		// To include OnlineSubsystemSteam, add it to the plugins section in your uproject file with the Enabled attribute set to true
	}
}
