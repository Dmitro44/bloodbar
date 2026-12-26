# bloodbar

Лёгкий аналог waybar на языке **Blood** для Wayland (niri / wlr-layer-shell) с нативными всплывающими окнами быстрых настроек.

Рендер и ввод сделаны на C (wayland-client + layer-shell + Cairo + Pango + wl_shm), логика, конфиг и модули — на Blood. Нет GTK/Qt/Electron/wgpu/Vulkan, поэтому потребление памяти заметно ниже, чем у waybar и Quickshell.

## Сборка и запуск

Требования:

- Blood 0.0.23 (`export PATH="$HOME/.blood/bin:$PATH"`)
- Clang, `wayland-client`, `cairo`, `pangocairo`, `pango`, `glib-2.0`, `gobject-2.0`, `harfbuzz`
- Композитор с `zwlr_layer_shell_v1` (niri 26.04)
- Утилиты для модулей: `wpctl` (PipeWire), `nmcli` (NetworkManager), `makoctl` (mako), `brightnessctl`, `niri`
- Шрифт `JetBrainsMono Nerd Font Propo`

```sh
export PATH="$HOME/.blood/bin:$PATH"
cd /home/velebes/Projects/bloodbar
blood pkg lock          # один раз: зависимость toml
blood build --dev       # или blood build
./bloodbar
```

Конфиг ищется так:

1. `$BLOODBAR_CONFIG`, если задан;
2. `./config.toml` в текущем каталоге;
3. `$HOME/.config/bloodbar/config.toml`.

При необходимости положить конфиг в `~/.config/bloodbar/config.toml` и запускать `./bloodbar` из любого каталога.

> Если waybar уже занимает тот же край экрана, его нужно временно остановить (`pkill waybar`) — иначе два layer-shell бара будут делить exclusive zone. В автозапуск niri bloodbar не прописан.

## Конфигурация (TOML + hot reload)

Пример — в [`config.toml`](config.toml). Секции:

- `[bar]`: `position` (`left` / `right` / `top` / `bottom`), толщина `size`, отступы `margin_top/left/right/bottom`, `exclusive`, `layer` (`background` / `bottom` / `top` / `overlay`).
- `[style]`: цвета в формате `#RRGGBB` или `#RRGGBBAA` (`background`, `foreground`, `accent`, `muted`, `error`, `popup_background`, `popup_foreground`, `popup_border`), `font`, `font_size`, `clock_size`, `padding`, `popup_width`, `popup_gap`.
- `[modules]`: списки `left`, `center`, `right`. Для вертикального бара `left` — верхняя группа, `center` — середина, `right` — нижняя группа. Для горизонтального — левая/центральная/правая.

Hot reload: `config.toml` опрашивается раз в секунду. При изменении стиль/размеры/позиция/модули применяются без перезапуска; открытый попап и состояние сохраняются, если не меняется геометрия бара/ширина попапа. При ошибке парсинга в stderr пишется `config parse failed; keeping previous config`, продолжает работать предыдущий конфиг. Изменение файла подхватывается целиком (стили живут в том же TOML, отдельного CSS нет).

### Поддерживаемые модули

| Модуль | Что показывает / делает |
|---|---|
| `workspaces` | Воркспейсы niri через IPC (`$NIRI_SOCKET`), сортировка по `idx`, клик — `FocusWorkspace` |
| `clock` | Время и дата; вертикально 4 строки (`HH`, `MM`, `dd`, `mm`), горизонтально одна строка `HH:MM dd.mm` |
| `network` | Иконка Wi-Fi/Ethernet/off через `nmcli`; hover/клик — попап Wi-Fi |
| `system-expander` | Свёрнутый значок `󰍹`; при наведении плавно выезжают `cpu`, `memory`, `temperature` (350 мс, ease, как drawer в waybar) |
| `system` / `cpu` / `memory` / `temperature` | Всегда видимые метрики (`/proc/stat`, `/proc/meminfo`, `/sys/class/thermal`) |
| `system-icon` | Иконка терминала; клик запускает `alacritty -e btop` |
| `backlight` | Яркость из `/sys/class/backlight/*`; колесо мыши меняет через `brightnessctl` |
| `volume.sink` / `volume.source` | Громкость/мьют через `wpctl`; hover/клик — аудио-попап с двумя слайдерами; правый клик — mute |
| `battery` | Заряд/статус из `/sys/class/power_supply/BAT*` |
| `language` | Раскладка niri (`US`/`RU`), клик переключает следующую |
| `notifications` | Колокольчик; hover/клик — история уведомлений mako |

В вертикальном баре текст и иконка/единица метрики рисуются на отдельных строках (например `57%` и `󰕾`, `50` и `℃`), чтобы бар оставался узким (38 px).

### Попапы

- **Audio**: слайдеры Output (sink) и Mic (source), кнопки Mute/Unmute. Клик и перетаскивание по слайдеру вызывают `wpctl set-volume`, mute — `wpctl set-mute`. Правый клик по модулю на баре тоже переключает mute.
- **Wi-Fi** (`network`): статус подключения и список сетей `nmcli device wifi list` (до 9). Активная сеть подсвечена. Клик по сети запускает `nmcli device wifi connect <ssid>` (для сетей с сохранённым профилем/открытых; ввод пароля в попапе пока не реализован). При открытии запускается `nmcli device wifi rescan`.
- **Notifications** (`notifications`): активные уведомления `makoctl list -j`, если нет — история `makoctl history -j` (до 6), кнопка `Clear all` (`makoctl dismiss --all`).

Поведение:

- Попап открывается **при наведении** на модуль (network / volume.sink / volume.source / notifications) и по клику; повторный клик закрепляет/закрывает; клик по фону бара или крестик закрывает. Переход на другой триггер переключает попап.
- Появление попапа анимируется: поверхность выезжает из-за бара (24 px за 200 мс, ease-out).
- Позиция относительно бара: слева бар → попап справа от бара; справа → слева; сверху → снизу; снизу → сверху. Учитываются `popup_gap`, ширина/высота попапа и размер экрана (прижатие к краям/центрирование по клику).
- Отдельного окна вне layer-shell нет: попап — это второй слой `zwlr_layer_surface_v1` на том же слое.

## Структура проекта

```
main.blood          цикл событий, hot reload, таймеры, анимации
config.blood        Config, парсинг TOML, цвета
modules.blood       сбор данных модулей (niri, wpctl, nmcli, mako, sysfs/procfs)
ui.blood            layout бара, отрисовка модулей/попапов, обработка ввода
wayland.blood       FFI-обёртки над C-хостом (extern service Wayland)
config_tests.blood  тесты парсера конфига
modules_tests.blood тесты парсеров модулей
c/bar.c             Wayland layer-shell + Cairo/Pango + wl_shm + pointer
c/wlr-layer-shell-* сгенерированные wayland-scanner протоколы layer-shell
c/xdg_stub.c        заглушка xdg_popup_interface для линковки
config.toml         пример конфига под текущие модули waybar
```

Поток данных: Blood раз в кадр/по событию обновляет модель и вызывает `bb_begin_*` → `bb_rect` / `bb_text` / `bb_hit` / `bb_clip` → `bb_end`. C-хост владеет Wayland-соединением, шареной памятью, Pango-раскладкой, pointer-событиями и очередью событий (`click`, `right-click`, `drag`, `scroll`, `hover`, `leave`, configure). Измерения текста кешируются в C, Pango-layout переиспользуется на кадр.

## Производительность (измерено в этом окружении)

- RSS запущенного бара: **~28–30 МБ** (Cairo/Pango/fontconfig + небольшой C/Blood рантайм).
- Для сравнения: waybar в той же сессии — **~71 МБ** RSS (и больше при активных виджетах); Quickshell обычно существенно тяжелее.
- Idle CPU: **~0.6%** (нет перерисовки в простое; кадры только по таймерам/событиям).
- Анимация drawer/popup: 60 fps (16 мс), рендер кадра занимает единицы миллисекунд.

## Проверено вручную

- `blood check`, `blood lint` (0 findings), `blood test` (7 тестов).
- Запуск в niri 26.04: вертикальный бар слева на весь экран, exclusive zone, клики/скролл, hover.
- Горизонтальные бары top/bottom (скриншоты, layout).
- Sliding-попапы: audio (слайдер меняет `wpctl` громкость 0.68 → 0.61, значение сразу в баре), Wi-Fi список, история уведомлений; позиционирование слева/справа и выездная анимация (реальный pointer через `wlr-virtual-pointer`).
- Hover-drawer `system-expander`: выезд/закрытие за 350 мс, клиппинг, плавность.
- Hot reload: смена цвета применяется без перезапуска; битый TOML не ломает бар.
- RSS/CPU замерены через `/proc/<pid>/status` и `ps`.

## Что пока не реализовано / ограничения

- **Tray (StatusNotifierItem) и `tray-expander`** — не реализованы; для трея нужен DBus-клиент и иконки. `mpris`/медиаплеер, `custom/update`, календарь-тултип, кастомные `exec`-модули — тоже в следующих шагах.
- Группы из waybar (`group/*`, кроме встроенного `system-expander`) не конфигурируются в TOML; список дочерних модулей drawer фиксирован (`cpu`, `memory`, `temperature`).
- Нет клавиатурного ввода в попапах (Escape не закрывает, поле пароля Wi-Fi не вводится), нет закрытия попапа по клику вне layer-shell поверхностей (закрытие: крестик, клик по фону бара, уход наведения на нетриггерный модуль бара, переключение триггера).
- Несколько выходов: размер экрана берётся из последнего `wl_output` с mode/scale; бар создаётся без привязки к конкретному output (композитор выбирает сам), позиционирование попапа считает один логический экран. Дробный scale не тестировался.
- Настройка стилей только через TOML (CSS waybar не парсится); закруглённых углов/теней нет по дизайну (как в текущем waybar style.css).
- Уведомления читаются через mako (`makoctl`), собственного notification daemon нет; история mako не очищается кнопкой (кнопка делает `makoctl dismiss --all` для активных).
- Wi-Fi подключение к новой WPA-сети без сохранённого профиля может не сработать (нет ввода пароля/агента).
- Нет авто-start в niri (по условию задачи); для постоянного использования добавить запуск `bloodbar` в конфиг niri или systemd user unit вручную.
