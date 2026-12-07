# Smart Environmental Data Logger — ESP32-C3 + ESP RainMaker + FreeRTOS

**EGB 4143 Real-Time Embedded Systems — Project (Sep 2026), Universiti Teknologi PETRONAS**
Mario Anak Jablis (22007680)

An IoT environmental logger built on a **Seeed XIAO ESP32-C3**. It measures temperature and humidity with a single DHT11 sensor, shows them on an OLED, streams them to the **ESP RainMaker** app, sends **push notifications** when limits are crossed, accepts **Alexa / Google Assistant** voice commands, updates itself **over the air**, and reports device health to **ESP Insights**. The firmware is built with **ESP-IDF** (no Arduino) and is structured as **seven FreeRTOS tasks** that talk to each other through queues, an event group, a mutex, a binary semaphore and task notifications. No task uses busy-wait delays.

📄 **Web report:** `https://<your-github-username>.github.io/<repo-name>/` · 🎬 **Video:** `<YouTube link>`

---

## Features

| Requirement | How it is met |
|---|---|
| RainMaker monitoring & control | Devices **Room** (temperature, humidity, status, limits), **Light**, **Fan**, **Alarm** |
| Push notifications | `esp_rmaker_raise_alert()` → *"Warning! High Temperature Detected: 40.0°C"* (hysteresis, 5-min reminder, queued while offline) |
| Voice assistant | RainMaker ↔ Alexa / Google Home linking: *"Hey Google, turn on the fan"*, *"Alexa, what's the temperature in Room?"* |
| OTA updates | `esp_rmaker_ota_enable_default()` + dual OTA partitions + automatic rollback |
| ESP Insights dashboard | Heap, Wi-Fi, reboot/crash diagnostics + custom metrics `temp`, `hum` |
| Wi-Fi reset / re-handshake button | D6 button: **click** = reconnect Wi-Fi + MQTT, **hold 3 s** = Wi-Fi reset (re-provision), **hold 10 s** = factory reset |
| Auto recovery after power loss | Async network start, auto-reconnect, exponential-backoff watchdog (5 → 60 s), cloud re-sync and delivery of notifications queued while offline |
| Local UI | 0.91″ OLED (live data, connection state, alarm line), buzzer, BOOT button = mute / light toggle |

## Hardware

| Part | XIAO pin | GPIO | Connection |
|---|---|---|---|
| DHT11 (Grove T&H) | D2 | GPIO4 | SIG → D2, VCC → 3V3, GND → GND (NC unused) |
| OLED 0.91″ SSD1306 128×32 | D4 / D5 | GPIO6 / GPIO7 | SDA → D4, SCK → D5, VCC → 3V3, GND → GND |
| Light LED (red) | D3 | GPIO5 | D3 → 220 Ω → LED anode, cathode → GND |
| Fan LED (green) or relay IN | D0 | GPIO2 | D0 → 220 Ω → LED anode, cathode → GND |
| Buzzer | D7 | GPIO20 | D7 → buzzer +, buzzer − → GND |
| Wi-Fi button SW1 | D6 | GPIO21 | one leg → D6, other leg → GND (internal pull-up) |
| BOOT button (on-board) | D9 | GPIO9 | already on the board |

## Firmware architecture

```mermaid
flowchart LR
  TMR[[Software timer 3 s]] -- give --> SEM((sem_sample))
  SEM --> T1[T1 Sensor]
  T1 -- q_cloud --> T2[T2 Cloud]
  T1 -- q_alert --> T3[T3 Alert / Notify]
  T1 -. notify .-> T7[T7 Display]
  CB[RainMaker write_cb<br/>app · Alexa · Google] -- q_ctrl --> T4[T4 Control]
  BTN[BOOT button] -- q_ctrl --> T4
  EVT[Wi-Fi / IP / MQTT events] -- q_net --> T6[T6 Connectivity]
  SW1[Wi-Fi button] -- q_net --> T6
  OTAEVT[RainMaker OTA events] -- q_ota --> T5[T5 OTA]
  T2 --> RM[(RainMaker cloud)]
  T3 --> RM
  T4 --> RM
  T6 -. notify .-> T2
  EG{{eg_sys event group<br/>WIFI_UP · CLOUD_UP · PROVISIONING · OTA_ACTIVE · ALARM}}
```

| Task | Prio | Blocks on | Job |
|---|---|---|---|
| T3 `alert_task` | 6 | `q_alert` | Threshold + hysteresis logic, push notifications, alarm buzzer |
| T1 `sensor_task` | 5 | `sem_sample` (timer) | DHT11 sampling, fan-out to queues |
| T4 `control_task` | 5 | `q_ctrl` | Executes app / voice / button commands, reports state back |
| T2 `cloud_task` | 4 | `q_cloud` + notification | Rate-limited batched reports to RainMaker, Insights metrics |
| T6 `conn_task` | 4 | `q_net` (timeout = watchdog) | Wi-Fi / MQTT recovery, manual re-handshake, backoff |
| T7 `display_task` | 3 | task notification | OLED rendering |
| T5 `ota_task` | 2 | `q_ota` | Pauses sampling during OTA, status, resume on failure |

Shared state (`S`) is protected by a **mutex**. The global state lives in the **event group** `eg_sys`. Event handlers and button callbacks never block: they only set bits or post to queues.

## Build & flash

Requirements: ESP-IDF **v5.3 – v6.1** (VS Code ESP-IDF extension), XIAO ESP32-C3, USB-C cable.

```bash
idf.py set-target esp32c3
idf.py build flash monitor
```

On the first build, the Component Manager downloads `esp_rainmaker`, `rmaker_app_network`, `rmaker_app_insights`, `rmaker_app_reset` and `button` (see `main/idf_component.yml`). All required configuration is in `sdkconfig.defaults`. Delete `sdkconfig` and do a full clean if you change it.

### First-time setup
1. Install **ESP RainMaker** on your phone and sign in.
2. Flash the board, then tap **Add Device** and scan the QR code printed in the monitor (or open the URL shown under it).
3. Choose your Wi-Fi network. The OLED shows `Online` when the board is connected to the cloud.
4. Voice: in the RainMaker app go to **Settings → Voice Services**, then link **Alexa** or **Google Home**.

### OTA update
1. Bump `version.txt` (e.g. `1.1.0`) and change `FW_NOTE` / `TEMP_CAL_OFFSET_C` in `main.c`.
2. Run `idf.py build`, then upload `build/egb4143_env_logger.bin` at **dashboard.rainmaker.espressif.com → Firmware Images → Add Image**.
3. Click **Start OTA**, pick the node, and confirm. The node downloads the image, reboots, and the monitor shows the new version.

## Repository layout

```
├── CMakeLists.txt          project file (unchanged template)
├── main/
│   ├── main.c              all application code
│   ├── CMakeLists.txt      idf_component_register(SRCS "main.c" INCLUDE_DIRS ".")
│   └── idf_component.yml   managed components
├── partitions.csv          2 × 1.875 MB OTA slots + fctry
├── sdkconfig.defaults      RainMaker, BLE prov, Insights, rollback, console
├── version.txt             firmware version used for OTA
└── docs/index.html         web-based project report (GitHub Pages)
```

## Test results

| Test | Expected | Result |
|---|---|---|
| Provision with app | Node appears, readings every 10 s | ☐ |
| Heat DHT11 above limit | Buzzer beeps + phone notification | ☐ |
| BOOT click during alarm | Buzzer muted, alarm line shows `M` | ☐ |
| "Hey Google, turn on the fan" | Fan LED on, app updates | ☐ |
| Router off 2 min → on | OLED `WiFi * reconnect` → `Online`; queued alert delivered | ☐ |
| Pull USB power → restore | Reconnects automatically, no button press | ☐ |
| Wi-Fi button click | Monitor shows re-handshake, MQTT reconnects | ☐ |
| Hold Wi-Fi button 3 s | Credentials erased, provisioning restarts | ☐ |
| OTA 1.0.0 → 1.1.0 | New version in monitor + app | ☐ |
| Insights dashboard | Node visible with heap/Wi-Fi/metrics | ☐ |

## License
MIT. Built with Espressif ESP-IDF, ESP RainMaker and ESP Insights components.
