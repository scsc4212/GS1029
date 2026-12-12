// 书法 3D 化插件模块

using System.IO;
using UnrealBuildTool;

public class Calli3D : ModuleRules
{
	public Calli3D(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine"
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"ProceduralMeshComponent",   // 运行时生成字迹网格
			"GeometryAlgorithms",        // TConstrainedDelaunay2：带孔洞的约束三角剖分
			"ImageWrapper",              // 运行时解码 PNG/JPG
			"InputCore",                 // EKeys（鼠标左键 / 头显捏合按键）
			"PICOOpenXRHandTracking",    // PICO 手部关节：捏合判定与抓取
			"PICOOpenXRMR",              // 空间锚点：把贴纸钉在现实表面（创建/持久化/加载）
			"PICOOpenXRLoader",          // openxr.h：PICOOpenXRMR 的公开头文件间接引用到它
			"PICOOpenXRRuntimeSettings", // PICO_MRTypes.h 间接引用到运行时的设置头
			"HeadMountedDisplay"         // IXRTrackingSystem：手部关节转世界坐标
		});

		// PICO_SpatialPlaneActor.h（公开头文件）内部 include 了 PICO_SpatialMeshComponent.h /
		// PICO_SpatialPlaneComponent.h，而这两个头文件放在 PICOOpenXRMR 的 Private 目录里。
		// 要让空间平面 Actor 能编译，只能把该模块的 Private 目录加进来。
		{
			string PicoMRPrivate = Path.Combine(Path.GetFullPath(Target.RelativeEnginePath),
				"Plugins/Runtime/PICOOpenXR/Source/PICOOpenXRMR/Private");
			if (Directory.Exists(PicoMRPrivate))
			{
				PrivateIncludePaths.Add(PicoMRPrivate);
			}
		}

		if (Target.bBuildEditor)
		{
			// 编辑器视口里用鼠标射线调候选框：需要 FEditorViewportClient / GCurrentLevelEditingViewportClient
			PrivateDependencyModuleNames.AddRange(new string[]
			{
				"UnrealEd",
				"Slate",
				"SlateCore"
			});
		}
	}
}
