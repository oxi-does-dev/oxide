# Oxide

Oxide — Wayland-композитор на базе [Cage](https://github.com/cage-kiosk/cage)
(wlroots 0.20) с простой моделью **master-stack**: одно главное окно слева,
остальные — колонкой справа. Форк сохраняет простоту cage, но держит все
приложения открытыми и раскладывает их как обычный тайловый WM:

- девять рабочих пространств, по одному на `Super+1`..`Super+9`;
  `Super+Alt+1`..`9` переносит текущее окно на другое пространство;
- в каждом пространстве первое окно — мастер (слева, 60% ширины), новые
  окна добавляются в стек справа; `Super+W` или `Super+M` делает текущее
  окно мастером, `Super+Shift+J/K` меняет окна местами в стеке;
- `Super+Ctrl+H/L` или перетаскивание границы мышью меняет ширину мастера;
- `Super+F` — настоящий fullscreen (закрывает и панель), `Super+Alt+F` —
  maximize без fullscreen (панель остаётся видимой, окно занимает всю
  рабочую область; повторное нажатие возвращает в раскладку), `Super+C` —
  вернуть floating/fullscreen-окно в раскладку;
- `Super+Alt+Space` — floating: единственный режим, где окна могут
  перекрываться; двигать (`Super+ЛКМ`) и масштабировать (`Super+ПКМ`);
- фокус переключается кликом или `Super+J/K`/стрелками; окна на других
  пространствах скрыты, но остаются живыми;
- `Super+Alt+R` перезапускает композитор с сохранением сессии.

Панели и прочие клиенты `wlr-layer-shell` поддерживаются: `background` и
`bottom` рисуются под окнами, `top` и `overlay` — над; exclusive-зоны
уменьшают рабочую область (панель Rocksy на 36 px даёт usable `1280×684`).

## Сборка

Зависимости: `wayland`, `wlroots0.20`, `xkbcommon`, `libinput`, `meson`,
`ninja`, `scdoc` (опционально).

```sh
meson setup build
ninja -C build
```

В Arch-пакете wlroots 0.20 нет сгенерированных заголовков протокола
layer-shell, поэтому `wlr-layer-shell-unstable-v1-protocol.h` лежит в корне
репозитория и обязателен для сборки. Не удалять.

## Запуск

```sh
# из TTY (KMS/DRM), с раскладкой us,ru и замедлением мыши -0.5:
~/bin/oxide

# или напрямую:
XKB_DEFAULT_LAYOUT=us,ru \
XKB_DEFAULT_OPTIONS=grp:caps_toggle,caps:shift \
./build/oxide -s -a -0.5
```

`oxide` — обёртка, аналог `ksy`: `-s` разрешает переключение VT, `-a -0.5`
замедляет указатель, `-A flat` включает линейный профиль.
`OXIDE_ACCEL`, `OXIDE_PROFILE`, `OXIDE_BIN` переопределяют параметры.
Старое имя `oksy` оставлено симлинком.

Раскладка настраивается в `~/.config/oxide/config` (см. ниже) или
переменными окружения: `OXIDE_MASTER_RATIO` (доля мастера, 0.15..0.85, по
умолчанию 0.6), `OXIDE_GAP` (зазор, 10), `OXIDE_BORDER` (рамка, 2),
`OXIDE_COLOR_FOCUS` и `OXIDE_COLOR_NORMAL` (цвета рамки, по умолчанию Nord
`#88C0D0` и `#4C566A`).

После старта композитор читает `~/.config/oxide/autostart` (по одной
команде `sh -c` на строку) и запускает команды отдельными сессиями.

Rocksy Shell интегрирован в сам композитор: `oxide` сам спавнит шелл
(через обёртку `$HOME/bin/rocksy` с её локом от двойного запуска),
следит за ним и перезапускает при падении (exponential backoff), а на
выходе прибивает вместе с его хелперами. Отключить — `OXIDE_SHELL=off`,
задать свою команду — `OXIDE_SHELL='<команда>'`. Если в autostart есть
строка `rocksy` или `quickshell`, встроенный спавн уступает управление
шеллу из autostart. Пример autostart:

```sh
systemctl --user import-environment WAYLAND_DISPLAY
systemctl --user start driftshell-clipd
command -v tgp >/dev/null && (pgrep -x tgp >/dev/null || setsid -f tgp)
```

`$HOME/bin/rocksy reload` остаётся рабочим и как ручной перезапуск шелла.

## Конфигурация

Все настройки читаются из `$XDG_CONFIG_HOME/oxide/config` (обычно
`~/.config/oxide/config`), затем перекрываются переменными `OXIDE_*`;
флаги командной строки (`-a/-A/-m/-d/-D/-s/-x`) выигрывают у файла и
сохраняются при reload-config. Формат — в духе Hyprland: секции,
`$переменные`, `source = файл`, комментарии с `#` (в т.ч. хвостовые у
значений). Старые плоские ключи (`gap`, `border`, `anim_ms`, ...) продолжают
работать на верхнем уровне. Полный закомментированный пример со всеми
ключами — `contrib/oxide.conf.example`.

```ini
$mainMod = SUPER

[general]
workspaces = 9            # 1..32
gaps_in = 10              # между окнами
gaps_out = 10             # от края экрана до рамки
border_size = 2
master_ratio = 0.6        # ширина мастер-колонки
master_side = left        # left | right
smart_gaps = false        # true — без зазоров при одном окне
new_window_position = bottom  # bottom | top | master

[decoration]
active_border_color = #88C0D0
inactive_border_color = #4C566A   # #RRGGBB[AA] или 0xAARRGGBB
border_enabled = true

[animations]
enabled = true
workspace_ms = 170        # слайд пространств, 0 — выключить
workspace_easing = ease_out  # linear | ease_out | ease_out_quad | ease_in_out

[input]
kb_layout = us,ru         # пусто — env XKB_DEFAULT_* (ставит launcher)
kb_options = grp:caps_toggle,caps:shift
kb_repeat_rate = 25
kb_repeat_delay = 600
numlock_by_default = false
accel_speed = -0.5        # -1..1, можно менять на лету
accel_profile = adaptive  # adaptive | flat | default
natural_scroll = true
left_handed = false
tap_to_click = true
dwt = true                # disable while typing
click_method = button_areas
scroll_method = two_finger
follow_mouse = 0          # 0 — фокус по клику, 1/2 — за курсором

[misc]
terminal = kitty
terminal_alt = alacritty
lock = swaylock -f -c 0a0f0f --grace-sec 2 -K
volume_up = wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%+
volume_down = wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%-
volume_mute = wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle
# shell = off             # пусто — rocksy, off — без шелла
xwayland = true
allow_vt_switch = false
server_decoration = true
output_mode = extend      # extend | last
log_level = info
cursor_theme = Bibata-Original-Ice
cursor_size = 24
float_apps = thunar,pcmanfm,dolphin

monitor = *, preferred, auto, 1
env = EDITOR, nvim
# exec_once = foot --server
windowrule = float, class:^(thunar|pcmanfm)$

[keys]
super+p = spawn wofi --show drun
super+alt+1 = move-workspace 1
super+bracketleft = workspace-prev
bind = $mainMod, Q, killactive
```

Строки вне секций: `monitor = имя|*, разрешение[@Гц]|preferred, позиция|auto,
масштаб[, vrr, 1][, transform, N]` настраивает монитор (`disabled` —
выключить); `env = ИМЯ, значение` экспортирует переменную детям;
`exec_once = команда` запускается один раз при старте; `windowrule =
эффект, class:REGEX, ...` (эффекты `float`/`tile`/`fullscreen`/
`workspace N`, критерии `class:`/`title:`/`workspace:`/`floating:`)
управляет новыми окнами; `source = файл` подключает другой конфиг.

Секция `[keys]` полностью перекрывает встроенную таблицу: тот же аккорд
заменяет действие, `none` — отвязывает клавишу. Аккорд состоит из
модификаторов (`super`, `alt`, `ctrl`, `shift`) и имени клавиши (`a`..`z`,
`0`..`9`, `Return`, `space`, `Left`, `F1`..`F12`, `minus`, `bracketleft`
и т.п.); можно задать evdev-код как `key:25` или `0x19`.

Действия: `spawn <команда>`, `signal <имя>`, `terminal`, `terminal-alt`,
`lock`, `close`, `quit`, `workspace N`, `move-workspace N`,
`workspace-prev|next`, `move-workspace-prev|next`, `float`, `fullscreen`,
`zoom`, `tile`, `cycle-prev|next`, `swap-prev|next`, `reload`,
`reload-config`, `resize-master -N|+N` (проценты), `wallpaper`, `launcher`,
`clipboard`, `emoji`, `ai`, `dash`, `screenshot`, `record`, `draw-clear`, `draw-color`,
`accel <скорость>`, `accel-up`, `accel-down`, `accel-reset`.
В `[keys]` также принимаются строки в стиле Hyprland:
`bind = SUPER SHIFT, T, exec, kitty` (диспетчеры `exec`, `killactive`,
`workspace`, `movetoworkspace`, `togglefloating`, `fullscreen`,
`cyclenext/prev`, `movefocus`, `exit`, `forcerendererreload`).

Всё применяется на лету без перезапуска сессии: `oxide msg reload-config`
перечитывает файл, `oxide msg getoption gaps_in` печатает значение,
`oxide msg keyword gaps_in 20` меняет его сразу (как `hyprctl keyword`).

Скорость мыши меняется на лету без перезапуска: `oxide msg accel` покажет
текущие значения, `oxide msg accel -0.25` и
`oxide msg accel-profile flat` применят их ко всем подключённым мышам
сразу (то же самое делает `wm-msg action accel -0.25`).

Переменные окружения: `OXIDE_WORKSPACES`, `OXIDE_GAP`, `OXIDE_GAPS_IN`,
`OXIDE_GAPS_OUT`, `OXIDE_BORDER`, `OXIDE_BORDER_SIZE`, `OXIDE_MASTER_RATIO`,
`OXIDE_MASTER_SIDE`, `OXIDE_SMART_GAPS`, `OXIDE_ANIM_MS`,
`OXIDE_ANIMATIONS_ENABLED`, `OXIDE_WORKSPACE_EASING`, `OXIDE_ACCEL`,
`OXIDE_ACCEL_PROFILE`, `OXIDE_FOLLOW_MOUSE`, `OXIDE_XWAYLAND`,
`OXIDE_ALLOW_VT_SWITCH`, `OXIDE_SERVER_DECORATION`, `OXIDE_OUTPUT_MODE`,
`OXIDE_LOG_LEVEL`, `OXIDE_RESTORE_SESSION`, `OXIDE_CURSOR_THEME`,
`OXIDE_CURSOR_SIZE`, `OXIDE_CURSOR_NAME`, `OXIDE_FLOAT_APPS`,
`OXIDE_FLOAT_TRANSIENT`, `OXIDE_KB_LAYOUT`, `OXIDE_KB_OPTIONS`,
`OXIDE_KB_REPEAT_RATE`, `OXIDE_KB_REPEAT_DELAY`, `OXIDE_NUMLOCK_BY_DEFAULT`,
`OXIDE_NATURAL_SCROLL`, `OXIDE_LEFT_HANDED`, `OXIDE_TAP_TO_CLICK`,
`OXIDE_DWT`, `OXIDE_CLICK_METHOD`, `OXIDE_SCROLL_METHOD`,
`OXIDE_TERMINAL`, `OXIDE_TERMINAL_ALT`, `OXIDE_LOCK`, `OXIDE_VOLUME_UP`,
`OXIDE_VOLUME_DOWN`, `OXIDE_VOLUME_MUTE`, `OXIDE_SHELL`,
`OXIDE_COLOR_FOCUS`, `OXIDE_COLOR_NORMAL`. `OXIDE_CONFIG` указывает
альтернативный файл конфигурации (удобно для тестов и вложенного запуска).

## Горячие клавиши

| Клавиши | Действие |
|---|---|
| `Super+Return` | терминал (`OXIDE_TERMINAL`, иначе kitty) |
| `Super+T` / `Super+Shift+T` | kitty / alacritty |
| `Super+Q` / `Super+Shift+Q` | закрыть окно / выйти из oxide |
| `Super+D` | лаунчер Rocksy |
| `Super+S` | дашборд Rocksy (часы, железо, таймер, окна) |
| `Super+V` / `Super+A` | буфер обмена / AI-панель |
| `Super+F` | fullscreen (поверх панели), повторно — обратно |
| `Super+Alt+F` | maximize без fullscreen (панель видна), повторно — обратно |
| `Super+C` | вернуть окно в раскладку (из floating/fullscreen) |
| `Super+Alt+Space` | floating-режим окна |
| `Super+M`, `Super+W` | сделать текущее окно мастером |
| `Super+Shift+J/K` | поменять окно местами со следующим/предыдущим в стеке |
| `Super+Ctrl+H/L` | уже / шире мастер-колонка |
| `Super+Alt+Minus/Equal` | медленнее / быстрее мышь (ускорение ±0.1) |
| перетащить границу ЛКМ | то же самое мышью |
| `Super+1`..`Super+9` | перейти на рабочее пространство (до `workspaces`) |
| `Super+wheel up/down` | предыдущее / следующее рабочее пространство |
| `Super+Alt+wheel up/down` | перенести окно на предыдущее / следующее пространство |
| `Super+Alt+1`..`Super+Alt+9` | перенести окно на пространство |
| `Super+Alt+Left/Right` | перенести окно на соседнее пространство |
| `Super+J/K`, `Super+Left/Right/Up/Down` | следующее / предыдущее окно |
| `Super+Shift+W` | сменить обои (сохраняется в `~/.cache/roksi/wallpaper`) |
| `Super+Shift+S` | скриншот области |
| `Super+Shift+C` / `Super+Ctrl+G` | пипетка / сменить цвет рисования |
| `Super+Shift+R` | запись экрана |
| `Super+Shift+G` | очистить рисование |
| `Super+L` | lock (интегрированный шелл, иначе swaylock) |
| `Super+Alt+R` | сохранить сессию и перезапустить oxide |
| `Super+Ctrl+Alt+R` | перечитать конфиг на лету (как `oxide msg reload-config`) |
| медиа-клавиши | громкость, mute |

Встроенные бинды — лишь значения по умолчанию; секция `[keys]` в
`~/.config/oxide/config` заменяет любой аккорд или действие (см.
«Конфигурация»).

Клик фокусирует окно и передаётся приложению; наведение курсора фокус не
меняет (если не включён `follow_mouse = 1` в `[input]`). Колесо мыши с зажатым `Super` листает пространства (вбок — окна
в стеке), а с `Super+Alt` — переносит окно на соседнее пространство.
`Super+ЛКМ` двигает и `Super+ПКМ` масштабирует только **floating**-окно;
окно в раскладке неподвижно (сначала `Super+Alt+Space`, потом тащить).
`Caps` переключает XKB-группу (`us`/`ru`); бинды матчатся по физическим
клавишам, поэтому одинаково работают в обеих раскладках. Голый тап
`Super` открывает лаунчер.

## Сессия и suspended-окна

При нормальном выходе композитор сохраняет список окон вместе с их
рабочим пространством, заголовком и геометрией в
`$XDG_STATE_HOME/oxide/session.tsv` (по умолчанию
`~/.local/state/oxide/session.tsv`). На следующем старте эти окна не
запускаются все сразу: вместо них на своих местах висят карточки-
«заглушки» с именем приложения и заголовком. Клик по карточке или `Enter`
на ней (когда ни одно окно не в фокусе) запускает приложение; новое окно
занимает сохранённое место. `Super+Alt+R` перезапускает композитор с
живой сессией — приложения поднимаются сразу, без карточек.

Плавность переключения рабочих пространств настраивается
`OXIDE_ANIM_MS` (длительность слайда в миллисекундах, по умолчанию 170;
`0` отключает анимацию).

## IPC

Сокет: `$XDG_RUNTIME_DIR/oxide-<WAYLAND_DISPLAY>.sock` (переопределяется
`OXIDE_SOCKET`). Клиент — тот же бинарь:

```sh
oxide msg state                      # {"State":{layout_short,mode,workspace,workspace_count,windows[...]}}
oxide msg subscribe --json           # снапшот сразу + событие на каждое изменение
oxide msg focus --json               # сфокусированное окно
oxide msg focus --id 3               # сфокусировать окно по id
oxide msg layout                     # короткий код раскладки: us, ru
oxide msg action switch-layout next  # переключить XKB-группу
oxide msg action cycle               # следующее окно
oxide msg action fullscreen on|off|toggle
oxide msg action maximize-window on|off|toggle
oxide msg action master              # сделать окно мастером
oxide msg action swap next|prev      # поменять местами в стеке
oxide msg action float-toggle        # отцепить/вернуть окно
oxide msg action tile                # вернуть окно в раскладку
oxide msg action workspace N         # перейти на пространство (1..workspaces)
oxide msg action move-workspace N    # перенести окно на пространство (1..workspaces)
oxide msg action wallpaper           # сменить обои (сигнал шеллу)
oxide msg action close-window
oxide msg action reload              # сохранить сессию и перезапустить
oxide msg action quit
```

Запуск за `oxide-proxy` (contrib/oxide-proxy): прокси держит публичный
сокет (`wayland-1`), oxide слушает только backend-сокет из
`OXIDE_BACKEND_SOCKET`, клиенты при reload/перезапуске oxide не
перезапускаются — прокси replay-ит их объекты на новый инстанс.
Подробности и ограничения — в man page (раздел про reload).

Формат совместим с `driftwm msg`, чтобы одни и те же хелперы Rocksy
работали в обеих сессиях. `~/.local/bin/wm-msg` выбирает oxide, если найден
его сокет, иначе driftwm. `driftshell-state` и переключение раскладки в
`roksi/shell.qml` уже используют `wm-msg`.

В `state` у окон есть `id`, `app_id`, `title`, `is_focused`, `floating`,
`fullscreen`, `slot` (всегда `null`), `frame` (номер рабочего пространства,
с 1), `frame_size` (сколько окон на пространстве), `position` и `size`;
`workspace` — активное пространство (с 1), `workspace_count` — всего
пространств (из `workspaces`, по умолчанию 9); `mode` — `tile`, `overview` и `assigning` оставлены для
совместимости и всегда `false`; `layout_short` — строго `us`/`ru` для панели.

## Особенности и ограничения

- Multi-output: раскладка считается для общего output-layout;
  панельные exclusive-зоны уменьшают usable area.
- Fullscreen-клиенты занимают весь output и перекрывают панель; панель
  остаётся видимой, если fullscreen-окно не в фокусе.
- Клиентские CSD (foot с `csd.preferred=client`) рисуются как есть и могут
  оставлять поля/выступать за геометрию; для терминалов лучше
  `csd.preferred=none`.
- XWayland поддерживается так же, как в cage (`-x` отключает).

## Файлы

- `tile.c` — master-stack раскладка, рабочие пространства, floating;
- `settings.c` — конфиг `~/.config/oxide/config` и `OXIDE_*`;
- `keybind.c` — таблица горячих клавиш и секция `[keys]`;
- `suspend.c` — карточки сохранённой сессии;
- `layer.c` — layer-shell, usable area, фокус панелей;
- `ipc.c` — `oxide msg`, подписка и снапшоты;
- `seat.c` — бинды, XKB-раскладка, указатель;
- `view.c`, `xdg_shell.c`, `xwayland.c` — окна и метаданные.

Лицензия — см. [LICENSE](LICENSE). Проект вырос из Cage © Jente Hidskes.

## Экосистема Oxi

Стиль — **Nord + No-round**: палитра Nord, радиусы 0. Карта экосистемы и
общие соглашения — в репозитории [oxi](https://github.com/oxi-does-dev/oxi).
Соседние проекты: [Rocksy Shell](https://github.com/oxi-does-dev/rocksy-shell),
[OpenSchool](https://github.com/oxi-does-dev/openschool),
[xiboard](https://github.com/oxi-does-dev/xiboard).
