# mctde-link.ini Reference

This file controls the `d3d9.dll` hub, compatibility chainloading, overlay layout, HP polling, debug logging, WebSocket output, and true-ping behavior.

Boolean values use `0` for off and `1` for on.

## Settings

`EnableLogging=0`

Controls normal log output from the hub, overlay, and version checker. Keep this `0` for normal play. Set to `1` only while diagnosing a bug.

## Compatibility

`ChainloadFolder=mctde-Link_Chainload`

Names a folder next to `d3d9.dll` that will be scanned for additional DLLs to load. This is for compatibility with other PTDE tools or hook DLLs. The loader skips `d3d9.dll` itself and loads other DLLs in alphabetical order.

`RealD3D9Path=` (empty by default)

The D3D9 implementation mctde-Link forwards to. Empty means the system `d3d9.dll`. Set it to use a different D3D9 DLL, such as **DXVK** (D3D9 on Vulkan), while mctde-Link keeps the `d3d9.dll` slot:

1. Rename DXVK's 32-bit (`x32`) `d3d9.dll` to `d3d9_dxvk.dll`.
2. Put it in `DATA/` next to mctde-Link's `d3d9.dll` (not in the chainload folder).
3. Set `RealD3D9Path=d3d9_dxvk.dll`.

Relative paths resolve against the game folder; absolute paths work too. If the file is missing, has no `Direct3DCreate9` export, or is mctde-Link's own `d3d9.dll`, a line is written to the hub log and mctde-Link falls back to the system `d3d9.dll`. Under Proton/Wine leave this empty: there the system `d3d9.dll` already is DXVK.

## Controller

First-launch helper for the Steam controller binding. Because the mod launches under Steam appid 480 (Spacewar), Steam applies Spacewar's stock "Official Configuration", which maps to inputs no real pad has. As a result, controllers appear dead in-game until you manually apply Steam's **Gamepad** template. The actual config binding is a signed, cloud-synced blob that can't be written from outside Steam, so instead we call Steam's `ShowBindingPanel()` to pop the in-overlay configurator (one step from Browse Configs → Templates → Gamepad). It fires **once per install**, and only when a controller is actually connected (keyboard/mouse users are never nudged). Success is recorded in a marker file (`mctde-link.controller.done`) so it never nags again; delete that file to re-arm it.

PTDE's bundled `steam_api.dll` is too old (`ISteamController` v001) to reach `ShowBindingPanel`, so this drives a **modern `steam_api.dll` shipped beside `d3d9.dll`** (default name `mctde_input.dll`) through its named flat exports. We never re-init Steam, so the game's networking/DSCM is untouched. If that DLL is absent the feature simply no-ops (logged when `[Settings] EnableLogging=1`).

`BindingNudge=1`: master on/off (`0` disables).
`BindingNudgeForce=0`: `1` re-shows every launch, ignoring the once-done marker (testing only).
`BindingNudgeModule=mctde_input.dll`: filename of the modern Steam DLL to drive.
`BindingNudgeInputVersion=SteamInput002` / `BindingNudgeClientVersion=SteamClient020`: Steam interface version strings. These **must** match the SDK `BindingNudgeModule` was built from: steamclient returns an interface whose vtable matches the requested version, and the shipped DLL's flat wrappers call a slot baked for *their* version. A mismatch points the wrapper at the wrong slot. The bundled `mctde_input.dll` is `SteamInput002`/`SteamClient020`; only change these if you swap in a different `steam_api.dll` build.
`BindingNudgeWaitMs=9000`: delay after overlay start before nudging, so Steam's overlay/input subsystem settle.
`BindingNudgeControllerTimeoutMs=6000`: how long to poll for a connected controller before giving up for this launch (no marker is written, so it retries next launch).
`BindingNudgeKey=0`: optional manual re-trigger key (Windows virtual-key code; `0` = off) to open the panel on demand if first-launch timing missed.

## DLLs

`GenericDLL0=` through `GenericDLL9=`

Optional explicit DLL entries to load during startup. Leave blank to disable. The code supports `GenericDLL0` through `GenericDLL31`, but the sample lists the first ten to keep the config readable.

## PhantomUnleashed

Built-in phantom-cap raiser (rewrite of Metal-Crow's MultiPhantom / Dark Souls Overhaul patch on mctde-Link's patch engine; offset facts credited to his reverse-engineering work). While enabled you join a separate matchmaking pool and only connect with other PhantomUnleashed players on the same `NetworkVersion` and `MaxPhantoms`. Do not run it alongside `Phantom_Break.dll` (it refuses to apply if one is present).

`Mode=Ask`

`Ask` shows a Yes/No prompt at launch (default, **No** highlighted). `On` always enables without a prompt; `Off` never enables. **Linux/Proton:** the `Ask` prompt is not supported and is skipped (PhantomUnleashed stays off). Set `Mode=On` or `Mode=Off` manually.

`MaxPhantoms=18`

Total players in your world (stock 4). Keep at `18` for a stable large session; the offset-shift trampolines are calibrated for 18.

`NetworkVersion=0x4D`

Matchmaking pool key (vanilla retail is `0x2E`). Everyone in a session must share this and `MaxPhantoms`. Set `0x2E` to rejoin the vanilla pool.

`MemoryPoolMB=192`

Raises the game's internal memory pool (stock ~10 MB is too small for many phantoms). Range `0`–`255`; `0` leaves it stock.

`VerifyOnly=0`

`0` applies the patches when enabled (normal). `1` only writes the offset self-check to `PhantomUnleashed.log` and never modifies the game.

## HideSoulCounter

Hides the bottom-right HUD soul counter. Reversible (reverts on game close); no DSFix and no texture edits. Off by default.

`Enabled=0`

`1` hides the soul-counter number (a single byte flip in the soul widget, located by a unique signature so it survives relocation). `0` leaves it.

`HideGainPopup=1`

Also suppress the transient `+N souls gained` popup that flashes on load-in and when you pick up souls.

`HideBox=0`

`1` hides the ENTIRE bottom-right soul display (box + icon + number + popup) by clearing the dialog's own draw-enable byte each frame. Supersedes the number/popup hides above.

`HideRegion=0`

`1` drops every 2D HUD draw landing in a bottom-right rectangle (works at the D3D9 layer, so it does not go boxy during fades). `RegionX`/`RegionY` (default `0.78`/`0.78`) set the rectangle's top-left as a fraction of screen size.

`VerifyOnly=1`

`1` only writes the self-check to `HideSoulCounter.log` and never modifies the game (default). Set `0` with `Enabled=1` to actually hide it.

## Overlay

`ShowHeader=1`

Legacy layout toggle. It is still read by the config loader, but the current compact overlay does not draw a header, so this has no visible effect in v0.1.1.

`MarkerGutterExtra=8`

Adds horizontal space around the ping/local marker between the HP field and the player name. Lower values make the row more compact. Clamped to `8` through `80`.

`FontFace=Tahoma`

Font used for overlay text. If empty or unavailable, the overlay falls back to `Tahoma`.

`FontHeight=24`

Height of normal overlay text, including names and ping markers. Clamped to `10` through `40`.

`HpFontHeight=24`

Height of the HP text. It cannot be smaller than `FontHeight` and is clamped to a maximum of `80`.

`LineHeight=20`

Vertical spacing for each displayed player row. The code raises this automatically if it is too small for the HP font.

`Corner=top_left`

Overlay anchor position. Supported values are `top_left`, `top_right`, `bottom_left`, and `bottom_right`. Short forms like `tr`, `bl`, and `br` are also accepted.

`PaddingX=5`

Horizontal distance from the selected screen corner.

`PaddingY=5`

Vertical distance from the selected screen corner.

`RefreshMs=1000`

Main overlay roster refresh interval in milliseconds. This controls slower row/state rebuilding, not the faster HP poll. Values below `250` are clamped to `250`.

`HideLocal=0`

When set to `1`, hides the local/self row and only shows remote players.

`ForceTopmost=0`

When set to `1`, makes the external overlay window topmost. Leave this `0` unless the overlay is being hidden behind the game or another window.

`ShowUnknownWorldRows=1`

Optional supported key. If present and set to `0`, rows without a learned identity can be hidden. The sample omits it because showing live world rows is safer for general use.

`ShowControllerSetup=1`

Shows a step-by-step "Spacewar Controller Setup" instruction panel above the player rows (it renders on its own at the main menu, before any players are present). Holding L1 + R1 + L2 + R2 on a controller (while the game window is focused) hides the panel and writes `ShowControllerSetup=0` here, so the instructions stay hidden on every later launch. Keyboard players can turn it off from the Shift+F4 settings panel ("Controller setup"). Set it back to `1` by hand to bring them back.

## HP

`Enabled=1`

Turns HP display and HP polling on or off.

`CurrentOffset=724`

Decimal offset from the character object to current HP. `724` is `0x2D4`, the default PTDE/Ashley-style current HP offset.

`MaxOffset=728`

Decimal offset from the character object to max HP. `728` is `0x2D8`, the default PTDE/Ashley-style max HP offset.

`OneHpLingerMs=500`

How long the 1 HP highlight should remain visible after a 1 HP write is detected. Values above `5000` are clamped.

`PollMs=33`

Fast HP polling interval in milliseconds. Lower values update HP more often but cost more CPU time. Clamped to `1` through `100`.

`AutoScan=0`

Optional diagnostic key. When enabled, HP reading can try a small list of known offset pairs if the configured pair fails. Leave off for release play.

`DetectInstantRefill=1`

Optional supported key. Detects the pattern where HP briefly hits 1 and is immediately refilled before a normal poll sees the exact 1 HP frame.

`InstantRefillMinGain=100`

Optional supported key. Minimum HP gain used by `DetectInstantRefill` to decide that a refill probably masked a 1 HP event. Clamped to `1` through `5000`.

## Debug

`DumpOverlayData=0`

Writes periodic snapshots of world rows, Steam nodes, identities, and overlay rows. Leave off unless debugging.

`DebugP2PBridge=0`

Logs P2P identity-learning and packet bridge details. Leave off unless debugging identity/name/ping issues.

`LogPacketRates=0`

Diagnostic for measuring how often the game's own P2P packets arrive. Leave off for normal play. Needs `[Settings] EnableLogging=1`, since it only writes to the log.

When on, the hook on the game's packet-receive path counts each packet per remote SteamID into a bucket keyed by payload size and the first two payload bytes (a guess at the packet kind). About once a second (once per `[Overlay] RefreshMs` if that is longer) the log gets one summary line per peer, then one line per bucket, busiest first:

```text
PKTRATE steam=<id> window=1004ms packets=92 rate=91.6/s buckets=5 overflow=0
PKTRATE   steam=<id> size=<bytes> b0=<hex> b1=<hex> n=30 rate=29.8/s dt_mean=33.41ms dt_min=31.02ms dt_max=36.77ms intervals=30 head=<first 10 bytes>
```

`n` is the packet count in the window, `dt_*` are the mean, shortest and longest gap between consecutive packets of that bucket (the game runs at 30 fps, so one frame is about 33.3 ms), and `head` is the start of the most recent packet in the bucket. `dt_*` show `-` when a bucket has no gap to measure yet.

Limits: up to 8 peers and 64 buckets per peer are tracked (`overflow` counts packets that found no free bucket; buckets idle for 5 windows are recycled). Packets shorter than 2 bytes are not counted. The Steam channel is not part of the bucket, because it is not available at the hook point. Only packets the game itself reads are counted, so true-ping side-channel packets never appear. Nothing is sent and no packet is changed.

`IdentityTtlMs=120000`

Optional supported key. Controls how long a learned player-number to SteamID identity may live after the row is no longer present. Minimum is clamped to `5000`.

## WebSocket

The WebSocket feature serves a local browser overlay. It is meant for OBS Browser Source or other local browser-source tools. It is not an outbound webhook.

Browser source URL:

```text
http://127.0.0.1:39876/overlay.html
```

If you change `Port`, replace `39876` in the URL with your configured port.

`Enabled=0`

Enables the local OBS/browser-source WebSocket overlay server. The external GDI overlay works without this.

`Port=39876`

Localhost port for the WebSocket/browser overlay server. Values outside `1024` through `65535` fall back to `39876`.

`SendMs=33`

How often WebSocket clients receive overlay JSON updates, in milliseconds. Clamped to `16` through `1000`.

## TruePing

`UseHighResTimer=0`

Enables `timeBeginPeriod(1)` while the true-ping thread is running. This can improve timing precision but may affect system timer behavior, so the release config leaves it off.

`PollSleepMs=33`

Sleep interval for the true-ping receive/send worker loop. Lower values react faster but can cost more CPU and frametime stability. Clamped to `0` through `50`.

`DisplayMode=2`

Controls displayed true-ping smoothing. `0` shows latest raw RTT/2 sample, `1` uses EWMA smoothing, and `2` shows the recent best/floor sample. `2` is recommended for stable display.

`BestWindow=8`

Number of recent samples considered by `DisplayMode=2`. Clamped to `1` through `16`.

`LogRelayState=0`

Diagnostic: logs whether each peer's Steam P2P session goes through a Steam relay. Leave off for normal play. Needs `[Settings] EnableLogging=1`, and only runs while true ping itself is running (`Enabled=1` and at least one of `SendEnabled` / `ReceiveEnabled`).

When on, the true-ping thread asks Steam about once a second for the session state (`ISteamNetworking::GetP2PSessionState`) of every remote SteamID that true ping targets, and logs a line the first time a peer's state is known and again whenever it changes:

```text
TRUEPING_RELAY steam=<id> first usingRelay=0 connectionActive=1 connecting=0 sessionError=0 remote=<ip>:<port>
```

`usingRelay=1` means packets to that peer travel through a Steam relay (TURN) server, which adds latency even between two game instances on one PC; `remote` can then be the relay's address. The call is read-only and does not change what is sent. If the Steam interface version behind `steam_api.dll` cannot be identified as `SteamNetworking004` or `SteamNetworking005`, the log says `TRUEPING_RELAY disabled: ...` and nothing is called.

`Enabled=1`

Master switch for true ping. If off, the overlay can still show Steam/session-table cached ping when available.

`Debug=0`

Logs true-ping state changes and diagnostics. Leave off for normal play.

`Verbose=0`

Optional supported key. Logs more true-ping packet/send/receive details than `Debug`. This is noisy and should stay off unless diagnosing protocol issues.

`PreferOverlay=1`

When true-ping data is available, prefer it over cached/session ping for display.

`ShowSourceMarker=1`

Shows a `(C)` marker for cached/session ping values. True-ping values display as plain `NNNMS`.

`SendEnabled=1`

Allows this client to send true-ping hello/ping packets.

`ReceiveEnabled=1`

Allows this client to read and respond to true-ping packets.

`Channel=63`

Steam P2P side channel used by true ping. Channels below `16` are treated as game-facing/reserved unless `AllowGameChannel=1`.

`AllowGameChannel=0`

Allows low Steam P2P channels if you explicitly need to test them. Keep this `0`; using game-facing channels can steal packets from Dark Souls.

`SendType=2`

Steam P2P send type for true-ping packets. Clamped to `0` through `3`.

`SendMs=1000`

Normal interval between true-ping samples after handshake, in milliseconds. Clamped to `100` through `10000`.

`HelloMs=500`

Retry interval for true-ping hello packets before handshake. Clamped to `500` through `30000`.

`StaleMs=4000`

How long a true-ping sample can remain fresh. If a peer is stale, the sender will try to refresh it. Clamped to `1000` through `60000`.

`SmoothDisplay=1`

Optional supported key. Enables smoothing unless `DisplayMode` is explicitly set. Mostly kept for backwards compatibility.

`SmoothWeight=4`

Optional supported key. EWMA weight used by `DisplayMode=1`. Clamped to `1` through `16`.

## Legacy Keys

These keys may exist in older test configs but are not read by the v0.1.1 source:

- `Overlay.AllowUnambiguousSteamFallback`
- `Overlay.AllowDisplayNamePingFallback`
- `Overlay.AllowRecentP2PFallback`
- `TruePing.StrictWorldTargets`
- `TruePing.AllowNameFallback`

Remove them from release configs to avoid confusion.
