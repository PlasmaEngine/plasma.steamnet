# plasma.steamnet

A `Steam` network driver for [plasma.networking](https://github.com/PlasmaEngine/plasma.networking), built on Steam
Networking Sockets (`ISteamNetworkingSockets`). It registers itself with `plNetworkDriverRegistry` when the plugin
loads, so any session can run on it by name.

Compared with the `Platform` driver, which carries packets over plasma.steam's `ISteamNetworkingMessages` transport, it
has real connections: connect and disconnect events with reasons, accepted or refused by the host (connection limit),
reliable ordered and unreliable channels, live ping, and direct IP connections next to Steam Datagram Relay.

## Using it

Enable the Networking, Steam and Steam Network Driver plugins, set the Steam app id
(`RuntimeConfigs/PlatformServices.ddl`, backend `steam`, key `AppId`), then pick the driver:

- the network config's `Driver` property: `Steam`;
- in scripts: `Networking.SetDriverType(world, "Steam")`;
- for every peer, from the command line: `-Networking.Driver Steam`.

A client's server address is one of:

| Address | Connects |
| --- | --- |
| `steam:<SteamID64>[:<port>]`, `user:steam:<SteamID64>`, a bare SteamID64 | to that user's host over Steam Datagram Relay |
| `<IPv4>[:<port>]`, `[<IPv6>]:<port>`, `localhost[:<port>]` | to the host's IP socket |

Without a port, the config's `ServerPort` is used. A host listens over relay (virtual port `ServerPort`) and on IP port
`ServerPort` at once; `ServerAddress` binds the IP socket (`any` for every interface) and port 0 picks a free one. A
platform lobby created by a Steam-driver host advertises `steam:<SteamID64>:<port>`, and clients joining it start on
the same driver.

IP connections are accepted without a Steam certificate, so a LAN game works offline; the game's handshake still admits
every client. Connections wait for this process's Steam certificate when one can be had: the driver asks for it when it
starts.

## Requirements

- plasma.networking 1.6 or newer (the driver registry) and plasma.steam 1.3 or newer, which starts Steamworks.
- The Steamworks SDK is not redistributed. Building needs `STEAM_SDK_PATH` (the SDK root, containing
  `public/steam/steam_api.h`); running needs `steam_api64.dll` beside the game, as for plasma.steam.
- Windows only, as plasma.steam.

## Building

```
set PLASMA_SDK_ROOT=<engine SDK>
set PLASMA_PACKAGE_PATH=<directory holding plasma.networking>   (defaults to this package's parent)
set STEAM_SDK_PATH=<Steamworks SDK>
plasmabuild build SteamNetPlugin --platform Windows --arch x64 --configuration Development
```

## Tests

`SteamNetTest` starts Steamworks as app 480 (Spacewar), so the Steam client must be running and signed in; without it the
Steam blocks are skipped with a warning. It connects a host and clients in one process over loopback IP and covers
addresses, every channel, a 100-message reliable burst in order, the host's reply, stats, disconnect reasons both ways,
a message sent right before a kick arriving before it, the connection limit (ServerFull) and the lobby address.
Relay (P2P) connections need two Steam accounts and are not covered.

```
set PATH=Bin\Windows_x64_Development;<plasma.networking>\Bin\Windows_x64_Development;<plasma.jolt>\Bin\Windows_x64_Development;<Steamworks SDK>\redistributable_bin\win64;%PLASMA_SDK_ROOT%\Binaries\Windows_Development;%PATH%
Bin\Tests\Windows_x64_Development\SteamNetTest.exe -nogui -all -close
```
