# Syava — кастомная прошивка на базе `78/xiaozhi-esp32` (`lc-s3-wifi-1.54tft`)
<img width="770" height="777" alt="image" src="https://github.com/user-attachments/assets/b2abe819-7722-4b88-96c2-c477bc7b1f05" />


Сборка голосового ассистента на базе `78/xiaozhi-esp32` под плату **`lc-s3-wifi-1.54tft`** (ESP32-S3, 16 МБ Flash, дисплей 1.54" ST7789 `240×240`, аудиокодек ES8311) с использованием **`ESP-IDF v6.1.1`**.

## Что добавлено

- **Голосовые напоминания с хранением в NVS** (`reminders.h`, `reminders.cc`):
  - относительный таймер (`1..10080` мин) и постановка на точное время `HH:MM` (с переносом на следующий день, если время уже прошло);
  - сохранение списка и счётчика ID в NVS (`reminders` / `items_json`, `next_id`) — переживает перезагрузку;
  - повтор сработавшего напоминания каждые `120` секунд (до `3` раз) до подтверждения голосом или кнопкой `BOOT`;
  - пробуждение экрана (`power_save_timer_->WakeUp()`), подъём громкости минимум до `75`, короткий сигнал `OGG_POPUP` и запуск озвучки через короткую метку `SpeakText("reminder")` (в обход ограничения облака `xiaozhi.me` на длинные строки в `detect`).
- **Интернет-радио через Radio Browser API** (`radio_player.h`, `radio_player.cc`):
  - поиск MP3-потоков по названию станции или жанру с перебором API-зеркал (`de1`, `nl1`, `at1`, `de2`, `fi1`);
  - приоритет точного совпадения названия (`radio <name>`, затем целое слово), а при равенстве — `http://` выше `https://`;
  - отдельный сетевой поток чтения (`radio_net`) и кольцевой буфер (`48 КБ` с откатом на `24 КБ`, предбуферизация `16 КБ`), переход по редиректам `301/302/303/307/308` и линейная интерполяция при ресемплинге;
  - автоматическая пауза на время срабатывания напоминания (`PauseForReminder()`) и возобновление при возврате в `kDeviceStateIdle` (`ResumeAfterReminder()`).
- **Пробуждение по двойному хлопку** (`main/audio/audio_service.cc`):
  - анализ уже прочитанного `16 кГц` PCM-буфера внутри `AudioService::ReadAudioData()` (без второго обращения к I2S);
  - порог `peak > 9500`, `peak > avg * 3`, пауза между двумя хлопками `140..800 мс`, кулдаун `3000 мс`;
  - отключается во время воспроизведения радио (`!RadioPlayer::GetInstance().IsPlaying()`).
- **Отключаемая рамка из звёзд по периметру экрана** (`lc-s3-wifi-1.54tft.cc`):
  - 24 точки (`3–4 px`, цвета `#E53935`, `#1E88E5`, `#FB8C00`) на `lv_layer_top()` только в рамке шириной `24 px` по краям экрана `240×240`, центр с глазами и субтитрами не перекрывается;
  - включение/выключение по голосу с сохранением в NVS (`ui_prefs` / `stars_en`) и паузой LVGL-таймера при выключении.
- **Защита от самоперебивания во время речи** (`main/application.cc`):
  - в состоянии `kDeviceStateSpeaking` (при `listening_mode_ != kListeningModeRealtime`) детектор wake word отключается, чтобы собственный голос из динамика не обрывал длинные фразы.
 
     [![Обзор прошивки Syava на YouTube](https://i.ytimg.com/vi/DXVnn5Uj0bc/hqdefault.jpg)](https://youtube.com/shorts/DXVnn5Uj0bc)



## Затронутые файлы

| Файл | Назначение |
| --- | --- |
| `main/boards/lc-s3-wifi-1.54tft/reminders.h`, `reminders.cc` | Менеджер напоминаний, NVS, повторы, MCP `self.reminder.*` |
| `main/boards/lc-s3-wifi-1.54tft/radio_player.h`, `radio_player.cc` | Поиск по Radio Browser, буферизация, MP3-декодер, MCP `self.radio.*` |
| `main/boards/lc-s3-wifi-1.54tft/lc-s3-wifi-1.54tft.cc` | Подключение модулей, кнопка `BOOT` для снятия напоминания, звёздная рамка `self.screen.stars` |
| `main/application.h`, `main/application.cc` | Метод `SpeakText(...)`, отключение wake word в `kDeviceStateSpeaking`, `ResumeAfterReminder()` в `kDeviceStateIdle` |
| `main/audio/audio_service.cc` | Детектор двойного хлопка в `AudioService::ReadAudioData()` |
| `main/CMakeLists.txt` | Добавлен `esp_http_client` в `PRIV_REQUIRES` |

## Зарегистрированные MCP-инструменты

| Инструмент | Аргументы | Описание |
| --- | --- | --- |
| `self.reminder.set` | `minutes` (`1..10080`), `text` | Поставить напоминание через заданное число минут |
| `self.reminder.set_time` | `hour` (`0..23`), `minute` (`0..59`), `text` | Поставить напоминание на локальное время `HH:MM` (с переносом на завтра) |
| `self.reminder.list` | — | Показать список активных напоминаний |
| `self.reminder.cancel` | `id` (`1..1000000`) | Удалить напоминание по номеру |
| `self.reminder.pending` | — | Вернуть и очистить текст только что сработавшего напоминания |
| `self.reminder.ack` | — | Подтвердить сработавшее напоминание и остановить повторы |
| `self.radio.search_and_play` | `name`, `tag` (латиницей) | Найти MP3-станцию в Radio Browser и запустить поток |
| `self.radio.stop` | — | Остановить радио |
| `self.radio.status` | — | Вернуть статус воспроизведения и название станции |
| `self.screen.stars` | `enabled` (`bool`) | Включить или выключить мерцающую рамку по периметру экрана |

## Системный промпт для агента на `xiaozhi.me`

Добавьте этот блок в настройки роли агента в консоли `xiaozhi.me`:

```text
Если пользователь прислал слово `reminder`, сразу вызови инструмент `self.reminder.pending` и коротко озвучь полученный текст напоминания вслух.
Если пользователь называет точное время (например, «в 18:30»), вызывай `self.reminder.set_time` с часом и минутой.
Если пользователь подтверждает сработавшее напоминание («ок», «понял», «принял», «сделал», «выключай»), вызывай `self.reminder.ack`.
Для включения интернет-радио вызывай `self.radio.search_and_play`. Всегда переводи название станции (`name`) и жанр (`tag`) на английский/латиницу: например, «Рекорд» или «радио Рекорд» -> `name="Record"`, «Европа Плюс» -> `name="Europa Plus"`, «Наше радио» -> `name="Nashe"`, «рок» -> `tag="rock"`, «джаз» -> `tag="jazz"`, «синтвейв» -> `tag="synthwave"`, «электроника» -> `tag="electronic"`. Если пользователь просит конкретную станцию, передавай `name` и пустой `tag`; если просит жанр, передавай пустой `name` и `tag`. Для выключения радио вызывай `self.radio.stop`.
Для включения или выключения мерцающей рамки из звёзд по краям экрана вызывай `self.screen.stars` с параметром `enabled`.
```

## Сборка и прошивка (Windows, ESP-IDF v6.1.1)

Откройте **ESP-IDF Terminal** в корне проекта:

```powershell
python "$env:IDF_PATH\tools\idf.py" build
```

Если папка проекта переносилась или переименовывалась, перед первой сборкой очистите кэш CMake (`sdkconfig` сохраняется):

```powershell
python "$env:IDF_PATH\tools\idf.py" fullclean
python "$env:IDF_PATH\tools\idf.py" build
```

### Резервная копия всех 16 МБ Flash

```powershell
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset read-flash 0x0 0x1000000 backup_16MB.bin
```

### Прошивка

Полная запись всех разделов (при первой установке или смене разметки):

```powershell
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x0 build\bootloader\bootloader.bin 0x8000 build\partition_table\partition-table.bin 0xd000 build\ota_data_initial.bin 0x20000 build\xiaozhi.bin 0x800000 build\generated_assets.bin
```

Обновление только приложения (без перезаписи NVS и `assets`):

```powershell
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x20000 build\xiaozhi.bin
```

Обновление только раздела `assets` (максимальный размер раздела — `8192 KB` / `8 388 608` байт):

```powershell
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x800000 assets.bin
```

Монитор порта (выход — `Ctrl + ]`):

```powershell
python "$env:IDF_PATH\tools\idf.py" -p COM7 monitor
```

## Быстрая установка готовой прошивки (`v1.0`)

Если не хотите настраивать ESP-IDF и собирать проект из исходников, скачайте готовые файлы из раздела **[Releases]([https://github.com](https://github.com/Jiligriv/syava-xiaozhi-esp32/releases/tag/v1.0)**:

- **`syava_full_16MB_v1.0.bin`** — полный образ на 16 МБ (загрузчик, таблица разделов, прошивка и пакет `assets` с голосовой активацией). Личные настройки Wi-Fi и токены в образ не включены.
- **`xiaozhi.bin`** — только раздел приложения (для обновления уже прошитой платы без перезаписи `assets` и NVS).

### Прошивка полного образа одной командой (`0x0`)

Подключите плату к ПК (замените `COM7` на свой порт при необходимости) и выполните:

```powershell
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x0 syava_full_16MB_v1.0.bin
```

### Обновление только приложения (`0x20000`)

```powershell
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x20000 xiaozhi.bin
```


## Основа и лицензия

Проект построен на базе `78/xiaozhi-esp32` с сохранением исходной лицензии из файла `LICENSE`.
