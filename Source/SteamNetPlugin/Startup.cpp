#include <SteamNetPlugin/SteamNetPluginPCH.h>

#include <Foundation/Configuration/Startup.h>
#include <NetworkPlugin/Core/Driver/DriverRegistry.h>
#include <SteamNetPlugin/DriverSteam.h>

// DriverSteam.cpp: the handle map OnStatusChanged routes callbacks through.
void plDriverSteam_Startup();
void plDriverSteam_Shutdown();

// clang-format off
PL_BEGIN_SUBSYSTEM_DECLARATION(SteamNet, SteamNetPluginStartup)

  BEGIN_SUBSYSTEM_DEPENDENCIES
    "Foundation",
    "Core",
    "NetworkPluginStartup" // shut down before the driver registry clears
  END_SUBSYSTEM_DEPENDENCIES

  ON_CORESYSTEMS_STARTUP
  {
    plDriverSteam_Startup();
    plNetworkDriverRegistry::RegisterDriver<plDriverSteam>("Steam").IgnoreResult();
  }

  ON_CORESYSTEMS_SHUTDOWN
  {
    plNetworkDriverRegistry::UnregisterDriver("Steam");
    plDriverSteam_Shutdown();
  }

PL_END_SUBSYSTEM_DECLARATION;
// clang-format on
