# Session environment

Some applications only use the Poulsback stack when an environment variable tells them to. The
`poulsback-vaapi` package ships these variables as named sets and the `poulsback-env` tool that
applies them to every new session, whatever the init system or desktop. Each set says in its
file what it does, why, and how to turn it off.

Today there is one set, for GStreamer players. mpv, the
[recommended player](playback.md), does not need it.

| Set | Variables | Default | What it does |
| --- | --- | --- | --- |
| `gstreamer-va` | `GST_VA_ALL_DRIVERS=1`, `GST_PLUGIN_FEATURE_RANK=vah264dec:MAX` | on | GStreamer's `va` plugin accepts only VA drivers it knows by name, and GStreamer 1.22 (Debian 12) ranks its decoders below the software ones; this lets GStreamer players (Totem, Parole, WebKitGTK browsers such as Epiphany) decode video on the GPU instead of the CPU. See [playback](playback.md#gstreamer-with-the-va-plugin). |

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

`disable` writes `/etc/poulsback/env.d/NAME`, a link to `/dev/null`; `enable` removes it.
With `--user` they work the same in `~/.config/poulsback/env.d` (or under `$XDG_CONFIG_HOME`),
which wins over the system's choice for that user. Packages never write `/etc/poulsback`, so the
choice survives upgrades, and removing it (or the directory) returns to the package's default.

To add a variable of your own for every session, or to replace a set's values, put
`KEY=VALUE` lines in `/etc/poulsback/env.d/NAME.env` (or the user directory); one with a set's
name replaces that set. `NAME` may hold only lowercase letters, digits and hyphens; a file with any
other name is ignored without a message. Use plain values, without quotes, `$` or backslashes.

A variable that the session already has, for example from `~/.profile` or
`~/.config/environment.d`, is never replaced, so a user can still override a value for themselves.

- For `GST_VA_ALL_DRIVERS` any value turns GStreamer's allow-list off, so disable the set (with
  `--user` for yourself) rather than setting it to `0`.
- A `GST_PLUGIN_FEATURE_RANK` of your own replaces the set's: add `vah264dec:MAX` to it.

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
tr '\0' '\n' < /proc/<pid>/environ | grep GST_VA
```
