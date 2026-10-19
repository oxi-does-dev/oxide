# Oxide

Oxide — Wayland-композитор на базе [Cage](https://github.com/cage-kiosk/cage)
(wlroots 0.20) с оконной моделью **«Орбита»**. Форк сохраняет простоту cage,
но вместо одного maximized-окна показывает все приложения одновременно:

- сфокусированное окно — **ядро** в центре (60% × 56% рабочей области);
- остальные окна — **живые миниатюры** на эллипсе вокруг ядра
  (масштаб 0.20–0.30, прозрачность и z-порядок зависят от глубины);
- смена фокуса вращает кольцо: передний спутник летит в центр, прежнее
  ядро уходит в хвост кольца;
- режим фокуса (`Super+F`) разворачивает ядро на всю рабочую область,
  кольцо растворяется.
- режим тайлинга (`Super+Shift+F`) раскладывает окна без перекрытий:
  фокусное окно — мастер-колонка слева (58%), остальные — стопкой справа.
  Переключение фокуса меняет мастера.
- окно можно отцепить от раскладки и двигать/масштабировать мышью:
  `Super+ЛКМ` — перемещение, `Super+ПКМ` — ресайз за ближайший угол.
  Такое окно остаётся поверх раскладки; `Super+Shift+M` возвращает его
  обратно.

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
~/bin/oksy

# или напрямую:
XKB_DEFAULT_LAYOUT=us,ru \
XKB_DEFAULT_OPTIONS=grp:caps_toggle,caps:shift \
./build/oxide -s -a -0.5
```

`oksy` — обёртка, аналог `ksy`: `-s` разрешает переключение VT, `-a -0.5`
замедляет указатель, `-A flat` включает линейный профиль.
`OXIDE_ACCEL`, `OXIDE_PROFILE`, `OXIDE_BIN` переопределяют параметры.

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
| `Super+T` / `Shift+T` / `Alt+T` | kitty / alacritty / foot |
| `Super+Q` / `Super+Shift+Q` | закрыть окно / выйти из oxide |
| `Super+D` | лаунчер Rocksy |
| `Super+V` / `Super+A` | буфер обмена / AI-панель |
| `Super+Space`, `Super+F` | режим фокуса (ядро на всю область) |
| `Super+Shift+F`, `Super+Shift+Space` | режим тайлинга (мастер + стек) |
| `Super+Shift+M` | отцепить/вернуть floating-окно |
| `Super+Tab`, `Super+J` / `K`, стрелки | следующее / предыдущее окно |
| `Alt+Tab` | то же кольцо |
| `Super+Shift+S/C/R` | скриншот / пипетка / запись |
| `Super+L` | swaylock |
| `Super+Shift+G` / `Ctrl+G` | очистить / сменить цвет рисования |
| медиа-клавиши | громкость, mute |

Колесо мыши с зажатым `Super` вращает кольцо; клик по миниатюре делает её
ядром, клик по ядру передаётся приложению. `Super+ЛКМ` тащит окно,
`Super+ПКМ` меняет размер. `Caps` переключает XKB-группу (`us`/`ru`);
бинды матчатся по физическим клавишам, поэтому одинаково работают в обеих
раскладках. `Escape` больше не завершает композитор.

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
oxide msg action focus-mode          # toggle режима фокуса
oxide msg action tile-mode on|off|toggle
oxide msg action float-toggle        # отцепить/вернуть окно
oxide msg action close-window
oxide msg action quit
```

Формат совместим с `driftwm msg`, чтобы одни и те же хелперы Rocksy
работали в обеих сессиях. `~/.local/bin/wm-msg` выбирает oxide, если найден
его сокет, иначе driftwm. `driftshell-state` и переключение раскладки в
`roksi/shell.qml` уже используют `wm-msg`.

В `state` у окон есть `id`, `app_id`, `title`, `is_focused` и
`floating`; `mode` — `orbit`, `focus` или `tile`; `layout_short` — строго
`us`/`ru` для отображения в панели.

## Особенности и ограничения

- Multi-output: раскладка «Орбиты» считается для общего output-layout;
  панельные exclusive-зоны уменьшают usable area.
- Fullscreen-клиенты (например, `foot -F`, видео) занимают весь output,
  оставаясь под слоем `top` — панель видна поверх.
- Клиентские CSD (foot с `csd.preferred=client`) рисуются как есть и могут
  выступать над геометрией ядра; для терминалов лучше
  `csd.preferred=none`.
- XWayland поддерживается так же, как в cage (`-x` отключает).

## Файлы

- `orbit.c` — модель «Орбита», анимация, z-порядок, режим фокуса;
- `layer.c` — layer-shell, usable area, фокус панелей;
- `ipc.c` — `oxide msg`, подписка и снапшоты;
- `seat.c` — бинды, XKB-раскладка, указатель;
- `view.c`, `xdg_shell.c`, `xwayland.c` — окна и метаданные.

Лицензия — см. [LICENSE](LICENSE). Проект вырос из Cage © Jente Hidskes.
