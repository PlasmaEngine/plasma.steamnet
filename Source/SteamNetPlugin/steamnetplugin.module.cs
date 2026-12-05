using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class SteamNetPluginModule : ModuleRules
{
    public SteamNetPluginModule(BuildContext context) : base(context)
    {
        PlasmaPackageSdk.ConfigurePackageModule(this, context, "Source/SteamNetPlugin", "SteamNetPluginPCH.h",
            "BUILDSYSTEM_BUILDING_STEAMNETPLUGIN_LIB");

        // plNetworkPlugin from plasma.networking, and the developer's own Steamworks SDK (no Steam binaries ship here).
        PlasmaPackageSteamNet.ConfigureNetworkingConsumer(this, context);
        PlasmaPackageSteam.ConfigureConsumer(this, context);
    }
}
