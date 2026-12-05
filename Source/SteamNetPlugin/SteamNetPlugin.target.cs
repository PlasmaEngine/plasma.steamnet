using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class SteamNetPluginTarget : TargetRules
{
    public SteamNetPluginTarget(BuildContext context) : base(context)
    {
        Type = TargetType.SharedLibrary;
        OutputName = "plSteamNetPlugin";
        OutputDirectory = PlasmaPackageSdk.PackageBinaryDirectory(context);

        UsePCHFiles = true;
        UseUnityBuild = false;
        UseIncrementalLinking = true;

        ExtraModules.Add("SteamNetPluginModule");
    }
}
