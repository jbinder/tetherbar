# hotspot-switcher

A tray icon for Arch Linux / i3wm that switches an Android phone's tethering on
and off over USB `adb`, and shows at a glance whether the phone is attached and
what is currently tethering — the Wi-Fi hotspot, USB tethering, or both.

It comes in two parts:

- **`hotspot-switcher`** — the tray daemon on the laptop. C against libX11 and
  cairo only, ~6 MB resident, one thread, no polling while the phone is
  unplugged.
- **Tether Control** (`companion/`) — a 13 KB headless Android app. It exists
  because an unprivileged adb shell cannot start tethering on stock Android; an
  app holding `WRITE_SETTINGS` can, and adb can grant that permission. No UI,
  no network access of its own — it only relays requests to the system's
  TetheringManager.

![icon states](doc/states.png)

*No phone · idle · Wi-Fi hotspot on · USB tethering on · both on · switching · error*

## Install

    make
    make install        # daemon → ~/.local/bin, systemd --user unit
    make companion      # build the app and install it on the attached phone
    make enable         # autostart with the i3 session

`make companion` needs the Android SDK build-tools and a platform jar
(`ANDROID_HOME`, default `/opt/android-sdk`), a JDK, and the phone attached with
USB debugging authorised. It builds without Gradle, installs the app into the
phone's *current* Android user, grants `WRITE_SETTINGS`, relaxes the hidden-API
check so the app can reach TetheringManager, and runs a dry request so any
refusal shows up in your terminal rather than as a red tray icon.

`make enable` binds the unit to `graphical-session.target`. On i3 that target is
only reached if your i3 config hands the session environment to systemd — this
repo assumes the arrangement you already have:

    exec --no-startup-id "systemctl --user import-environment DISPLAY XAUTHORITY; \
                          systemctl --user start i3-session.target"

If you would rather not involve systemd, `make disable` and add this instead:

    exec --no-startup-id hotspot-switcher

## Using it

| Action | Result |
| --- | --- |
| Left click | Toggle the `primary` channel (default: USB tethering) |
| Middle click | Re-read state from the phone now |
| Right click | Menu: toggle either channel or wireless debugging, refresh, restart adb server, quit |
| Hover | Tooltip with device serial, both channel states, and the `ip:port` while wireless debugging is on |

From the shell, or an i3 keybinding:

    hotspot-switcher --status            # wifi=off usb=on
    hotspot-switcher --toggle            # flips the primary channel
    hotspot-switcher --toggle wifi
    hotspot-switcher --on usb
    hotspot-switcher --probe             # try both channels, report what works
    hotspot-switcher --adb-wifi          # adb over Wi-Fi; prints 192.168.1.23:5555
    hotspot-switcher --adb-wifi off      # back to USB-only adb
    hotspot-switcher --render sheet.png  # preview icon colours

For example:

    bindsym $mod+Shift+t exec --no-startup-id hotspot-switcher --toggle

Note that on phones without STA+AP concurrency (most mid-range ones), starting
the hotspot disconnects the phone from its own Wi-Fi network — that is Android,
not this tool. The phone reconnects when the hotspot stops.

## How it works

**Switching** — the daemon runs
`am broadcast --user current -n dev.devj.tetherctl/.TetherReceiver …` over adb.
The receiver calls `TetheringManager.startTethering()` / `stopTethering()` and
reports the service's answer back through the broadcast result, which `am`
prints; so the daemon learns immediately whether the phone accepted, refused
(and why), or has no companion installed. If the phone accepts but the
interface does not come up within 12 s, the daemon re-requests once — a Wi-Fi
start can lose a race against the Wi-Fi client being torn down.

**State** — read from `dumpsys tethering`'s *Tether state* list, which is what
the service itself believes, e.g. `wlan0 - TetheredState`. Polled every 4 s
while a phone is attached, faster for a few seconds after a toggle.

**Presence** — one socket to the adb server's `host:track-devices` stream, so
plug/unplug arrive as events. Only USB devices are considered.

**Tray** — native XEmbed. i3bar speaks XEmbed, not StatusNotifierItem, so
docking directly means no dependency on `snixembed` being alive. The icon
re-docks by itself if i3bar restarts.

## Wireless debugging

The menu's *Wireless debugging* entry (or `--adb-wifi`) runs `adb tcpip 5555`
against the attached phone. adbd restarts listening on TCP as well as USB, and
the phone's Wi-Fi address shows in the menu, the tooltip and a notification.
The command to use is also put on the clipboard, for Ctrl+V or middle-click
paste:

    adb connect 192.168.1.23:5555

While the mode is on, the menu has *Copy "adb connect" command* to copy it
again. `--adb-wifi` copies it through `xclip` if that is installed. The tray
icon owns the clipboard itself and needs no extra tool.

No pairing code is involved. This is the classic `adb tcpip` mode, not
Android 11's *Wireless debugging* setting, and the phone already trusts this
laptop's key from USB. Things to know:

- adbd restarts, so the phone drops off USB for a second or two and any
  running adb session to it, including other tools sharing the adb server, is
  cut.
- The mode lasts until the phone reboots or you switch it off (`adb usb`).
- The address is whatever the phone has on Wi-Fi. With the hotspot on, on a
  phone without STA+AP concurrency, that is the hotspot's own address, which
  is reachable only from devices on the hotspot.
- The port is listening on every network the phone joins. Anyone on that
  network whose adb key the phone has authorised can connect. Switch it off
  when you are on networks you don't trust.
- The tray still watches the phone over USB only. Wireless debugging is for
  you (or another machine) to connect to.

Change the port with `adb_tcp_port` in the config.

## Why the companion app

Three things were tried before it, all on a stock, non-rooted phone whose
current Android user was a secondary profile:

| Approach | Result |
| --- | --- |
| `cmd wifi start-softap` | `SecurityException: Uid 2000 does not have access` — a privileged shell command on AOSP |
| `svc usb setFunctions rndis` | Flips the USB gadget mode but never tells the Tethering service. The service reverts it within ~4 s, and the re-enumeration can knock the phone off the USB bus entirely until replugged. `rndis,adb` is not a valid function list and is silently ignored |
| App with `WRITE_SETTINGS` → `TetheringManager` | Works for both channels, including from a secondary user. Requests stick because they are real |

The permission model: `TetheringService` accepts `startTethering` from callers
holding `TETHER_PRIVILEGED` (system) *or* `WRITE_SETTINGS` (any app, granted by
the user — or by `appops` from adb). Contrary to first appearances, the
secondary-user restriction is a Settings *UI* matter; the service itself has no
admin-user check.

## If the hotspot refuses

Run `hotspot-switcher --probe`. The companion returns the service's own error,
spelled out — e.g. *carrier entitlement/provisioning failed* if your carrier
blocks tethering, or *WRITE_SETTINGS not granted* if the appops grant was lost
(re-run `make companion`). A red icon shows the same text in its tooltip for
12 s, then falls back to the phone's real state.

## Two traps worth knowing

**`svc usb setFunctions rndis` can kill adb.** Without the Tethering service
behind it the phone re-enumerates, and sometimes drops off USB. Don't put it in
`usb_cmd_on` unless you're rooted and know your phone tolerates it.

**`dumpsys wifi` cannot be used to read tethering state.** Its output includes
adbd's log buffer, which echoes the command line you just sent — including
whatever pattern you were about to grep for. The check matches its own text and
reports "on" permanently. The default status command uses `dumpsys tethering`,
and writes its pattern as `Tethered[S]tate` so it can never match itself.

## Configuration

`~/.config/hotspot-switcher/config`, in `key = value` lines. See
[`config.example`](config.example) — every key is documented there, including
raw `wifi_cmd_*` / `usb_cmd_*` overrides for rooted phones that want to bypass
the companion.
