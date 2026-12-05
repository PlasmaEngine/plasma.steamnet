using System.IO;
using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class SteamNetTestTarget : TargetRules
{
    public SteamNetTestTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;
        OutputName = "SteamNetTest";
        OutputDirectory = Path.Combine(context.ProjectRoot, "Bin", "Tests", $"{context.Platform}_x64_{context.Configuration}");
        UsePCHFiles = true;
        UseUnityBuild = false;
        GenerateDebugInfo = true;
        TargetDependencies.Add("SteamNetPlugin");
        ExtraModules.Add("SteamNetTestModule");
    }
}
