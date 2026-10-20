# Oxide

Oxide — Wayland-композитор на базе [Cage](https://github.com/cage-kiosk/cage)
(wlroots 0.20) с оконной моделью **«Sitoa»** (фин. «связывать»). Форк
сохраняет простоту cage, но держит все приложения открытыми. Окна живут на
горизонтальной ленте «кассеты», по кадру на окно:

- кадр = рабочая область; окна в кадре не перекрывают друг друга, а
  переключение окон — это скольжение ленты к нужному кадру;
- каждое новое окно открывается своим новым кадром в конце ленты, и лента
  сразу едет к нему (по умолчанию — «свой воркспейс»);
- каждому окну автоматически достаётся комбо `Super+1`..`Super+9` по
  номеру кадра; при закрытии кадра авто-номера перенумеровываются;
- `Super+Alt+Z` — режим назначения: следующее комбо с `Super` (например
  `Super+3`) привязывает текущее окно, и потом это комбо переключает на
  него; `Esc`, повторный `Super+Alt+Z`, клик или таймаут 2.5 с отменяют;
- `Super+W` — сетка всех окон (живые миниатюры в масштабе): клик или
  `Enter` переключает на выбранное;
- `Super+F` — настоящий fullscreen (закрывает и панель), `Super+C` —
  вернуть fullscreen/floating-окно в его кадр;
- `Super+Alt+Space` — floating: единственный режим, где окна могут
  перекрываться; двигать (`Super+ЛКМ`) и масштабировать (`Super+ПКМ`).
- кадры можно **совмещать**: `Super+Alt+<комбо>` переносит текущее окно в
  кадр, привязанный к этому комбо (`Super+Alt+2` → кадр на `Super+2`), и
  окна делят кадр на равные колонки, границу между двумя окнами в одном
  кадре можно таскать мышью (размеры сохраняются); `Super+Left drag` на
  окне переставляет его в кадре; `Super+Alt+Left/Right` — в соседний
  кадр, `Super+Alt+Down` — обратно в отдельный;
- фокус следует за указателем: достаточно навести курсор на окно, клик не
  нужен.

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

## Горячие клавиши

| Клавиши | Действие |
|---|---|
| `Super+Return` | терминал (`OXIDE_TERMINAL`, иначе kitty) |
| `Super+T` / `Super+Shift+T` | kitty / alacritty |
| `Super+Q` / `Super+Shift+Q` | закрыть окно / выйти из oxide |
| `Super+D` | лаунчер Rocksy |
| `Super+S` | дашборд Rocksy (часы, железо, таймер, кадры) |
| `Super+V` / `Super+A` | буфер обмена / AI-панель |
| `Super+F` | fullscreen (поверх панели), повторно — обратно |
| `Super+C` | вернуть окно в его кадр (из floating/fullscreen) |
| `Super+Alt+Space` | floating-режим окна |
| `Super+W` | сетка всех окон |
| `Super+Shift+W` | сменить обои (сохраняется в `~/.cache/roksi/wallpaper`) |
| `Super+Alt+Z`, затем комбо | привязать окно к комбо (`Super+Alt+Z` → `Super+3`) |
| `Super+Alt+<комбо>` | перенести окно в кадр этого комбо (`Super+Alt+2`) |
| `Super+Alt+Left/Right` | перенести окно в кадр слева/справа |
| `Super+Alt+Down` | вынести окно из общего кадра в собственный |
| `Super+1`..`Super+9` | перейти к кадру (авто-номера окна) |
| `Super+Tab`, `Super+J` / `K`, стрелки | следующее / предыдущее окно |
| `Alt+Tab` | то же |
| `Super+Shift+S/C/R` | скриншот / пипетка / запись |
| `Super+L` | swaylock |
| `Super+Shift+G` / `Ctrl+G` | очистить / сменить цвет рисования |
| медиа-клавиши | громкость, mute |

Наведение курсора фокусирует окно (клик для этого не нужен), клик
фокусирует и передаётся приложению; в сетке клик по миниатюре переключает
на это окно. Колесо мыши с зажатым `Super`
переключает кадры, в сетке — двигает выбор. `Super+ЛКМ` двигает и
`Super+ПКМ` масштабирует только **floating**-окно; окно в кадре
неподвижно (сначала `Super+Alt+Space`, потом тащить). `Caps` переключает
XKB-группу (`us`/`ru`); бинды матчатся по физическим клавишам, поэтому
одинаково работают в обеих раскладках. Голый тап `Super` открывает
лаунчер, `Escape` закрывает сетку и больше не завершает композитор.
Назначенные комбо перекрывают встроенные бинды (можно занять даже
`Super+T`); номер авто-слота обновляется при открытии/закрытии кадров,
ручные назначения остаются как есть.

## IPC

Сокет: `$XDG_RUNTIME_DIR/oxide-<WAYLAND_DISPLAY>.sock` (переопределяется
`OXIDE_SOCKET`). Клиент — тот же бинарь:

```sh
oxide msg state                      # {"State":{layout_short,mode,windows[...]}}
oxide msg subscribe --json           # снапшот сразу + событие на каждое изменение
oxide msg focus --json               # сфокусированное окно
oxide msg focus --id 3               # сфокусировать окно по id
oxide msg layout                     # короткий код раскладки: us, ru
oxide msg action switch-layout next  # переключить XKB-группу
oxide msg action cycle               # следующее окно
oxide msg action overview on|off|toggle  # сетка всех окон
oxide msg action fullscreen on|off|toggle
oxide msg action maximize            # вернуть окно в его кадр
oxide msg action float-toggle        # отцепить/вернуть окно
oxide msg action merge-left|merge-right  # перенести окно в соседний кадр
oxide msg action unmerge             # вынести окно из общего кадра
oxide msg action wallpaper           # сменить обои (сигнал шеллу)
oxide msg action close-window
oxide msg action quit
```

Формат совместим с `driftwm msg`, чтобы одни и те же хелперы Rocksy
работали в обеих сессиях. `~/.local/bin/wm-msg` выбирает oxide, если найден
его сокет, иначе driftwm. `driftshell-state` и переключение раскладки в
`roksi/shell.qml` уже используют `wm-msg`.

В `state` у окон есть `id`, `app_id`, `title`, `is_focused`, `floating`,
`fullscreen`, `slot` (`"Super+3"` или `null`), `frame` (номер кадра с 1) и
`frame_size` (сколько окон в кадре); `mode` — `sitoa`,
`overview` — `true`/`false`, `assigning` — ждёт ли композитор комбо для
назначения; `layout_short` — строго `us`/`ru` для отображения в панели.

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

- `sitoa.c` — модель Sitoa: лента кадров, слайд, слоты/назначения, сетка;
- `layer.c` — layer-shell, usable area, фокус панелей;
- `ipc.c` — `oxide msg`, подписка и снапшоты;
- `seat.c` — бинды, XKB-раскладка, указатель;
- `view.c`, `xdg_shell.c`, `xwayland.c` — окна и метаданные.

Лицензия — см. [LICENSE](LICENSE). Проект вырос из Cage © Jente Hidskes.
