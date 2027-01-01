# Desktops

Poulsback can supply both the display and rendering paths for an X11 or Wayland desktop.
The display server, compositor and clients can choose different rendering paths. Identify
which process produced an observation before using it to diagnose a slow or blank window.

## Xorg and XLibre

Use the DDX built for the installed X server. The driver provides EXA acceleration, DRI3
buffer sharing and Present. A fullscreen buffer suitable for scanout can be flipped, while
other windows can require a copy. The [Xorg driver](../internals/xorg.md) owns those choices.
Use the [X server packages](install.md#metapackages) for the installed server ABI.

On either X server, this reports direct rendering and the renderer name for that client:

```sh
glxinfo -B
```

The server's log identifies its display driver. See the
[DDX options](../reference/configuration.md) if the server selects a different DRM card.

## Wayland and Xwayland

In the DRM-backed Wayland GPU paths described here, the compositor opens the DRM device
for display and uses Mesa's EGL and GBM interfaces for rendering and buffers.
Check the compositor log for its backend, renderer, enabled output and mode. A nested
session or Pixman renderer has a different display or rendering path. A Wayland EGL
client reports its own context.

The distribution supplies Xwayland, which presents through the Wayland compositor. The
Poulsback DDX package is for standalone Xorg and XLibre. When checking an Xwayland client,
read the direct-rendering field and renderer name in the client's `glxinfo` output.

Per-board Wayland and Xwayland observations (such as Sway, Weston, labwc and Xwayland checks on
the [Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#graphics)) are recorded on
each machine's page under [Devices](../devices/index.md).

GLX observations identify
the client renderer. Testing Xwayland's own rendering, frame timing or plane assignment
requires separate evidence. The [result scopes](../architecture/index.md#result-scopes) explain
how to read those observations. See also the [Mesa build configuration](../../packaging/tools/build-mesa.sh).

Old X11 games such as SDL 1.2 titles map their fullscreen window as an override-redirect
window. Stock labwc keeps such a window below the top layer, so a panel stays drawn over the
game and the game's buffer is always composed. On Void, the opt-in `poulsback-labwc` package
hides the panel while such a window covers the output. See
[patched mpv, xfwm4 and labwc](../development/building.md#patched-mpv-xfwm4-and-labwc-opt-in).

A compositor can put an eligible buffer on a display plane or draw it into a composed frame.
See the [Wayland presentation paths](../internals/video/va-driver.md#zero-copy-playback-on-wayland)
and
[composition limits](../internals/video/va-driver.md#known-presentation-limits) for video.

## Select an output

Use the display server or compositor's output settings to enable an attached connector and
select an advertised mode. The [platform guide](../hardware/platforms.md) covers chipset-level
display capabilities, and [display hardware](../hardware/display.md) explains how the controller
reaches each connector.

Exercised outputs and model-specific boot notes (such as VGA on the
[Fujitsu LOOX U/C50N](../devices/umpc/fujitsu-loox-u-c50n.md#display) or HDMI and `efi=noruntime` on
the [Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#boot-and-setup)) live on each
machine's page in [Devices](../devices/index.md).

### Keep a smaller mode's aspect on the panel

The internal panel shows a smaller mode, such as a game's 640×480, stretched to the whole panel
by default (`Full`). To keep its aspect with black bars, set the panel output's
`scaling mode` under Xorg or XLibre:

```sh
xrandr --output LVDS-1 --set "scaling mode" "Full aspect"
```

The setting applies at once and stays until it is set again or the driver is reloaded. A mode wider
than the panel's aspect gets the bars above and below. See
[panel scaling](../internals/kernel/display.md#panel-scaling).

This lists the values the panel takes:

```sh
xrandr --prop
```

GMA 600 and GMA 3600/3650 also take `Center`, which shows the smaller mode unscaled in the middle of the panel.

### Night light

A desktop's night light makes the picture warmer through the display pipe's colour table, which X11
and Wayland compositors can both set. Under Wayland, GNOME 43 sets no table for a panel without an
EDID, so its night light changes nothing there; KDE Plasma 5.27's works on such a panel. See
[gamma](../internals/kernel/display.md#gamma).
