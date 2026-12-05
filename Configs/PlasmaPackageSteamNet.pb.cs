// #pl-version 1
//
// Binds this package to plasma.networking, whose driver interface it implements.

using System;
using System.IO;
using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public static class PlasmaPackageSteamNet
{
    /// \brief Headers and import library of plNetworkPlugin, read from the plasma.networking checkout beside this one
    /// (or under PLASMA_PACKAGE_PATH). The driver registry needs plasma.networking 1.6 or newer.
    public static void ConfigureNetworkingConsumer(ModuleRules rules, BuildContext context)
    {
        if (context.Platform != TargetPlatform.Windows)
        {
            throw new PlatformNotSupportedException("The Steam network driver is only supported on Windows desktop.");
        }

        var networkingRoot = PlasmaPackageSdk.SiblingPackage(context, "plasma.networking");

        if (!File.Exists(Path.Combine(networkingRoot, "Source", "NetworkPlugin", "Core", "Driver", "DriverRegistry.h")))
        {
            throw new FileNotFoundException(
                $"plasma.networking at '{networkingRoot}' has no driver registry. This package needs plasma.networking 1.6 or newer.");
        }

        rules.PublicIncludePaths.Add(Path.Combine(networkingRoot, "Source"));
        rules.PublicLibraries.Add(Path.Combine(networkingRoot, "Bin", $"{context.Platform}_x64_{context.Configuration}", "plNetworkPlugin.lib"));
    }
}
