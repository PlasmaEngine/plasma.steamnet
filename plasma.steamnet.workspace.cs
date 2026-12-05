// #pl-version 1

using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaSteamNetWorkspace : WorkspaceRules
{
    public PlasmaSteamNetWorkspace(BuildContext context) : base(context)
    {
        TargetNames.Add("SteamNetPlugin");
        TargetNames.Add("SteamNetTest");
    }
}
