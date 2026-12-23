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
*Super+Alt+F* maximizes the window over the usable area without going
fullscreen: the panels stay visible. Toggling it again (or floating,
*Super+C* or dragging) returns the window to the layout.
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
oxide msg accel
oxide msg accel <speed>
oxide msg accel-profile
oxide msg accel-profile adaptive|flat
oxide msg action accel <speed>
oxide msg action accel-profile adaptive|flat
oxide msg reload-config
oxide msg getoption <key>
oxide msg setoption <key> <value>
oxide msg action reload-config
oxide msg action switch-layout next|prev
oxide msg action cycle
oxide msg action fullscreen on|off|toggle
oxide msg action maximize-window on|off|toggle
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
included for the shell's drawing overlay: *position* is the window
centre in canvas coordinates (origin at the output-layout centre, Y up,
*camera* [0,0] and *zoom* 1), matching *driftwm msg* so Rocksy can
anchor drawing strokes to windows. *accel_speed* and
*accel_profile* are the current pointer acceleration settings.

*oxide msg accel* prints the current acceleration speed and profile
(for example *-0.50 adaptive*); with a value it changes the speed of
every connected pointer immediately, without a restart. The same goes
for *accel-profile*. This is what the *accel-up*, *accel-down*,
*accel-reset* and *accel* <speed> key-binding actions use.

*oxide msg reload-config* re-reads the configuration file and applies it
live (layout, decoration, animations, input devices, monitors and key
bindings). XWayland and the cursor theme only change on a full restart
(*oxide msg action reload*). *oxide msg getoption <key>* prints a setting
and *oxide msg setoption <key> <value>* (alias *keyword*) changes it at
runtime, like *hyprctl keyword*.

With *OXIDE_BACKEND_SOCKET* set in the environment, oxide runs behind
*oxide-proxy* (contrib/oxide-proxy): clients connect to the public
socket named by *OXIDE_PUBLIC_DISPLAY* (default *wayland-1*), which the
proxy owns, and oxide listens only on the backend socket in
*$XDG_RUNTIME_DIR*. A live reload (or any compositor restart) then does
not kill applications: the proxy replays their Wayland objects onto the
new instance and they keep running, at most with a short pause and a
fresh configure. Session save/restore is disabled in this mode. Known
limits: X11 windows still restart with XWayland, and protocols without
a shipped XML description are not replayed (their clients keep working
until the first reload, then lose their objects); the Rocksy shell
respawns as usual.

The JSON envelope matches *driftwm msg* so the same shell helpers work with
both compositors.

# OPTIONS

*-a* <speed>
	Set the pointer acceleration speed, between -1.0 (slowest) and 1.0
	(fastest). The default is 0.0. Only applied to devices that support
	libinput pointer acceleration. Can be changed at runtime with
	*oxide msg accel* <speed> or the accel key-binding actions.

*-A* <profile>
	Set the pointer acceleration profile. Supported values are *adaptive*
	(default) and *flat*. Only applied to devices that support the given
	profile. Can be changed at runtime with *oxide msg accel-profile*.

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
overrides; command-line flags win over both. The format is
Hyprland-flavoured: *key = value* lines (with *#* comments) grouped in
sections, *$variables*, and *source = file* includes. The original flat
keys (*gap*, *border*, *anim_ms*, ...) keep working at the top level.
A commented example with every setting lives in
*contrib/oxide.conf.example*.

```
$mainMod = SUPER

[general]
workspaces = 9
gaps_in = 10
gaps_out = 10
border_size = 2
layout = master
master_ratio = 0.6
master_side = left
smart_gaps = false
new_window_position = bottom

[decoration]
active_border_color = #88C0D0
inactive_border_color = #4C566A
border_enabled = true

[animations]
enabled = true
workspace_ms = 170
workspace_easing = ease_out

[input]
kb_layout = us,ru
kb_options = grp:caps_toggle,caps:shift
kb_repeat_rate = 25
kb_repeat_delay = 600
numlock_by_default = false
accel_speed = -0.5
accel_profile = adaptive
natural_scroll = true
left_handed = false
tap_to_click = true
dwt = true
click_method = button_areas
scroll_method = two_finger
follow_mouse = 0

[misc]
terminal = kitty
terminal_alt = alacritty
xwayland = true
allow_vt_switch = false
server_decoration = true
output_mode = extend
log_level = info
cursor_theme = Bibata-Original-Ice
cursor_size = 24
float_apps = thunar,pcmanfm

monitor = *, preferred, auto, 1
env = EDITOR, nvim
exec_once = foot --server
windowrule = float, class:^(thunar|pcmanfm)$

[keys]
super+p = spawn wofi --show drun
super+alt+1 = move-workspace 1
super+bracketleft = workspace-prev
bind = $mainMod, Q, killactive
```

*[general]* holds the workspace count, *gaps_in*/*gaps_out* (space
between windows / between the screen edge and the border), *border_size*,
*layout* (only *master*), *master_ratio*, *master_side* (*left*/*right*),
*smart_gaps*, *new_window_position* (*bottom*/*top*/*master*),
*master_min_width*, *float_ratio*/*float_max_ratio*,
*float_min_width*/*float_min_height* and *divider_hit_width*.
*[decoration]* holds the border colours (*#RRGGBB[AA]* or Hyprland's
*0xAARRGGBB*) and *border_enabled*. *[animations]* holds the workspace
slide *enabled*, *workspace_ms* and *workspace_easing*
(*linear*/*ease_out*/*ease_out_quad*/*ease_in_out*).

*[input]* holds the keyboard rules (*kb_layout*, *kb_variant*,
*kb_options*, *kb_model*, *kb_rules* — empty fields fall back to the
XKB_DEFAULT_ environment), *kb_repeat_rate*/*kb_repeat_delay*,
*numlock_by_default*, the pointer knobs *accel_speed*/*accel_profile*,
*natural_scroll*, *left_handed*, *tap_to_click*, *tap_drag*,
*tap_drag_lock*, *dwt*, *middle_emulation*, *click_method*,
*scroll_method*, *scroll_button*, *tap_button_map*,
*clickfinger_button_map*, and *follow_mouse* (0 = click-to-focus,
1/2 = focus follows the cursor). *[misc]* holds the commands
(*terminal*, *terminal_alt*, *lock*, *volume_up/down/mute*, *shell*),
*xwayland*, *allow_vt_switch*, *server_decoration*, *output_mode*
(*extend*/*last*), *log_level*, *restore_session*, the cursor settings,
*float_apps*, *float_transient*, *divider_drag*, *super_tap_launcher*
and *wheel_workspace*.

Standalone lines: *monitor = name-or-*, resolution[@refresh]|preferred,
pos|auto, scale[, vrr, 1][, transform, N] configures an output
(*disabled* turns it off); *env = NAME, value* exports a variable for
child processes; *exec_once = command* runs once at startup;
*windowrule = effect, class:REGEX, ...* floats/tiles/fullscreens or
moves windows to a workspace (effects *float*, *tile*, *fullscreen*,
*workspace N*; criteria *class:*, *title:*, *workspace:*, *floating:*,
*fullscreen:*); *source = file* includes another config file.

A chord is a combination of *super*, *alt*, *ctrl* and *shift* plus a key
name (*a*..*z*, *0*..*9*, *Return*, *space*, *Left*, *F1*..*F12*,
*minus*, *bracketleft*, ...), or a raw evdev code such as *key:25*.
Bindings match physical keycodes, so they work in every layout. The last
binding for a chord wins; *none* removes it. Hyprland-style
*bind = MODS, KEY, dispatcher, args* lines are accepted in *[keys]* too
(*exec*, *killactive*, *workspace*, *movetoworkspace*, *togglefloating*,
*fullscreen*, *cyclenext/prev*, *swapnext/prev*, *movefocus*, *exit*,
*forcerendererreload*).

Supported actions: *spawn* <command>, *signal* <name>, *terminal*,
*terminal-alt*, *lock*, *close*, *quit*, *workspace* <N>,
*move-workspace* <N>, *workspace-prev*, *workspace-next*,
*move-workspace-prev*, *move-workspace-next*, *float*, *fullscreen*,
*zoom*, *tile*, *cycle-prev*, *cycle-next*, *swap-prev*, *swap-next*,
*reload*, *reload-config*, *resize-master* <percent>, *wallpaper*, *launcher*, *clipboard*,
*ai*, *dash*, *screenshot*, *record*, *draw-clear*, *draw-color*,
*accel* <speed>, *accel-up*, *accel-down* and *accel-reset*.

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

_OXIDE_ACCEL_, _OXIDE_ACCEL_PROFILE_
	Initial pointer acceleration speed (-1.0..1.0) and profile
	(*adaptive* or *flat*). *-a* and *-A* on the command line still win.
	See *oxide msg accel* for changing them at runtime.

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
