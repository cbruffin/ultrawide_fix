# GW2 Ultrawide Fix

A [Nexus](https://raidcore.gg/Nexus) addon for **Guild Wars 2** that fixes
ultrawide window handling: full-monitor borderless 32:9 (or whatever your
monitor is) during gameplay, automatically shrinking to a centered 16:9
window during character select, character creation, and cutscenes — so the
character's head doesn't get cropped off the top of the screen.

Tested on a 5120x1440 (32:9) monitor at 150% Windows DPI scaling. Should
work on 3840x1080, 3440x1440, 21:9 panels, and similar — anywhere GW2's
"too tall" character-select framing crops off the top.

## What it does

| State | Window |
|---|---|
| Gameplay | Borderless full-monitor (e.g. 5120×1440), no chrome, no taskbar |
| Character select / character creation / cutscenes | Centered 16:9 (e.g. 2560×1440), with **black pillars** covering the desktop strips on the sides |
| Alt-tabbed away | Taskbar reappears, pillars hide so you can see the rest of your desktop |
| Addon disabled / unloaded | Original window borders restored |

The transition between states is automatic and based on
[MumbleLink](https://wiki.mumble.info/wiki/Link) tick freshness, so it
works without you doing anything.

## Requirements

- **Guild Wars 2** with the **Nexus** addon manager installed.
- The `-windowed` launch flag set on GW2 (Steam: right-click GW2 →
  Properties → Launch Options). Fullscreen Windowed will *not* work — the
  swap chain doesn't rebuild on resize in that mode.
- Windows 10 or 11.
- **Recommended:** the [RealTime API (RTAPI)](https://raidcore.gg/gw2/addons)
  Nexus addon. When installed, the fix reads RTAPI's authoritative game state
  to reliably avoid pillarboxing during loading screens (asura gates, portals,
  story-instance entries, NPC teleports). Without it, the fix falls back to a
  camera-based heuristic that only catches world-map waypoint teleports, so
  other loading screens may briefly letterbox.

## Install

1. Grab `gw2-ultrawide-fix.dll` from the
   [Releases](../../releases) page.
2. Drop it into `<your GW2 install>/addons/`.
3. Make sure GW2 is launched with `-windowed`.
4. Start GW2. The addon engages automatically about a second after the
   game's first render.

That's it.

## Usage

It's hands-off by default. The addon takes over the window once GW2's
renderer is past initial setup and re-applies the right framing on every
state transition.

### Debug overlay

A diagnostic panel is registered as a Nexus keybind. Default shortcut:
**`Ctrl + Alt + Shift + U`** (rebindable from Nexus → Addon Settings →
Keybinds → look for "ULTRAWIDE_FIX_TOGGLE_DEBUG").

The overlay shows MumbleLink state, current managed/fix/subclass status,
window rect, monitor sources, and recent state transitions. You only
ever need it for troubleshooting.

### Log file

The addon writes a low-volume diagnostic log to
`<your GW2 install>/addons/gw2-ultrawide-fix.log`. Useful if you hit a
bug and want to file a report. Safe to delete; it'll be recreated on the
next launch.

## Troubleshooting

**"Window doesn't get borderless / nothing happens."**
You're probably in Fullscreen Windowed mode. Set `-windowed` in your
Steam launch options and restart.

**"GW2 freezes on launch."**
The addon dispatches a synchronous Win32 call into GW2's WndProc on
first manage; very rarely GW2 hangs processing it. Force-close GW2
(Task Manager) and relaunch. The pre-resize guard mitigates the most
common variant of this; the rest is a known GW2 quirk.

**"Stuck with my taskbar hidden."**
Happens if the addon crashes before it can restore. Run this in
PowerShell as your user:
```powershell
Add-Type -Name 'WinApi' -Namespace 'UltrawideFix' -MemberDefinition '[System.Runtime.InteropServices.DllImport("user32.dll", CharSet=System.Runtime.InteropServices.CharSet.Auto)] public static extern System.IntPtr FindWindow(string lpClassName, string lpWindowName); [System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr hWnd, int nCmdShow);'
$primary = [UltrawideFix.WinApi]::FindWindow('Shell_TrayWnd', $null)
if ($primary -ne [System.IntPtr]::Zero) { [UltrawideFix.WinApi]::ShowWindow($primary, 5) | Out-Null }
```

**"I want to disable it temporarily."**
Open Nexus's addon list and uncheck this addon, or click "Exit managed
(original)" in the debug overlay — both restore the original window.

**"Reporting a bug."**
Capture `<your GW2 install>/addons/gw2-ultrawide-fix.log` after
reproducing the issue and attach it to the GitHub issue.

## Known limitations

- The very rare startup freeze noted above. Not yet fully eliminated.
- If GW2 is minimized while in 16:9 fix mode, the black pillars stay
  visible (because they're `HWND_TOPMOST`). Alt-tab handling fixes the
  common case but minimize is not yet hooked.

## Building from source

Requires:
- Visual Studio 2022 or VS Build Tools (the project uses platform
  toolset `v143`).
- Windows 10 SDK or later.

Build:
```bash
"C:/Program Files (x86)/Microsoft Visual Studio/<version>/BuildTools/MSBuild/Current/Bin/MSBuild.exe" \
  gw2-ultrawide-fix.sln \
  -p:Configuration=Release -p:Platform=x64 -v:minimal -nologo -m
```

Output: `build/Release/gw2-ultrawide-fix.dll`.

The project vendors the Nexus API header, the Mumble link header, and
Raidcore's ImGui fork — see `vendor/`. Pinned versions are the ones the
sibling Nexus addons (SlashGG, Compass) compile against; don't switch to
mainline ImGui or a newer Nexus API without testing the ImGui shared-
context binding.

## How it works (brief)

The addon hooks GW2's window with a raw `SetWindowLongPtr(GWLP_WNDPROC)`
subclass to:

1. Strip `WS_OVERLAPPEDWINDOW`, switch to `WS_POPUP`, take ownership of
   the window placement.
2. Detect game state via MumbleLink tick freshness (gameplay vs.
   char-select / cutscene).
3. Resize the window to monitor-fill or centered-16:9 accordingly.
4. Defeat GW2's WndProc fix-up logic — GW2 receives our SetWindowPos and
   re-issues an inflated version of the rect (it treats our coords as a
   client rect and adds `WS_OVERLAPPEDWINDOW`'s NC area). The hook
   intercepts these and reverts them to our intent.
5. Manage the taskbar, two layered black popup windows for the desktop
   strips, and alt-tab focus transitions.

Took several iterations to get all the failure modes pinned. Logs +
diagnostic instrumentation made it tractable.

## License

MIT, see `LICENSE`. Vendored third-party code retains its upstream
license — Dear ImGui is MIT, Mumble headers are BSD/MIT, the Nexus API
header is per Raidcore's repo.

## Credits

- [Raidcore](https://raidcore.gg) for Nexus and the addon ecosystem.
- [Dear ImGui](https://github.com/ocornut/imgui).
- [Mumble](https://github.com/mumble-voip/mumble) for the link plugin
  header and the API design.
