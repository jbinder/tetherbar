# hotspot-switcher

A tray icon for Arch Linux / i3wm that switches an Android phone's tethering on
and off over USB `adb`, and shows at a glance whether the phone is attached and
what is currently tethering.

Written in C against libX11 and cairo only. ~5 MB resident, one thread, and no
polling at all while the phone is unplugged.

![icon states](doc/states.png)

*No phone · idle · Wi-Fi hotspot on · USB tethering on · both on · switching · error*

## Why it looks like this

**Two channels, not one.** The Wi-Fi hotspot (softap) and USB tethering are
controlled separately and shown separately, because on most stock phones only
one of them is actually reachable from an unprivileged `adb shell`. The arcs
show the Wi-Fi hotspot; the plug badge shows USB tethering. States differ in
shape as well as colour, so they survive a 16px bar and colour-blind viewers.

**XEmbed, not StatusNotifierItem.** i3bar's tray implements the XEmbed system
tray protocol. Docking into it directly means the icon does not depend on
`snixembed` (or any other SNI bridge) being alive.

**Push, not poll, for phone presence.** The program holds one socket to the adb
server's `host:track-devices` stream, so plug and unplug arrive as events. While
no phone is attached it does no work at all; tethering state is polled only
while a device is present, and briefly faster right after you toggle something.

## Install

    make
    make install        # ~/.local/bin + a systemd --user unit
    make enable         # autostart with the i3 session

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
| Right click | Menu: toggle either channel, refresh, restart adb server, quit |
| Hover | Tooltip with device serial and both channel states |

From the shell, or an i3 keybinding:

    hotspot-switcher --status            # wifi=off usb=on
    hotspot-switcher --toggle            # flips the primary channel
    hotspot-switcher --toggle wifi
    hotspot-switcher --on usb
    hotspot-switcher --probe             # test what this phone actually allows
    hotspot-switcher --render sheet.png  # preview icon colours

For example:

    bindsym $mod+Shift+t exec --no-startup-id hotspot-switcher --toggle

## Requirements

- `adb`, with USB debugging enabled and this machine authorised on the phone
- a tray in your bar (`tray_output` is on by default in i3bar)

## What actually works on a non-rooted phone

Run `hotspot-switcher --probe` with the phone plugged in; it switches each
channel on, watches whether anything happened, and switches it back off.

**USB tethering usually works.** `svc usb setFunctions` is accepted from the adb
shell on most devices.

**The Wi-Fi hotspot usually does not.** `cmd wifi start-softap` is a privileged
shell command on AOSP, so it fails with:

    SecurityException: Uid 2000 does not have access to start-softap wifi command

Ways around that, in order of preference:

1. Root — set `wifi_cmd_on = su -c 'cmd -w wifi start-softap'` in the config.
2. A companion automation app (Tasker, MacroDroid) listening for a broadcast,
   with `wifi_cmd_on = am broadcast -a your.action.NAME --es state on`.
3. Just use USB tethering, which is the default `primary` channel.

**Secondary Android users are restricted.** If the phone's current user is not
the primary/owner, tethering controls are locked down further. Check with
`adb shell am get-current-user` and `adb shell pm list users`.

## Two traps worth knowing

Both of these were found the hard way while building this, and both are guarded
against in the code and the config comments.

**`svc usb setFunctions rndis` kills adb.** Without `adb` in the function list
the phone drops the adb function and re-enumerates on the USB bus. The tray then
shows no phone, tethering is stuck on, and nothing can switch it back off — you
have to unplug and replug. This is why the defaults are `rndis,adb` for on and
`adb` for off. If your phone vanishes from `adb devices` after a toggle, this is
what happened.

**`dumpsys wifi` cannot be used to read tethering state.** Its output includes
adbd's log buffer, which echoes the command line you just sent — including
whatever pattern you were about to grep for. The check matches its own text and
reports "on" permanently. State is read from `ip -o -4 addr` instead: a tether
interface only carries an IPv4 address while it is genuinely up.

## Configuration

`~/.config/hotspot-switcher/config`, in `key = value` lines. See
[`config.example`](config.example) — it documents every key, including custom
on/off/status commands if your phone needs something unusual.

## Notes

`svc usb setFunctions` sets the USB function directly rather than going through
Android's TetheringManager, so the phone may revert it on its own after a while
(USB re-negotiation, or the system resetting functions). The tray polls, so the
icon will follow the phone rather than showing a stale "on".
