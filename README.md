# Oxide

Oxide — Wayland-композитор на базе [Cage](https://github.com/cage-kiosk/cage)
(wlroots 0.20) с оконной моделью **«Sitoa»** (фин. «связывать»). Форк
сохраняет простоту cage, но держит все приложения открытыми:

- каждое окно по умолчанию занимает всю рабочую область; переключение
  окон — это поднятие нужного окна наверх, а не перекладка раскладки;
- `Super+Alt+<буква>` — слот окна «на лету»: на свободный слот окно
  привязывается, на занятый другим окном — композитор переключается на
  него, на собственный слот — отвязывает;
- `Super+W` — сетка всех окон (живые миниатюры в масштабе): клик или
  `Enter` переключает на выбранное, `Super+Alt+<буква>` назначает слот;
- `Super+F` — настоящий fullscreen (закрывает и панель), `Super+C` —
  maximize обратно на рабочую область;
- `Super+Alt+Space` — floating: окно можно двигать (`Super+ЛКМ`) и
  масштабировать (`Super+ПКМ`).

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
Пример:

```sh
systemctl --user import-environment WAYLAND_DISPLAY
systemctl --user start driftshell-clipd
$HOME/bin/rocksy reload
command -v tgp >/dev/null && (pgrep -x tgp >/dev/null || setsid -f tgp)
```

## Горячие клавиши

| Клавиши | Действие |
|---|---|
| `Super+Return` | терминал (`OXIDE_TERMINAL`, иначе kitty) |
| `Super+T` / `Super+Shift+T` | kitty / alacritty |
| `Super+Q` / `Super+Shift+Q` | закрыть окно / выйти из oxide |
| `Super+D` | лаунчер Rocksy |
| `Super+V` / `Super+A` | буфер обмена / AI-панель |
| `Super+F` | fullscreen (поверх панели), повторно — обратно |
| `Super+C` | maximize на рабочую область |
| `Super+Alt+Space` | floating-режим окна |
| `Super+W` | сетка всех окон |
| `Super+Shift+W` | сменить обои (сохраняется в `~/.cache/roksi/wallpaper`) |
| `Super+Alt+<буква>` | назначить/переключиться на слот окна |
| `Super+Tab`, `Super+J` / `K`, стрелки | следующее / предыдущее окно |
| `Alt+Tab` | то же |
| `Super+Shift+S/C/R` | скриншот / пипетка / запись |
| `Super+L` | swaylock |
| `Super+Shift+G` / `Ctrl+G` | очистить / сменить цвет рисования |
| медиа-клавиши | громкость, mute |

Клик по окну фокусирует его и передаётся приложению; в сетке клик по
миниатюре переключает на это окно. Колесо мыши с зажатым `Super`
переключает окна, в сетке — двигает выбор. `Super+ЛКМ` тащит окно,
`Super+ПКМ` меняет размер (окно становится floating). `Caps` переключает
XKB-группу (`us`/`ru`); бинды матчатся по физическим клавишам, поэтому
одинаково работают в обеих раскладках. Голый тап `Super` открывает
лаунчер, `Escape` закрывает сетку и больше не завершает композитор.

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
oxide msg action maximize            # вернуть окно на рабочую область
oxide msg action float-toggle        # отцепить/вернуть окно
oxide msg action wallpaper           # сменить обои (сигнал шеллу)
oxide msg action close-window
oxide msg action quit
```

Формат совместим с `driftwm msg`, чтобы одни и те же хелперы Rocksy
работали в обеих сессиях. `~/.local/bin/wm-msg` выбирает oxide, если найден
его сокет, иначе driftwm. `driftshell-state` и переключение раскладки в
`roksi/shell.qml` уже используют `wm-msg`.

В `state` у окон есть `id`, `app_id`, `title`, `is_focused`, `floating`,
`fullscreen` и `slot` (`"z"` или `null`); `mode` — `sitoa`, `overview` —
`true`/`false`; `layout_short` — строго `us`/`ru` для отображения в панели.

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

- `sitoa.c` — модель Sitoa, слоты, сетка окон, z-порядок;
- `layer.c` — layer-shell, usable area, фокус панелей;
- `ipc.c` — `oxide msg`, подписка и снапшоты;
- `seat.c` — бинды, XKB-раскладка, указатель;
- `view.c`, `xdg_shell.c`, `xwayland.c` — окна и метаданные.

Лицензия — см. [LICENSE](LICENSE). Проект вырос из Cage © Jente Hidskes.
