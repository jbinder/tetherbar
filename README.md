# tetherbar

A system tray icon for X11 desktops (i3, polybar, xfce, …) that switches an
Android phone's tethering on and off over USB `adb`, and shows at a glance
whether the phone is attached and what is currently tethering — the Wi-Fi
hotspot, USB tethering, or both. No root needed.

It comes in two parts:

- **`tetherbar`** — the tray daemon on the laptop. C against libX11 and
  cairo only, ~6 MB resident, one thread, no polling while the phone is
  unplugged.
- **Tether Control** (`companion/`) — a 17 KB headless Android app. It exists
  because an unprivileged adb shell cannot start tethering on stock Android; an
  app holding `WRITE_SETTINGS` can, and adb can grant that permission. No UI,
  no network access of its own — it only relays requests to the system's
  TetheringManager.

![icon states](doc/states.png)

*No phone · idle · Wi-Fi hotspot on · USB tethering on · both on · switching · error*

## Install

Requirements: Linux with an X11 session and an XEmbed system tray (i3bar,
polybar, xfce4-panel, awesome, Plasma on X11, …), and an Android phone with USB
debugging enabled. Wayland trays (swaybar, waybar) speak only
StatusNotifierItem and are not supported.

Build dependencies — a C compiler, `pkg-config`, libX11 and cairo — plus `adb`:

    sudo pacman -S base-devel libx11 cairo android-tools            # Arch
    sudo apt install build-essential pkg-config libx11-dev \
                     libcairo2-dev adb                               # Debian/Ubuntu
    sudo dnf install gcc make pkgconf libX11-devel cairo-devel \
                     android-tools                                   # Fedora

Then:

    make
    make install        # daemon → ~/.local/bin, systemd --user unit
    make companion      # build the app and install it on the attached phone
    make enable         # optional: autostart via systemd (see below)

`make companion` needs the Android SDK build-tools and a platform jar
(`ANDROID_HOME`, default `/opt/android-sdk`), a JDK, and the phone attached with
USB debugging authorised. It builds without Gradle, installs the app into the
phone's *current* Android user, grants `WRITE_SETTINGS`, relaxes the hidden-API
check so the app can reach TetheringManager, and runs a dry request so any
refusal shows up in your terminal rather than as a red tray icon.

No Android SDK? Download `tetherctl.apk` from the
[latest release](https://github.com/jbinder/tetherbar/releases/latest) into `companion/` and run
`./companion/install.sh` instead — it does the same steps with the prebuilt
app. If you later switch to building it yourself, uninstall the release app
first (`adb uninstall dev.devj.tetherctl`): Android refuses an update signed
with a different key.

The simplest autostart is to skip systemd and start it from your window
manager, e.g. in the i3 config:

    exec --no-startup-id tetherbar

`make enable` instead binds a systemd user unit to `graphical-session.target`.
Most desktop environments reach that target on their own; plain i3 does not,
because `graphical-session.target` refuses a manual start. One way to get
there is a small target of your own that binds to it,
`~/.config/systemd/user/i3-session.target`:

    [Unit]
    Description=i3 session
    BindsTo=graphical-session.target
    Wants=graphical-session-pre.target
    After=graphical-session-pre.target

started from the i3 config once the environment is handed over:

    exec --no-startup-id "systemctl --user import-environment DISPLAY XAUTHORITY; \
                          systemctl --user start i3-session.target"

## Using it

| Action | Result |
| --- | --- |
| Left click | Status panel: phone, both channels, wireless debugging, adb over Wi-Fi, last error. Fetches fresh state and stays current; closes on another click or when the pointer leaves |
| Middle click | Re-read state from the phone now |
| Right click | Menu: toggle either channel or wireless debugging, refresh, restart adb server, quit |
| Hover | One-line tooltip with the same in short |

From the shell, or an i3 keybinding:

    tetherbar --status            # wifi=off usb=on
    tetherbar --toggle            # flips the primary channel
    tetherbar --toggle wifi
    tetherbar --on usb
    tetherbar --probe             # try both channels, report what works
    tetherbar --adb-wifi          # adb over Wi-Fi; prints 192.168.1.23:5555
    tetherbar --adb-wifi off      # back to USB-only adb
    tetherbar --render sheet.png  # preview icon colours

For example:

    bindsym $mod+Shift+t exec --no-startup-id tetherbar --toggle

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
plug/unplug arrive as events. A phone on USB comes first; without one, the
tray uses the Wi-Fi connection of a phone it knows (see below).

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
- With the cable out, the tray talks to the phone over this connection: the
  status panel shows real values, polled every 15 s to spare the phone's
  radio, and the Wi-Fi hotspot can be switched. Turning the hotspot on
  makes a phone without STA+AP concurrency leave its Wi-Fi network, so the
  connection drops; that is mostly useful for switching it off while the
  laptop is on the hotspot. USB tethering and switching Wireless debugging
  need the cable and are greyed out in the menu.

Change the port with `adb_tcp_port` in the config.

### Reconnecting by itself

Once the phone listens on Wi-Fi, the tray keeps adb connected to it, so an
unplugged phone stays reachable through a laptop suspend, a Wi-Fi change or
the phone leaving and coming back. The adb server gives up on a Wi-Fi device
after a few failed tries and never looks for it again; the tray does:

- It knows a phone once it has seen it over USB, and remembers it with the
  last Wi-Fi address that worked, in `~/.local/state/tetherbar/phones`.
- The adb server's mDNS browser lists each phone as `adb-<serial>-…`, so
  the tray finds its current address even after it changed: `_adb._tcp` for
  `adb tcpip`, `_adb-tls-connect._tcp` for Android's Wireless debugging (see
  below). Without mDNS it tries the last address three times, again after
  every resume or network change.
- After a resume or a change of the laptop's addresses it checks the existing
  connection with `adb shell true`. A connection to a phone that went away
  otherwise stays listed as `device` for many minutes while every command
  hangs. Entries that fail the check, or stay `offline`, are disconnected.
- It does nothing while the phone is on USB, so a plain `adb` does not
  suddenly see two devices. Unplug, and it connects within seconds.
- It checks every 5 s for two minutes after a change, then every 30 s, and
  every minute while connected. Each check is one local request to the adb
  server.

What it cannot do: bring back `adb tcpip` mode after the phone reboots. That
needs USB, or Wireless debugging kept on by the companion app (below), which
survives reboots. mDNS names are not authenticated: a device on the same
network could advertise your phone's serial and get connected (your adb key
then signs its challenge, but never leaves the laptop). Turn it off with
`adb_autoconnect = off`.

### Keeping Android's Wireless debugging on (optional)

Android 11+'s own *Wireless debugging* setting needs no `adb tcpip` and no USB.
Android switches it off, though, every time Wi-Fi disconnects or the access point
changes, and at every boot. Tether Control can switch it back on:

    make companion-adb-wifi        # = ./companion/install-adb-wifi.sh

This installs the app into Android user 0, grants it `WRITE_SECURE_SETTINGS`
over adb, puts it on the battery-optimisation allowlist, and turns the feature
on. Whenever Android clears `adb_wifi_enabled`, or the phone boots, a
JobScheduler job runs as soon as Wi-Fi is up again. It sets the value back to 1,
checking a few times over about 12 seconds, because the system clears it around
that same moment. No service keeps running and no notification is shown.
Without the allowlist entry the jobs would never run: Android parks an app
nobody opens in the NEVER standby bucket.

- It only works on networks where you once ticked *Always allow on this
  network* in the Wireless debugging prompt. Android stores that per access
  point (BSSID), so a mesh or multi-AP network needs each AP approved once. On
  other networks the write is refused, and the app gives up after three tries.
- Each Wi-Fi network gets one restore window of a minute after it connects.
  If Wireless debugging goes off later on the same network, the app leaves it
  off: either you switched it off, or the phone roamed to another access point.
  Toggle Wi-Fi to get it back after a roam.
- User 0 is used because it is running from boot. On a shared phone, user 0
  is the owner's: ask them first. `--user N` picks another user.
- `install-adb-wifi.sh off` stops it, and `status` reports it. Only the adb
  shell can send these commands: the receiver requires `android.permission.DUMP`.
- The address and port are random each time. Find the phone with
  `adb mdns services` (`_adb-tls-connect._tcp`). Your firewall must allow
  mDNS on that interface.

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

Run `tetherbar --probe`. The companion returns the service's own error,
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

`~/.config/tetherbar/config`, in `key = value` lines. See
[`config.example`](config.example) — every key is documented there, including
raw `wifi_cmd_*` / `usb_cmd_*` overrides for rooted phones that want to bypass
the companion.

## License

MIT — see [LICENSE](LICENSE).
