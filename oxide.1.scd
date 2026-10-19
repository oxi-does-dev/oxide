oxide(1)

# NAME

oxide - a Wayland kiosk compositor

# SYNOPSIS

*oxide* [options...] [--] [_application_...]

# DESCRIPTION

Oxide is a Wayland compositor built on cage with the *Sitoa* window model
("to bind" in Finnish): windows live on a horizontal strip, one frame per
window, like frames on a cassette tape. A frame is the size of the usable
area, so windows never overlap; switching focus slides the strip to the
frame. A new window opens as its own new frame at the end of the strip and
the strip slides to it. Windows can be bound to key combos that are assigned
on the fly.

Layer-shell panels are supported: background and bottom layers render below
the windows, top and overlay above; exclusive zones shrink the usable area.
A focused fullscreen window is raised above the top layer.

# WINDOW MODEL

Every managed window owns a frame the size of the usable area; frames follow
each other horizontally and never overlap, and focus changes slide the strip
to the focused frame. *Super+F* toggles true fullscreen (covering layer-shell
panels), *Super+C* puts the window back into its frame, and
*Super+Alt+Space* toggles floating, where *Super+Left mouse button* drags the
window and *Super+Right mouse button* resizes it from the nearest corner;
floating is the only state in which windows may overlap. A window in its
frame cannot be moved or resized — it stays pinned to the frame.

Each window is automatically bound to *Super+1*..*Super+9* by its frame
number; closing a frame renumbers the remaining automatic bindings, while
bindings assigned by hand stay. *Super+Alt+Z* arms the assignment mode: the
next combo with *Super* (for example *Super+3*) binds the focused window, and
pressing that combo later slides to it. Pressing the focused window's own
combo unbinds it; *Escape*, the arm chord again, a mouse click or a 2.5 s
timeout cancels the mode. Assigned combos shadow the built-in bindings.

*Super+W* opens the grid of all frames as live thumbnails: a click or *Enter*
switches to the selected window, the arrow keys and *H/J/K/L* move the
selection, *Escape* closes the grid.

*Super+Tab*, *Super+J/K*, the arrow keys and *Alt+Tab* cycle the windows;
scrolling with *Super* held does the same (in the grid it moves the
selection). A bare *Super* tap opens the launcher.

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
oxide msg action cycle|overview|fullscreen|maximize|float-toggle|close-window|quit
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
