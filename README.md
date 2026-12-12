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
- `Super+F` — настоящий fullscreen (закрывает и панель), `Super+C` —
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
`~/.config/oxide/config`), затем перекрываются переменными `OXIDE_*`.
Формат — `ключ = значение`, комментарии с `#`:

```ini
workspaces = 9          # 1..32, сколько ячеек рисует бар
gap = 10                # зазор между окнами
border = 2              # рамка окна
master_ratio = 0.6      # ширина мастер-колонки
anim_ms = 170           # слайд пространств, 0 — выключить
xwayland = true

terminal = kitty
terminal_alt = alacritty
lock = swaylock -f -c 0a0f0f --grace-sec 2 -K
volume_up = wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%+
volume_down = wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%-
volume_mute = wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle
color_focus = #88C0D0
color_normal = #4C566A

# Пусто — встроенный запуск rocksy; off — без шелла;
# иначе команда, запускаемая через sh -c.
# shell = off

[keys]
super+Return = terminal
super+p = spawn wofi --show drun
super+alt+1 = move-workspace 1
super+bracketleft = workspace-prev
super+bracketright = workspace-next
```

Секция `[keys]` полностью перекрывает встроенную таблицу: тот же аккорд
заменяет действие, `none` — отвязывает клавишу. Аккорд состоит из
модификаторов (`super`, `alt`, `ctrl`, `shift`) и имени клавиши (`a`..`z`,
`0`..`9`, `Return`, `space`, `Left`, `F1`..`F12`, `minus`, `bracketleft`
и т.п.); можно задать evdev-код как `key:25` или `0x19`.

Действия: `spawn <команда>`, `signal <имя>`, `terminal`, `terminal-alt`,
`lock`, `close`, `quit`, `workspace N`, `move-workspace N`,
`workspace-prev|next`, `move-workspace-prev|next`, `float`, `fullscreen`,
`zoom`, `tile`, `cycle-prev|next`, `swap-prev|next`, `reload`,
`resize-master -N|+N` (проценты), `wallpaper`, `launcher`, `clipboard`,
`emoji`, `ai`, `dash`, `screenshot`, `record`, `draw-clear`, `draw-color`.

Переменные окружения: `OXIDE_WORKSPACES`, `OXIDE_GAP`, `OXIDE_BORDER`,
`OXIDE_MASTER_RATIO`, `OXIDE_ANIM_MS`, `OXIDE_XWAYLAND`,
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
| `Super+C` | вернуть окно в раскладку (из floating/fullscreen) |
| `Super+Alt+Space` | floating-режим окна |
| `Super+M`, `Super+W` | сделать текущее окно мастером |
| `Super+Shift+J/K` | поменять окно местами со следующим/предыдущим в стеке |
| `Super+Ctrl+H/L` | уже / шире мастер-колонка |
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
| медиа-клавиши | громкость, mute |

Встроенные бинды — лишь значения по умолчанию; секция `[keys]` в
`~/.config/oxide/config` заменяет любой аккорд или действие (см.
«Конфигурация»).

Клик фокусирует окно и передаётся приложению; наведение курсора фокус не
меняет. Колесо мыши с зажатым `Super` листает пространства (вбок — окна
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
