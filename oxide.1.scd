oxide(1)

# NAME

oxide - a Wayland kiosk compositor

# SYNOPSIS

*oxide* [options...] [--] [_application_...]

# DESCRIPTION

Oxide is a Wayland compositor built on cage with the *Orbit* window model:
the focused window sits in the centre (the core), while all other windows are
shown as live miniatures on an ellipse around it. Changing focus rotates the
ring: the front miniature flies into the core and the previous core joins the
tail of the ring.

Layer-shell panels are supported: background and bottom layers render below
the windows, top and overlay above; exclusive zones shrink the usable area.

# WINDOW MODEL

*Super+F* or *Super+Space* toggles focus mode, where the core fills the whole
usable area. *Super+Shift+F* (or *Super+Shift+Space*) switches to a tiling
layout: the focused window is the master column on the left, the other windows
are stacked on the right. *Super+Tab*, *Super+J/K*, the arrow keys and
*Alt+Tab* cycle the ring. Clicking a miniature focuses it; clicking the core
is passed to the application. Scrolling with *Super* held rotates the ring.

*Super+Left mouse button* drags a window and *Super+Right mouse button*
resizes it from the nearest corner. A window moved or resized this way
becomes floating and stays above the layout; *Super+Shift+M* puts it back.

Key bindings are matched by physical key (evdev keycode), so they behave
identically in the *us* and *ru* layouts.

# IPC

The client speaks to the running compositor through
*$XDG_RUNTIME_DIR/oxide-$WAYLAND_DISPLAY.sock*:

```
oxide msg state
oxide msg subscribe --json
oxide msg focus --json | --id N
oxide msg layout
oxide msg action switch-layout next|prev
oxide msg action cycle|focus-mode|tile-mode|float-toggle|close-window|quit
```

The JSON envelope matches *driftwm msg* so the same shell helpers work with
both compositors.

# OPTIONS

*-a* <speed>
	Set the pointer acceleration speed, between -1.0 (slowest) and 1.0
	(fastest). The default is 0.0. Only applied to devices that support
	libinput pointer acceleration.

*-A* <profile>
	Set the pointer acceleration profile. Supported values are *adaptive*
	(default) and *flat*. Only applied to devices that support the given
	profile.

*-d*
	Don't draw client side decorations when possible.

*-D*
	Enable debug logging.

*-h*
	Show the help message.

*-m* <mode>
	Set the multi-monitor behavior. Supported modes are:
	*last* Oxide uses only the last connected monitor.
	*extend* Oxide extends the display across all connected monitors.

*-s*
	Allow VT switching

*-v*
	Show the version number and exit.

# ENVIRONMENT

_DISPLAY_
	If compiled with Xwayland support, this will be set to the name of the
	X display used for Xwayland. Otherwise, probe the X11 backend.

_WAYLAND_DISPLAY_
	Specifies the name of the Wayland display that Oxide is running on.

_OXIDE_SOCKET_
	Overrides the IPC socket path.

_OXIDE_TERMINAL_
	Terminal spawned by *Super+Return* (default: *kitty*).

_XDG_CONFIG_HOME_
	Directory containing the *oxide/autostart* file, read once after the
	compositor and its IPC socket are up. One shell command per line.

_XCURSOR_PATH_
	Directory where cursors are located.

_XCURSOR_SIZE_
	Specifies the configured cursor size.

_XCURSOR_THEME_
	Specifies the configured cursor theme.

_XKB_DEFAULT_RULES_, _XKB_DEFAULT_MODEL_, _XKB_DEFAULT_LAYOUT_,
_XKB_DEFAULT_VARIANT_, _XKB_DEFAULT_OPTIONS_
	Configures the xkb keyboard settings. See *xkeyboard-config*(7).

# SEE ALSO

*xkeyboard-config(7)*

# BUGS

Report bugs to the maintainer of this Oxide fork.

# AUTHORS

Jente Hidskes <dev@hjdskes.nl> (Cage). Oxide fork: local project.
