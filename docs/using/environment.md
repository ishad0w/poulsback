# Session environment

Some applications only use the Poulsback stack when an environment variable tells them to. The
`poulsback-vaapi` package ships these variables as named sets and the `poulsback-env` tool that
applies them to every new session, whatever the init system or desktop. Each set says in its
file what it does, why, and how to turn it off.

There are two sets, for GStreamer players and for GTK 3 programs under Wayland. mpv, the
[recommended player](playback.md), needs neither.

| Set | Variables | Default | What it does |
| --- | --- | --- | --- |
| `gstreamer-va` | `GST_VA_ALL_DRIVERS=1`, `GST_PLUGIN_FEATURE_RANK=vah264dec:MAX` | on | GStreamer's `va` plugin accepts only VA drivers it knows by name, and GStreamer 1.22 (Debian 12) ranks its decoders below the software ones; this lets GStreamer players (Totem, Parole, WebKitGTK browsers such as Epiphany) decode video on the GPU instead of the CPU. See [playback](playback.md#gstreamer-with-the-va-plugin). |
| `gtk3-gles` | `GDK_GL=gles:legacy` | off | GTK 3 under Wayland asks for desktop OpenGL 3.2, then 3.0, and the driver offers 2.1; this makes it take OpenGL ES 2.0 instead. Without it WebKitGTK browsers built with GTK 3 (Epiphany before 44) draw on the CPU; with it and GTK 3 before 3.24.39 (Debian 12) Epiphany's pages have red and blue swapped. See [GTK programs](#gtk-programs-and-opengl). |

## See and change the sets

This lists each set, whether it is on, and the file it comes from:

```sh
poulsback-env list
```

Turn a set off for yourself:

```sh
poulsback-env disable --user gstreamer-va
```

Turn it on again:

```sh
poulsback-env enable --user gstreamer-va
```

Turn it off for every user:

```sh
sudo poulsback-env disable gstreamer-va
```

Turn it on again for every user:

```sh
sudo poulsback-env enable gstreamer-va
```

A change applies to sessions started after it: log out and in again. This prints what a new session
gets:

```sh
poulsback-env export
```

For a set that is on by default, `disable` writes `/etc/poulsback/env.d/NAME`, a link to
`/dev/null`, and `enable` removes it. For one that is off by default, `enable` writes
`/etc/poulsback/env.d/NAME.env`, a link to the package's file, and `disable` removes it. `disable`
on a set that is off already writes nothing, so it does not hold against a later default.
With `--user` they work the same in `~/.config/poulsback/env.d` (or under `$XDG_CONFIG_HOME`),
which wins over the system's choice for that user. Packages never write `/etc/poulsback`, so the
choice survives upgrades, and removing it (or the directory) returns to the package's default.
A login shell reads the sets before `~/.profile`: if only that file sets `XDG_CONFIG_HOME`, link
`~/.config/poulsback` to `$XDG_CONFIG_HOME/poulsback`, or `--user` has no effect.

To add a variable of your own for every session, or to replace a set's values, put
`KEY=VALUE` lines in `/etc/poulsback/env.d/NAME.env` (or the user directory); one with a set's
name replaces that set. If `enable` made that file, it is a link to the package's: `disable` the
set first, or writing to it changes the package's file. `NAME` may hold only lowercase letters, digits and hyphens; a file with any
other name is ignored without a message. Use plain values, without quotes, `$` or backslashes.

A variable that the session already has, for example from `~/.profile` or
`~/.config/environment.d`, is never replaced, so a user can still override a value for themselves.

- For `GST_VA_ALL_DRIVERS` any value turns GStreamer's allow-list off, so disable the set (with
  `--user` for yourself) rather than setting it to `0`.
- A `GST_PLUGIN_FEATURE_RANK` of your own replaces the set's: add `vah264dec:MAX` to it.

## GTK programs and OpenGL

| Toolkit | Wayland | X11 |
| --- | --- | --- |
| GTK 3 without `GDK_GL` | no OpenGL: it asks EGL for 3.2 and 3.0 only | OpenGL 2.1, through GLX's older call |
| GTK 3 with `GDK_GL=gles:legacy` | OpenGL ES 2.0 | OpenGL 2.1, as without it |

Ordinary GTK 3 programs draw their windows on the CPU and need no OpenGL. The set matters to those
that use it, above all WebKitGTK browsers built with GTK 3. A program that asks GTK 3 for OpenGL 3
gets an error under Wayland with the set and without it, and draws without OpenGL if it can. With
`GDK_GL=gles`, without `legacy`, GTK 3 aborts such a program.

A program that asks for no version, or for 4 or later, gets the OpenGL ES 2.0 context instead of an
error. If it has only desktop OpenGL shaders, its OpenGL area stays empty: start it with
`GDK_GL= program`.

**Swapped colours with GTK 3 before 3.24.39 (Debian 12 has 3.24.38).** With the set, Epiphany shows
web pages with red and blue exchanged; its own toolbar is right. That GTK mixes up the two colours
with OpenGL ES on any GPU when a program does not draw its OpenGL picture straight into the window,
as Epiphany does for its rounded corners. MiniBrowser draws straight into the window and is right.
On such a system leave the set off, or use the variable only for programs that look right with it.
This prints the version on Debian:

```sh
dpkg-query -W libgtk-3-0
```

GTK 4 does not read `GDK_GL`. Under Wayland it tries OpenGL ES by itself: a version that accepts
ES 2.0 (4.8) gets a context, one that needs ES 3.0 (4.18) draws on the CPU.

To use the GPU in one program only, such as a browser, start it with the variable:

```sh
GDK_GL=gles:legacy epiphany
```

Look at its colours before you turn the set on for every program.

To use it in every GTK 3 program of your sessions, turn the set on:

```sh
poulsback-env enable --user gtk3-gles
```

A program that needs OpenGL 3 can draw on the CPU instead
([software OpenGL](troubleshooting.md#a-browser-is-slow-under-wayland-or-a-program-finds-no-opengl-3)).

## Where sessions read it

| Session | What applies the sets |
| --- | --- |
| systemd user services and every session the user manager starts (Debian; Gentoo with systemd) | The user environment generator `/usr/lib/systemd/user-environment-generators/20-poulsback-env`. It runs before `~/.config/environment.d`, which still wins. |
| Login shells, and display managers whose session script reads `/etc/profile` (LightDM, SDDM) | `/etc/profile.d/poulsback-env.sh` |
| X sessions through Debian's `Xsession` | `/etc/X11/Xsession.d/60poulsback-env` |
| `startx` and `xinit` on Void, Alpine and Gentoo | `/etc/X11/xinit/xinitrc.d/60-poulsback-env.sh` (executable, as `xinitrc` sources only those), read by the system `xinitrc` (a `~/.xinitrc` of your own must source `/etc/X11/xinit/xinitrc.d/*.sh` itself) |
| Wayland compositors without systemd (Void, Alpine, Gentoo with OpenRC) | Started from a text console login, they inherit the login shell's environment. A display manager or greeter must start them through a login shell, such as `sh -lc labwc` in greetd's command. |

Check a running application's environment:

```sh
tr '\0' '\n' < /proc/<pid>/environ | grep -e GST_VA -e GDK_GL
```
