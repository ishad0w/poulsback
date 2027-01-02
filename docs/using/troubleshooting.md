# Troubleshooting

Start here when something does not work after installing Poulsback. Each section below names
what to check first; [collect logs](#collect-logs-for-a-report) before reporting a problem.

First check that the Poulsback kernel runs; the release must contain `poulsback`:

```sh
uname -r
```

Then check that its driver drives the GPU; the output must contain
`Kernel driver in use: poulsback`:

```sh
lspci -k -s 00:02.0
```

If either is missing, there are two possible causes:

- A stock kernel booted. Choose the Poulsback entry in the boot menu: in GRUB under **Advanced
  options**, on Alpine in the top-level menu; see [Boot and check the
  stack](install.md#boot-and-check-the-stack).
- The driver did not start; see [Driver start at boot](#driver-start-at-boot).

The desktop then shows a notification at login that says so.

## Black screen

- **No picture from the start, not even GRUB:** not a driver problem; check the panel and
  external display before the system boots.
- **The picture goes dark when the desktop should start:** switch to a text console with
  Ctrl+Alt+F2 (F3 to F6 also work) and log in.
    - If the console shows text, the display server failed. Check that the driver runs, as at the
      top of this page, then read
      `/var/log/Xorg.0.log` (or `~/.local/share/xorg/Xorg.0.log`) for lines starting with `(EE)`,
      ignoring the [harmless ones](#harmless-warnings), or the compositor's log.
    - If the console is dark too, boot once without the driver as below and collect the previous
      boot's kernel log.
- **An external display stays dark:** check which outputs your board has in
  [Devices](../devices/index.md), and run this to see whether the output is connected and has a
  mode:

    ```sh
    xrandr
    ```

    On a Tunnel Creek machine a monitor may be connected, or switched on, after the start; the picture
    comes within some 10 seconds. If the screen stays dark longer than that, restart the machine with
    the monitor connected and switched on, and report it.

    A VGA monitor that the output does not sense, behind a switch box for example, stays
    `disconnected`. Force its output on, then choose a mode; without the monitor's data there are modes
    up to 1024x768. `xrandr` is for an X session; under Wayland choose the mode in the compositor's
    settings:

    ```sh
    echo on | sudo tee /sys/class/drm/card*-VGA-1/status
    xrandr --output VGA-1 --mode 1024x768
    ```

    `detect` in place of `on` ends it. `video=VGA-1:e` on the
    [kernel command line](install.md#boot-and-check-the-stack) forces the output on from the start.

- **A game left the panel in a small mode:** a killed SDL 1.2 or Quake-engine game cannot switch
  back itself. This restores the preferred mode:

    ```sh
    xrandr --output <output> --auto
    ```

- **The desktop starts on a fallback driver or not at all after a cold boot:** see
  [Driver start at boot](#driver-start-at-boot).
- **X ends when you return from a text console, or an output stays dark after it was switched off and
  on:** this can happen when X started over a graphical boot splash (the first only if X uses
  another mode than the one the machine booted in). Remove `splash` from the
  [kernel command line](install.md#boot-and-check-the-stack) and reboot.
- **A [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#quirks) stops responding for about
  five minutes while idle:** a platform deep-idle HPET broadcast stall
  ([Poulsbo timing](../hardware/platforms.md#poulsbo-timing)), not a driver bug. Booting with
  `intel_idle.max_cstate=1` avoids it; packages never change the boot configuration.

**To boot without the driver**, press `e` on the GRUB entry, append `module_blacklist=poulsback`
to the `linux` line and press Ctrl+X. In extlinux's menu press Tab on the entry, append it and press
Enter. Or boot the distribution's recovery kernel.

## Wi-Fi or Bluetooth is missing

If an adapter works under your distribution's kernel but not under the Poulsback kernel, and
`sudo dmesg` shows "Direct firmware load for … failed with error -2", install your distribution's
firmware package. On Void and Alpine also upgrade: Poulsback kernels up to 0.20261217 cannot read
their `.zst` files.

## No acceleration

The desktop or a game is slow, or a game refuses to start for lack of OpenGL. In that session,
run:

```sh
glxinfo -B
```

`direct rendering: Yes` with a renderer that names Poulsback is accelerated. `llvmpipe` or
`softpipe` means software rendering:

- check the driver as at the top of this page;
- on Wayland, the compositor and each client choose their renderers separately: see
  [desktop renderer checks](desktops.md);
- with `poulsback-exclusive` on Debian, a stock kernel falls back to software on purpose; on
  Void, EGL applications then do not start at all
  ([install](install.md#install-the-stack)).

The driver offers OpenGL 2.1 and OpenGL ES 2.0. A game that needs OpenGL 3 or later does not run
on it; see [limits](limits.md).

OpenArena on Debian starts with its OpenGL 2 renderer, which runs a long shader program for most
walls. If the game is slow, start it with `openarena +set cl_renderer opengl1`: the OpenGL 1
renderer needs no shader programs. The game keeps that choice for later starts.

## The GPU was reset

If an application stops drawing, or the desktop turns slow, in the middle of a session, look for a
GPU reset in the kernel log:

```sh
sudo dmesg | grep -E 'GPU reset after a loss|acceleration off until reboot'
```

- **`GPU reset after a loss (...): ready`:** a job hung or failed, and the driver reset the GPU. The
  GPU works again. Restart the application that stopped drawing; if the whole desktop lost
  acceleration, log out and in again.
- **`acceleration off until reboot`:** the driver could not reset the GPU safely. The display goes on
  without acceleration; save your work and reboot.

[Isolation between clients](limits.md#isolation-between-clients) lists what causes a reset and who is
affected; [SGX recovery](../architecture/lifetime.md#sgx-recovery) explains how it works. Please
[collect logs](#collect-logs-for-a-report) and report it, with the hang dump taken before you
reboot.

## Video plays in software

High CPU use and dropped frames during playback usually mean the player decodes in software.

- This lists the profiles the video engine decodes; your clip's codec must be one of them
  ([playback](playback.md)):

    ```sh
    vainfo
    ```

- mpv: run `mpv -v` and look for the selected `hwdec`. A distribution's mpv needs `hwdec=vaapi`
  in `~/.config/mpv/mpv.conf`; the opt-in `poulsback-mpv` package sets it. On OpenGL ES 2.0, mpv
  before 0.42 needs `hwdec=auto-safe` instead ([copies](playback.md#when-the-player-copies)). mpv
  decodes MPEG-2 and MPEG-4 Part 2 in software by default.
- GStreamer players (Totem, Parole, WebKitGTK browsers such as Epiphany) use the video engine
  only with the variables that the `gstreamer-va` [environment set](environment.md) sets in new
  sessions. Log out and in again after installing, and check the set with this command
  ([GStreamer](playback.md#gstreamer-with-the-va-plugin)):

    ```sh
    poulsback-env list
    ```

- A stream the decoder cannot handle, such as MPEG-4 with global motion compensation, falls back
  to software at its start; that is expected.

## A browser is slow under Wayland, or a program finds no OpenGL 3

Signs in a WebKitGTK browser (Epiphany, MiniBrowser): pages scroll slowly, WebGL shows a few frames
per second or a black area, videos drop frames, and the terminal says "Disabled hardware
acceleration because GTK failed to initialize GL".

WebKitGTK browsers built with GTK 3 (Epiphany before version 44) use the GPU under Wayland only with
`GDK_GL=gles:legacy`. The `gtk3-gles` [environment set](environment.md#gtk-programs-and-opengl) sets
it in new sessions and is off by default. With GTK 3 before 3.24.39, as in Debian 12, it swaps red
and blue in Epiphany's pages: a fault of that GTK, and the reason to leave the set off there. With a
newer GTK 3 turn it on, then log out and in again:

```sh
poulsback-env enable --user gtk3-gles
```

For a try, one program is enough: `GDK_GL=gles:legacy epiphany`. A browser built with GTK 4 does not
read the variable, so the set changes nothing for it.

Run this in a terminal of the session; it prints `gles:legacy` when the set applies:

```sh
echo "$GDK_GL"
```

If it prints nothing, check `poulsback-env list` and
[where sessions read it](environment.md#where-sessions-read-it).

A program that needs OpenGL 3 or later cannot use the driver, which offers OpenGL 2.1. It can draw
on the CPU, slowly: `LIBGL_ALWAYS_SOFTWARE=1` makes Poulsback leave the program to the system Mesa
and its software renderer. Under Wayland:

```sh
GDK_GL= LIBGL_ALWAYS_SOFTWARE=1 program
```

Under X11, where most programs use GLX, name the system Mesa as well:

```sh
GDK_GL= __GLX_VENDOR_LIBRARY_NAME=mesa LIBGL_ALWAYS_SOFTWARE=1 program
```

Firefox draws pages on the GPU only with OpenGL 3.0 or newer. The driver offers 2.1, so Firefox
draws them on the CPU, under X11 too. Epiphany can use the GPU: open `webkit://gpu` in it and look
whether the renderer names Poulsback. On a
[Sony VAIO P (Gen 1)](../devices/umpc/sony-vaio-p-gen-1.md#browser-scrolling) under X11 it scrolled a
test page about four times as fast as Firefox.

## Won't suspend

The driver names the reason in the kernel log:

```sh
journalctl -k -b | grep -E 'System sleep refused|display still in use'
```

Without systemd's journal, use this instead:

```sh
sudo dmesg | grep -E 'System sleep refused|display still in use'
```

With logind the desktop shows it as a sleep inhibitor (with elogind the command is
`elogind-inhibit --list`):

```sh
systemd-inhibit --list
```

[When suspend is refused](limits.md#when-suspend-is-refused) explains each reason. After a GPU
or video error a reboot restores suspend. On Oak Trail boards other than the Fujitsu Q550/C
suspend is unqualified, and off where the driver does not support the board's power ports or memory
layout: [report how it goes](#system-sleep-on-oak-trail).

## Harmless warnings

Most of these lines appear in healthy systems and need no action; where one does, its row says so:

| Where | Line | Why |
| --- | --- | --- |
| `Xorg.0.log` | `(EE) Failed to load module "psb"`, `"psbdrv"` or `"fbdev"` | X's autoconfiguration also tries older drivers for this GPU (`psb`, `psbdrv`) and the generic `fbdev`; they are not installed. |
| Kernel log | `HDMI function unavailable (N)` | The board has no usable HDMI function (GMA 600); the panel runs without it. Only a problem if the board has an HDMI port you expected to work. |
| Kernel log | `Tunnel Creek: SDVO link set up` | The firmware left the HDMI port's link unset, as it may when it finds no monitor, and the driver set it up. |
| Kernel log | `Tunnel Creek: SDVO link in an unknown state (…)`, `SDVO link does not take its set-up (…)` | HDMI stays dark. Restart the machine with the monitor connected, and report it with the whole log. |
| Kernel log | `HDMI is not supported yet` | At each mode change with an HDMI monitor on Tunnel Creek. The picture works; the driver only sends the monitor no description of it (an AVI infoframe). |
| Kernel log | `Tunnel Creek: the HDMI receiver does not wake (…)` | HDMI stays dark. Restart the machine with the monitor connected, and report it with the whole log. |
| Kernel log | `Tunnel Creek: … no HDMI`, `no GMBUS` | The driver found no second display function, its control bus failed, or the HDMI chip did not start. Only a problem if it has an HDMI port you expected to work; then please report it with the whole log. |
| Kernel log | `no GMBUS, so no SDVO output` | The driver could not set up the display's control bus, so a monitor on the VGA, DVI or TV output stays dark. The built-in panel works. Restart the machine; if it comes again, report it with the whole log. |
| Kernel log | `Tunnel Creek: pipe B's PLL does not lock` | This mode cannot be shown over HDMI; choose another one and report it. |
| Kernel log | `GTT owned by the driver at …` | A Tunnel Creek firmware without a GTT of its own: there is no text console, use ssh. |
| Kernel log | `Unknown revision of GCT!`, `Unable to read GCT!` | The firmware's display table has a revision the driver does not read, or names a panel that it does not hold; the driver uses the other firmware tables and the panel's own data. |
| Kernel log | `VBT signature missing` | The firmware carries no video BIOS table; the driver uses the panel's own data. Expected on a Tunnel Creek board without a panel. |
| Kernel log | `No ddc adapter available!` | The panel gave no EDID; the driver uses the firmware's data. Normal on the Q550/C and on a Tunnel Creek board without a panel. |
| Kernel log | `Found no modes on the lvds, ignoring the LVDS` | No panel was found. Expected on a Tunnel Creek board without one; on a device with a panel, please report it. |
| Kernel log | `System sleep refused (busy): …` | A client's image was on a display plane at suspend, or the GPU had more than 10 seconds of work queued; the next attempt usually works. |

A line that is not here and starts with `(EE)` or comes with a call trace is worth a report.

## Collect logs for a report

Collect these right after the problem, or from the next boot for a hang or black screen:

```sh
journalctl -k -b > kernel.log            # this boot's kernel log
journalctl -k -b -1 > kernel-prev.log    # the previous boot's, after a hang or reboot
cp /var/log/Xorg.0.log . 2>/dev/null     # X11; or ~/.local/share/xorg/Xorg.0.log
lspci -nnk > lspci.txt
uname -r > version.txt
glxinfo -B >> version.txt 2>&1
vainfo >> version.txt 2>&1
```

Without systemd's journal (Void, Alpine, Gentoo with OpenRC), use this command, and
`/var/log/messages` if your system writes it:

```sh
sudo dmesg > kernel.log
```

`journalctl -b -1` needs a persistent journal: create `/var/log/journal` once if it does not exist.

After a [GPU reset or loss](#the-gpu-was-reset), also save the
[hang dump](../internals/kernel/diagnostics.md#hang-dump), what the GPU was doing at that moment.
Do it before you reboot: a reboot clears it.

```sh
sudo cat /sys/kernel/debug/poulsback/hang > hang.txt
```

An empty file means the GPU was not lost since the driver was loaded. The file holds job numbers,
times, error codes, GPU status registers and GPU addresses, but no window content and no program
names.

If the screen is dark, log in on a text console (Ctrl+Alt+F2) or over ssh to run these.

Describe the board, what you did, what you expected and what happened. Send the first error,
not only the last: later errors often follow from it.

## Driver start at boot

Each Poulsback kernel loads `poulsback.ko` before any display manager starts, so
`/dev/dri/card0` exists by then: from the initramfs, before the root file system is mounted, or on
Alpine in the boot runlevel:

| Target | What loads it | Check |
| --- | --- | --- |
| Debian 12 and 13 | The `poulsback-initramfs` package's initramfs-tools hook (its dracut module with dracut) | `lsinitramfs /boot/initrd.img-$(uname -r) \| grep poulsback.ko` |
| Void | The `poulsback-initramfs` package's dracut module | `lsinitrd /boot/initramfs-$(uname -r).img \| grep poulsback.ko` |
| Gentoo | The dracut module in `x11-drivers/poulsback-bin`, for installkernel's default dracut generator | As on Void |
| Alpine | `/usr/lib/modules-load.d/poulsback.conf` in `poulsback-boot`, read by OpenRC's `modules` service in the boot runlevel | `rc-update show boot` lists `modules` |

The hook and the dracut module copy the module only into the image of a kernel that carries it.
The initramfs udev then loads it by its device ID, so `modprobe.blacklist=poulsback` still
applies.

The distribution's own kernels get nothing and no message. Installing the package rebuilds the image
of each Poulsback kernel installed before it. The packages never block `gma500_gfx`: that module and
ours never exist in the same kernel.

On X11, `/var/log/Xorg.0.log` names the Poulsback DDX on the platform device. If the DDX refuses
the device, the log has a `poulsback: not driving /dev/dri/card0:` line. This happens when the
kernel's buffer interface is not the DDX's or the device has no display. The server then
tries the next driver (modesetting, fbdev, vesa) and does not stop with "no screens found".

On a Tunnel Creek machine the driver refuses a board it does not know, and the kernel log says why:

- `GTT root … is in system RAM`: another kernel ran the driver before this one without a restart in
  between (`kexec`). Restart the machine.
- `Tunnel Creek: host bridge …`, `fuse word …, unknown SKU`, `GTT root … did not stick` or
  `SGX core … revision …: not qualified`: please [report it](#collect-logs-for-a-report) with the
  whole log.

Booted [without the driver](#black-screen), the Poulsback kernel has no KMS driver. Xorg then needs
a generic one: `vesa`, which `poulsback-xorg` brings
([its limits](install.md#select-the-packages)), or `fbdev`, which runs on the firmware framebuffer
if your distribution installed it. XLibre has no fallback. Where none works, X ends with "no screens
found"; use a text console or the recovery kernel.

**Alpine:** mkinitfs takes its features only from `/etc/mkinitfs/mkinitfs.conf`, which the
packages leave alone. To load the driver inside the initramfs as well, add `kms` to its
`features` line, then reinstall the kernel package or run:

```sh
mkinitfs -o /boot/initramfs-<release> <release>
```

**Gentoo with genkernel:** a genkernel image carries no DRM driver. Use installkernel's default
dracut generator, which takes the module.

**Display manager restarts:** systemd stops restarting a failing display manager after the
unit's start limit (by default five starts in ten seconds). runit, Void's service supervisor,
restarts a failing service every second without a limit. Stop the loop from a text console:

```sh
sv down <service>
```

Take the link out of `/var/service` to keep it off until fixed.

## System sleep on Oak Trail

Suspend to RAM is qualified on the
[Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power). Every other
Oak Trail board (GMA 600, `8086:4100` to `8086:4107`) has it enabled but unqualified: please report
how it goes, unless its load says that sleep is off. The driver logs the host bridge, the power
ports it found and whether the board can sleep:

```text
Oak Trail host bridge 8086:4110 rev 04
Oak Trail ports APM 0x1180 OSPM 0x1100
System sleep qualified (Q550/C)
```

On another board the last line is `System sleep enabled, unqualified on this board`. A board whose
ports cannot be used says `islands and sleep off` with the reason, one with another memory layout
`System sleep off` with its sizes, and suspend is refused there.

For a report, send:

- the board's name;
- those lines from the log;
- the output of this command:

    ```sh
    lspci -nn -s 00:02.0
    ```

- the lines this prints after one suspend and resume:

    ```sh
    sudo dmesg | grep -E 'poulsback|PM: '
    ```

- what the screen showed after the resume (panel, HDMI, X).

## Developer reference

Start with the operation that failed and the process that reported it. A missing connector,
a software-rendered client and a stalled GPU job have different causes. Record the board,
kernel and driver versions, session type, connected output and first error.

| Symptom | First observation | What it establishes |
| --- | --- | --- |
| The expected display is dark | Check the connector and selected mode in the display server. Compare with [Devices](../devices/index.md). | A connected output and a configured mode identify the display path. A successful draw alone cannot establish scanout. |
| A GL window renders slowly | Run `glxinfo -B` in that X11 or Xwayland session and read its renderer and direct-rendering fields. Check the compositor log separately. | Client and compositor select their own renderers. |
| A player cannot decode or display a picture | Read `vainfo` for the node and profile the player uses. Check the player's selected decode and presentation paths. | An advertised profile, a completed decode and a presented surface are separate observations. See [playback](playback.md). |
| An operation is refused | Save the client's first error and inspect dmesg for a Poulsback error site. Check the [logging modes](#modes-and-outputs) for which refusals are visible. | The source site identifies the failed check. Repeated errors or an empty log alone cannot establish the GPU's state. |
| A game left the panel in a small mode | Run `xrandr` and read the output's current mode; a killed SDL 1.2 or Quake-engine game cannot switch back. | `xrandr --output <output> --auto` sets the preferred mode again. See [VidMode mode switches](../internals/xorg.md#vidmode-mode-switches). |
| The engine reports HOLD | Preserve the first error and the [engine status](../internals/kernel/diagnostics.md#engine-debugfs). Follow the [resource lifetime rules](../architecture/lifetime.md). | A failed client fence cannot prove that the hardware has stopped using its buffers. |
| A [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#quirks) stops responding for about five minutes while idle | Read `/proc/cmdline` for `intel_idle.max_cstate` and the idle states in `/sys/devices/system/cpu/cpu0/cpuidle/`. | With idle states deeper than C1 enabled, the length fits a missed [HPET broadcast wake](../hardware/platforms.md#poulsbo-timing), platform behaviour rather than a driver stall. Booting with `intel_idle.max_cstate=1` avoids it; packages never change the boot configuration. |
| The desktop starts on a fallback driver or not at all after a cold boot | Check that the Poulsback driver bound before the display manager started, as [Driver start at boot](#driver-start-at-boot) describes. | A display manager that started before `/dev/dri/card0` existed runs X on a generic driver, or X ends with "no screens found". |

### Modes and outputs

The module's `debug` parameter selects what is logged or counted. The table below covers
diagnostic controls. [Configuration](../reference/configuration.md) covers other settings.
`debug=0x28` enables submit and dmesg. `debug=0xff` selects all eight logging categories,
with dynamic debug still needed for the `mmu` callsites.

| Mode or flag | Exact setting | Enables | Severity | Read it at | Expect | Cost |
| --- | --- | --- | --- | --- | --- | --- |
| Production | `debug=0`, no variable | The always-on rows below only | As in those rows | As in those rows | Nothing from a healthy run | See [measured cost](#measured-cost) |
| Submission and lifecycle | `debug=0x28` | `0x8` and `0x20` | `KERN_NOTICE`, `KERN_INFO` | dmesg | Refusals with their source lines; lifecycle records with an error or reason | See [measured cost](#measured-cost) |
| Everything on | `debug=0xff`, plus dynamic debug for `mmu` | Every bit below | As in those rows | As in those rows | More logging; state it when comparing performance | Not measured |
| Metrics on | `debug=0x40` and `POULSBACK_METRICS=PATH` | `0x40` and the Mesa samples | None: files | Debugfs and `PATH.PID` | See those rows | See [measured cost](#measured-cost) |
| Bit `0x1` core | `debug` | Every epoch and lease record | None: tracepoint; `KERN_INFO` with `0x20` | `/proc/poulsback_cached_lifecycle` | Bind, PM, quiesce and claim records | Not measured |
| Bit `0x2` mmu | `debug` and dynamic debug | BO, VM, context, job and fence lifetime | `KERN_DEBUG` | dmesg | Records per object and job | Not measured |
| Bit `0x4` engine | `debug` | Engine transition records: each job's submit, run, TA, raster and 2D starts and ends, and the engine interrupts, on `CLOCK_MONOTONIC` | None: a file | `/sys/kernel/debug/poulsback/transitions` ([records](../internals/kernel/diagnostics.md#engine-transitions)) | Several records per job and one per interrupt; `records` − `kept` lost | A clock read, a lock and 16 bytes per record (1 MiB ring); not measured; read after the window |
| Bit `0x8` submit | `debug` | `POULSBACK_REFUSE()` records | `KERN_NOTICE`, rate-limited | dmesg | `poulsback errsite <error> <file>:<line>` per refused request | A log line per refusal |
| Bit `0x10` display | `debug` | Vblank and flip timing | None: a file | Debugfs `dri/N/poulsback_flips` | Timing records | A pipe position read per vblank |
| Bit `0x20` dmesg | `debug` | Delivered lifecycle records in dmesg | `KERN_INFO`, rate-limited | dmesg | `poulsback: diag …` lines | A log line per record |
| Bit `0x40` metrics | `debug` | Budget, GPU, video, GTT and client keys | None: a file | `/sys/kernel/debug/poulsback/metrics` | [Key table](../internals/kernel/diagnostics.md#run-metrics); `enabled 1` | A clock read at TA finish, stores per job, the reader's own work |
| Bit `0x80` spm | `debug` | The state each partial render loads: per region its count, tail page, that page's last four non-zero words | `KERN_INFO`, not rate-limited | dmesg | `spm tails:` lines, a header and one per non-empty region. Not a termination check. Limits: words can be stale from an older stream, only the newest chunk is shown, region 16 holds vertex data, and a tail can be the page the MTE was denied | Up to 18 lines and 17 page flushes per partial render |
| `POULSBACK_METRICS=PATH` | Client environment | One JSON sample per 100 swaps, swap timing | None: a file | `PATH.PID`, [keys](../development/diagnostics.md#run-metrics) | `final 1` at normal exit | A clock per swap, a write per sample |
| `POULSBACK_TRACE=1` | Client environment | Driver decisions and timing | None: stderr | Client stderr, `poulsback trace:` | Many lines | Adds work; state it when comparing |
| Always: error site | Any mask | `POULSBACK_ERRSITE()` records, including the BO budget's `-ENOSPC` | `KERN_NOTICE`, rate-limited per site | dmesg | None without a failure; a record names its source line | Only when hit |
| Always: site counts | Any mask, while loaded | Hits and first time of every error and refusal site | None: a file | `/sys/kernel/debug/poulsback/metrics`, `errsite.*`, `refuse.*` | Only sites hit | One call and one atomic per hit |
| Always: lifecycle errors | Any mask | Lifecycle records with an error or reason | None: tracepoint; `KERN_INFO` with `0x20` | `/proc/poulsback_cached_lifecycle` | None without a loss or reason | Only when hit |
| Always: engine file | Any mask, after the first context | [Engine counters](../internals/kernel/diagnostics.md#engine-debugfs) | None: a file | Debugfs `dri/N/poulsback_engine` | `state ready` | Only when read |
| Always: hang dump | Any mask, while loaded; root only (mode 0400) | What the GPU was doing at the first and at the latest loss ([records](../internals/kernel/diagnostics.md#hang-dump)) | None: a file | `/sys/kernel/debug/poulsback/hang` | Empty without a loss | Nothing before a loss |
| Always: overlay file | Any mask | The [overlay plane](../internals/kernel/overlay.md#overlay-plane)'s state (on, pipe, held, session, images, stuck, borrowed), its load counters `writes`, `loaded` and `early`, its registers while a session exists and the image's main words | None: a file | Debugfs `dri/N/poulsback_overlay` | `writes` and `loaded` rise by one per frame the plane shows, `early 0`, `held 0` | Only when read |
| Always: video file | Any mask | The video decoder's state, picture, reset and [resubmit](../internals/video/va-driver.md#completion-recovery-and-hold) counts ([fields](../internals/kernel/diagnostics.md#other-debugfs-files)) | None: a file | Debugfs `dri/N/poulsback_video` | `state: ready` once a player has used the decoder, `failed: 0` | Only when read |
| Always: scanout readback | Any mask; root only (mode 0400) | What pipe A's or pipe B's primary plane scans out, copied once at open: a header line, then the visible rows ([scanout readback](../internals/kernel/display.md#scanout-readback-debugging)) | None: a file | Debugfs `dri/N/poulsback_scanout_a`, `dri/N/poulsback_scanout_b` | `note=ok`, `same_fb=1` | One copy of the scanned image per open |
| Always: client refusals | No variable | First line per site and errno, repeats at powers of ten, totals at exit | None: stderr | Client stderr, `poulsback: refused …` | None without a refusal | Plain counts on refusal paths |

Set the mask at load with this command, or with `poulsback.debug=0x28` on the kernel command line:

```sh
modprobe poulsback debug=0x28
```

Change it at runtime, as root:

```sh
echo 0x28 > /sys/module/poulsback/parameters/debug
```

Set at runtime, the `gpu.*` time counters count from then on. The `mmu` records also need their
dynamic-debug callsites enabled.

#### What debug=0 shows

A BO budget refusal stays visible at `debug=0`:

- as `poulsback errsite -ENOSPC` records in dmesg;
- as a count in `poulsback/metrics`;
- in client stderr as a `poulsback: refused` line, repeating at powers of ten, then
  `poulsback: refused N times with errno 28 in this client` at normal exit.

Measured on a device.

A GL context that met capacity names it in client stderr at `debug=0`: the first skipped
operation of each fragment program and reason, the first dropped frame, and one
`poulsback: capacity:` line at destroy ([engine frames](../internals/mesa/frames.md#engine-frames)).

At `debug=0`, `POULSBACK_REFUSE()` increments the kernel's per-site counters without
printing a dmesg line. While the module is loaded, hit sites appear under `refuse.*`
in `poulsback/metrics`. For example, this includes a refusal when the display window has
no free image slot. Set the submit bit to include refusal messages in dmesg.

#### Measured cost

Off, a job pays one branch at TA finish and one at release, and a swap one branch. Comparing no
metrics code, metrics compiled in and off, and metrics on with sampling, all at
`debug=0x28`, no difference separates from boot-to-boot noise (0.9 % on the Dell
Inspiron 1210, 1.3 % on the Fujitsu LOOX U/C50N). Nor does `debug=0` against `debug=0x28`, measured
on the LOOX U/C50N only. A cost under about 1 %
is not excluded.

The check covered 3000 frames of one workload (gears). Frame hashes and
verdicts matched in every repeat. The measured cost applies to that workload.
