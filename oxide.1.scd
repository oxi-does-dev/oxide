oxide(1)

# NAME

oxide - a Wayland kiosk compositor

# SYNOPSIS

*oxide* [options...] [--] [_application_...]

# DESCRIPTION

Oxide is a Wayland compositor built on cage with a simple master-stack
window model. Each of the nine workspaces keeps one master window on the
left and a single stack column on the right; new windows join the bottom of
the stack. *Super+1*..*Super+9* switch workspaces, *Super+Alt+1*..*9*
move the focused window to one. Focus switches on click or with the
keyboard; windows on other workspaces stay alive but hidden. Workspace
switches are animated with a short slide; *OXIDE_ANIM_MS* controls the
duration (default 170 ms, 0 disables it).

On a clean exit the window list, including titles and geometry, is saved to
*$XDG_STATE_HOME/oxide/session.tsv* (usually
*~/.local/state/oxide/session.tsv*). The next start shows compositor-drawn
stand-ins for those windows on their workspaces instead of launching them
all. Click a stand-in or press *Enter* while no window has focus to relaunch
the application; the new window takes over the saved slot. A live reload
with *Super+Alt+R* saves the window model and execs a fresh instance,
relaunching the applications immediately.

Layer-shell panels are supported: background and bottom layers render below
the windows, top and overlay above; exclusive zones shrink the usable area.
A focused fullscreen window is raised above the top layer.

# WINDOW MODEL

Every workspace is a plain master-stack layout: the first tiled window is
the master and takes the left column (*60%* of the usable width by default),
every other window is stacked in a single column on the right. New windows
join the bottom of the stack. *Super+W* or *Super+M* makes the focused
window the master, *Super+Shift+J/K* swaps it with the next or previous
window in the stack, and *Super+Ctrl+H/L* narrows or widens the master
column. The divider can also be dragged with the left mouse button.
*OXIDE_MASTER_RATIO* overrides the default ratio.

*Super+F* toggles true fullscreen (covering layer-shell panels).
*Super+Alt+Space* toggles floating, the only state in which windows may
overlap: *Super+Left mouse button* drags the window and *Super+Right mouse
button* resizes it from the nearest corner. *Super+C* puts a floating or
fullscreen window back into the layout. A tiled window is pinned to its
slot and is moved with the keyboard bindings instead.

A bare *Super* tap opens the launcher. *Super+J/K* and the arrow keys cycle
the windows of the current workspace. *Super+wheel up/down* switches to the
previous/next workspace; a horizontal two-finger swipe with *Super* held
keeps cycling windows. Key bindings are matched by physical key (evdev
keycode), so they behave identically in the *us* and *ru* layouts.

# IPC

The client speaks to the running compositor through
*$XDG_RUNTIME_DIR/oxide-$WAYLAND_DISPLAY.sock*:

```
oxide msg state
oxide msg subscribe --json
oxide msg focus --json | --id N
oxide msg layout
oxide msg action switch-layout next|prev
oxide msg action cycle
oxide msg action fullscreen on|off|toggle
oxide msg action master
oxide msg action swap next|prev
oxide msg action float-toggle
oxide msg action tile
oxide msg action workspace N
oxide msg action move-workspace N
oxide msg action close-window
oxide msg action reload
oxide msg action quit
```

In *state*, *workspace* is the active workspace (1-based) and
*workspace_count* is the total number of workspaces (the *workspaces*
setting, 9 by default). Each window reports its workspace as *frame*
(1-based) and the number of windows on that workspace as *frame_size*;
*slot* is always *null* and *mode* is *tile*. *position* and *size* are
included for the shell's drawing overlay.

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

*-x*
	Disable XWayland.

# CONFIGURATION

Oxide reads *$XDG_CONFIG_HOME/oxide/config* (default
*~/.config/oxide/config*), then applies the *OXIDE_* environment
overrides.
The file uses *key = value* lines and *#* comments; *[keys]* starts the
key-binding section:

```
workspaces = 9
gap = 10
border = 2
master_ratio = 0.6
anim_ms = 170
terminal = kitty
terminal_alt = alacritty

[keys]
super+p = spawn wofi --show drun
super+alt+1 = move-workspace 1
super+bracketleft = workspace-prev
```

A chord is a combination of *super*, *alt*, *ctrl* and *shift* plus a key
name (*a*..*z*, *0*..*9*, *Return*, *space*, *Left*, *F1*..*F12*,
*minus*, *bracketleft*, ...), or a raw evdev code such as *key:25*.
Bindings match physical keycodes, so they work in every layout. The last
binding for a chord wins; *none* removes it.

Supported actions: *spawn* <command>, *signal* <name>, *terminal*,
*terminal-alt*, *lock*, *close*, *quit*, *workspace* <N>,
*move-workspace* <N>, *workspace-prev*, *workspace-next*,
*move-workspace-prev*, *move-workspace-next*, *float*, *fullscreen*,
*zoom*, *tile*, *cycle-prev*, *cycle-next*, *swap-prev*, *swap-next*,
*reload*, *resize-master* <percent>, *wallpaper*, *launcher*, *clipboard*,
*ai*, *dash*, *screenshot*, *record*, *draw-clear* and *draw-color*.

Holding *Super* and turning the vertical wheel switches workspaces; with
*Alt* held too the focused window is sent to that workspace instead, just
like *Super+Alt+1*..*Super+Alt+9*.

# ENVIRONMENT

_DISPLAY_
	If compiled with Xwayland support, this will be set to the name of the
	X display used for Xwayland. Otherwise, probe the X11 backend.

_WAYLAND_DISPLAY_
	Specifies the name of the Wayland display that Oxide is running on.

_OXIDE_SOCKET_
	Overrides the IPC socket path.

_OXIDE_CONFIG_
	Read an alternative configuration file instead of
	*$XDG_CONFIG_HOME/oxide/config*.

_OXIDE_WORKSPACES_
	Number of workspaces, 1..32 (default: 9). The *Super+1*..*Super+9*
	digits bind the first nine.

_OXIDE_XWAYLAND_
	Set to *0*, *false* or *off* to disable XWayland.

_OXIDE_TERMINAL_
	Terminal spawned by *Super+Return* (default: *kitty*).

_OXIDE_TERMINAL_ALT_
	Terminal spawned by *Super+Shift+T* (default: *alacritty*).

_OXIDE_LOCK_
	Fallback lock command when the integrated shell is not running
	(default: *swaylock -f -c 0a0f0f --grace-sec 2 -K*).

_OXIDE_VOLUME_UP_, _OXIDE_VOLUME_DOWN_, _OXIDE_VOLUME_MUTE_
	Commands run by the media keys (default: *wpctl*).

_OXIDE_MASTER_RATIO_
	Master column width as a fraction of the usable area, between 0.15 and
	0.85 (default: 0.6).

_OXIDE_GAP_
	Gap between and around tiled windows in pixels (default: 10).

_OXIDE_BORDER_
	Border width in pixels (default: 2). Borders are drawn by the
	compositor, use sharp corners.

_OXIDE_COLOR_FOCUS_, _OXIDE_COLOR_NORMAL_
	Border colours as *RRGGBB* hex strings (default: *#88C0D0* and
	*#4C566A*, the Nord palette).

_OXIDE_ANIM_MS_
	Duration of the workspace slide animation in milliseconds
	(default: 170). 0 disables the animation.

_OXIDE_SHELL_
	Command for the integrated shell (default: the *rocksy* wrapper, which
	spawns quickshell with the Rocksy Shell config). A command string is run
	with *sh -c*; *off*, *none* or *0* disables the integrated shell. The
	shell is respawned with a backoff when it crashes and killed on
	shutdown. A *rocksy* or *quickshell* line in the autostart file takes
	precedence and disables the integrated spawn.

_XDG_CONFIG_HOME_
	Directory containing the *oxide/config* and *oxide/autostart* files.
	The autostart file is read once after the compositor and its IPC
	socket are up; one shell command per line.

_XDG_STATE_HOME_
	Directory for the durable *oxide/session.tsv* session file (default:
	*~/.local/state*).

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
