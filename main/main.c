/*
 * =====================================================================================
 *  EGB 4143 Real-Time Embedded Systems - Project (September 2026)
 *  Smart Environmental Data Logger  |  Seeed XIAO ESP32-C3  |  ESP-IDF + ESP RainMaker
 *  Student : Mario Anak Jablis (22007680)
 * -------------------------------------------------------------------------------------
 *  main/CMakeLists.txt (unchanged default):
 *      idf_component_register(SRCS "main.c" INCLUDE_DIRS ".")
 *
 *  Features
 *    - DHT11 temperature/humidity sensor (Seeed Grove, single sensor)
 *    - 0.91" SSD1306 128x32 OLED status display
 *    - RainMaker: Room sensor, Light, Fan, Alarm devices + adjustable alert limits
 *    - Push notifications on threshold crossing (esp_rmaker_raise_alert)
 *    - Alexa / Google Assistant via RainMaker voice linking (Light, Fan, Alarm, Room temp)
 *    - RainMaker OTA (with app rollback), ESP Insights dashboard + custom metrics
 *    - Wi-Fi button: click = re-handshake, hold 3 s = Wi-Fi reset, hold 10 s = factory reset
 *    - Automatic, non-blocking Wi-Fi/cloud recovery after power or router outage
 *
 *  FreeRTOS structure (no busy-wait delays; tasks block on RTOS objects)
 *    T1 sensor_task   <- binary semaphore given by a 3 s software timer
 *    T2 cloud_task    <- q_cloud (sensor samples) + task notification on reconnect
 *    T3 alert_task    <- q_alert; raises push notifications, drives alarm buzzer
 *    T4 control_task  <- q_ctrl; app / Alexa / Google / button commands
 *    T5 ota_task      <- q_ota;  RainMaker OTA events, pauses sampling during update
 *    T6 conn_task     <- q_net;  Wi-Fi/MQTT events, button re-handshake, backoff watchdog
 *    T7 display_task  <- task notifications from other tasks (1 s refresh fallback)
 *    Shared state protected by a mutex; system state in an event group.
 * =====================================================================================
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"

#include <esp_rmaker_core.h>
#include <esp_rmaker_standard_types.h>
#include <esp_rmaker_standard_params.h>
#include <esp_rmaker_standard_devices.h>
#include <esp_rmaker_schedule.h>
#include <esp_rmaker_ota.h>
#include <esp_rmaker_utils.h>
#include <esp_rmaker_common_events.h>

#include <app_network.h>
#include <app_insights.h>
#include <app_reset.h>
#include <iot_button.h>

#if CONFIG_ESP_INSIGHTS_ENABLED && CONFIG_DIAG_ENABLE_METRICS
#include <esp_diagnostics_metrics.h>
#define USE_INSIGHTS_METRICS 1
#else
#define USE_INSIGHTS_METRICS 0
#endif

/* ===================================== USER SETTINGS ================================ */
#define FW_NOTE                 "v1.0 base"   /* OTA demo: change to "v1.1 cal" */
#define TEMP_CAL_OFFSET_C       0.0f          /* OTA demo: change to -0.5f      */
#define HUM_CAL_OFFSET_PCT      0.0f


#define SENSOR_PERIOD_MS        3000          /* DHT11 needs >= 1 s between reads */
#define CLOUD_MIN_REPORT_MS     10000         /* RainMaker report rate limit       */
#define ALERT_REPEAT_MS         (5 * 60 * 1000)  /* re-notify if still in alarm     */
#define DHT_FAILS_FOR_ALERT     5

#define DEFAULT_TEMP_LIMIT_C    35.0f
#define DEFAULT_HUM_LIMIT_PCT   85.0f
#define TEMP_HYST_C             1.0f
#define HUM_HYST_PCT            3.0f

#define WIFI_RESET_HOLD_S       3
#define FACTORY_RESET_HOLD_S    10

/* ================================ SHARED PIN MAP (XIAO) ============================== */
#define PIN_FAN_LED      GPIO_NUM_2    /* D0  - Fan LED (or relay IN)            */
#define PIN_DHT          GPIO_NUM_4    /* D2  - DHT11 Grove SIG                  */
#define PIN_LIGHT_LED    GPIO_NUM_5    /* D3  - Light LED                        */
#define PIN_OLED_SDA     GPIO_NUM_6    /* D4  - OLED SDA                         */
#define PIN_OLED_SCL     GPIO_NUM_7    /* D5  - OLED SCK/SCL                     */
#define PIN_BTN_WIFI     GPIO_NUM_21   /* D6  - Wi-Fi reset/re-handshake button  */
#define PIN_BUZZER       GPIO_NUM_20   /* D7  - Buzzer (+)                       */
#define PIN_BTN_BOOT     GPIO_NUM_9    /* D9  - on-board BOOT button = mute/light*/


static const char *TAG = "ENVLOG";

/* ===================================== TYPES ======================================== */
typedef struct {
    uint32_t seq;
    bool     dht_ok;
    float    temp_c;
    float    hum_pct;
    int64_t  t_ms;
} sensor_msg_t;

typedef enum {
    CMD_LIGHT, CMD_LIGHT_TOGGLE, CMD_FAN, CMD_ALARM_ENABLE, CMD_MUTE,
    CMD_TEMP_LIMIT, CMD_HUM_LIMIT
} cmd_type_t;

typedef enum { SRC_CLOUD, SRC_BUTTON, SRC_INIT } cmd_src_t;

typedef struct {
    cmd_type_t type;
    cmd_src_t  src;
    bool       b;
    float      f;
} ctrl_cmd_t;

typedef enum {
    NET_GOT_IP, NET_WIFI_DOWN, NET_CLOUD_UP, NET_CLOUD_DOWN,
    NET_PROV_START, NET_PROV_FAIL, NET_BTN_REHANDSHAKE
} net_evt_type_t;

typedef struct {
    net_evt_type_t type;
    int32_t        arg;
} net_evt_t;

typedef struct {
    bool  light, fan, alarm_enabled, muted, alarm_active;
    float temp_limit, hum_limit;
    sensor_msg_t last;
    bool  have_data;
    int   dht_fail_streak;
    char  status[64];
    int8_t rssi;
    uint32_t wifi_drops;
    uint32_t alerts_sent;
} app_state_t;

/* ============================ RTOS OBJECTS & GLOBALS ================================= */
#define EV_WIFI_UP      BIT0
#define EV_CLOUD_UP     BIT1
#define EV_PROVISIONING BIT2
#define EV_OTA_ACTIVE   BIT3
#define EV_ALARM        BIT4

static EventGroupHandle_t eg_sys;
static SemaphoreHandle_t  state_mtx;
static SemaphoreHandle_t  sem_sample;
static QueueHandle_t      q_cloud, q_alert, q_ctrl, q_net, q_ota;
static TimerHandle_t      tmr_sample, tmr_beep;
static TaskHandle_t       h_display, h_cloud;

static app_state_t S;
#define LOCK()   xSemaphoreTake(state_mtx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(state_mtx)

/* RainMaker handles */
static esp_rmaker_device_t *dev_room, *dev_light, *dev_fan, *dev_alarm;
static esp_rmaker_param_t  *p_temp, *p_hum, *p_status;
static esp_rmaker_param_t  *p_temp_lim, *p_hum_lim;
static esp_rmaker_param_t  *p_light, *p_fan, *p_alarm;

enum { DEV_ROOM = 1, DEV_LIGHT, DEV_FAN, DEV_ALARM };

static inline int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static inline void notify_display(void) { if (h_display) xTaskNotifyGive(h_display); }

static void set_status(const char *s)
{
    LOCK();
    strlcpy(S.status, s, sizeof(S.status));
    UNLOCK();
    notify_display();
}

/* ===================================== OUTPUTS ====================================== */
static volatile bool s_beeping = false;

static void buzzer_raw(bool on)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, on ? 512 : 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void beep_timer_cb(TimerHandle_t t)
{
    static bool phase = false;
    if (!s_beeping) { buzzer_raw(false); phase = false; return; }
    phase = !phase;
    buzzer_raw(phase);
}

/* Decide whether the alarm buzzer should sound (alarm active, enabled, not muted) */
static void update_buzzer(void)
{
    LOCK();
    bool want = S.alarm_active && S.alarm_enabled && !S.muted;
    UNLOCK();
    if (want && !s_beeping) {
        s_beeping = true;
        xTimerStart(tmr_beep, 0);
    } else if (!want && s_beeping) {
        s_beeping = false;
        xTimerStop(tmr_beep, 0);
        buzzer_raw(false);
    }
}

static void outputs_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_LIGHT_LED) | (1ULL << PIN_FAN_LED),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(PIN_LIGHT_LED, 0);
    gpio_set_level(PIN_FAN_LED, 0);

    ledc_timer_config_t lt = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 2700,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&lt));
    ledc_channel_config_t lc = {
        .gpio_num = PIN_BUZZER,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&lc));
}

/* ====================================== DHT11 ======================================= */
static portMUX_TYPE dht_mux = portMUX_INITIALIZER_UNLOCKED;

static void dht_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_DHT,
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(PIN_DHT, 1);
}

/* Returns how long (us) the line stayed at 'level', or -1 on timeout */
static int dht_wait_while(int level, int timeout_us)
{
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(PIN_DHT) == level) {
        int dt = (int)(esp_timer_get_time() - t0);
        if (dt > timeout_us) return -1;
    }
    return (int)(esp_timer_get_time() - t0);
}

static esp_err_t dht11_read(float *t, float *h)
{
    uint8_t d[5] = {0};
    bool ok = true;

    /* Start signal: hold low >= 18 ms (RTOS sleep, not a busy wait) */
    gpio_set_level(PIN_DHT, 0);
    vTaskDelay(pdMS_TO_TICKS(20) + 1);

    /* Timing-critical 4-5 ms section */
    portENTER_CRITICAL(&dht_mux);
    gpio_set_level(PIN_DHT, 1);
    esp_rom_delay_us(30);
    if (dht_wait_while(1, 60) < 0 || dht_wait_while(0, 100) < 0 || dht_wait_while(1, 100) < 0) {
        ok = false;
    }
    for (int i = 0; ok && i < 40; i++) {
        if (dht_wait_while(0, 80) < 0) { ok = false; break; }
        int high_us = dht_wait_while(1, 100);
        if (high_us < 0) { ok = false; break; }
        d[i / 8] <<= 1;
        if (high_us > 40) d[i / 8] |= 1;
    }
    portEXIT_CRITICAL(&dht_mux);
    gpio_set_level(PIN_DHT, 1);

    if (!ok) return ESP_ERR_TIMEOUT;
    if ((uint8_t)(d[0] + d[1] + d[2] + d[3]) != d[4]) return ESP_ERR_INVALID_CRC;
    if (d[0] == 0 && d[2] == 0) return ESP_ERR_INVALID_RESPONSE;

    *h = d[0] + d[1] * 0.1f + HUM_CAL_OFFSET_PCT;
    float tc = d[2] + (d[3] & 0x7F) * 0.1f;
    if (d[3] & 0x80) tc = -tc;
    *t = tc + TEMP_CAL_OFFSET_C;
    return ESP_OK;
}


/* ================================ OLED SSD1306 128x32 =============================== */
static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t oled_dev;
static bool oled_ok = false;
static uint8_t oled_buf[1 + 128 * 4];        /* [0]=0x40 control byte + 512 px bytes */
static uint8_t *const fb = &oled_buf[1];

/* Classic 5x7 font, ASCII 0x20..0x7E */
static const uint8_t font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},{0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
    {0x7C,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7F,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08},
};

static esp_err_t oled_cmds(const uint8_t *cmds, size_t n)
{
    uint8_t buf[32];
    if (n > sizeof(buf) - 1) return ESP_ERR_INVALID_SIZE;
    buf[0] = 0x00;                            /* control byte: command stream */
    memcpy(&buf[1], cmds, n);
    return i2c_master_transmit(oled_dev, buf, n + 1, 100);
}

static void oled_init(void)
{
    i2c_master_bus_config_t bc = {
        .i2c_port = -1,
        .sda_io_num = PIN_OLED_SDA,
        .scl_io_num = PIN_OLED_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bc, &i2c_bus) != ESP_OK) { ESP_LOGE(TAG, "I2C bus init failed"); return; }

    uint16_t addr = 0;
    if (i2c_master_probe(i2c_bus, 0x3C, 50) == ESP_OK) addr = 0x3C;
    else if (i2c_master_probe(i2c_bus, 0x3D, 50) == ESP_OK) addr = 0x3D;
    if (!addr) { ESP_LOGW(TAG, "OLED not found on I2C (check SDA=D4, SCK=D5). Continuing without display."); return; }

    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(i2c_bus, &dc, &oled_dev) != ESP_OK) return;

    const uint8_t init[] = {
        0xAE, 0xD5, 0x80, 0xA8, 0x1F, 0xD3, 0x00, 0x40, 0x8D, 0x14, 0x20, 0x00,
        0xA1, 0xC8, 0xDA, 0x02, 0x81, 0x8F, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0x2E, 0xAF
    };
    oled_ok = (oled_cmds(init, sizeof(init)) == ESP_OK);
    oled_buf[0] = 0x40;                       /* control byte: data stream */
    ESP_LOGI(TAG, "OLED %s at 0x%02X", oled_ok ? "ready" : "init FAILED", addr);
}

static void oled_clear(void) { memset(fb, 0, 512); }

static void oled_text(int row, const char *s)        /* row 0..3, 21 chars per row */
{
    int x = 0;
    for (; *s && x <= 122; s++, x += 6) {
        char c = *s;
        if (c < 0x20 || c > 0x7E) c = '?';
        memcpy(&fb[row * 128 + x], font5x7[c - 0x20], 5);
    }
}

static void oled_invert_row(int row) { for (int i = 0; i < 128; i++) fb[row * 128 + i] ^= 0xFF; }

static void oled_flush(void)
{
    if (!oled_ok) return;
    const uint8_t win[] = { 0x21, 0, 127, 0x22, 0, 3 };
    if (oled_cmds(win, sizeof(win)) == ESP_OK) {
        i2c_master_transmit(oled_dev, oled_buf, sizeof(oled_buf), 200);
    }
}

/* ===================================== HELPERS ====================================== */
static void queue_send_latest(QueueHandle_t q, const void *item)
{
    if (xQueueSend(q, item, 0) != pdTRUE) {      /* full: drop oldest, keep newest */
        uint8_t junk[sizeof(sensor_msg_t)];
        xQueueReceive(q, junk, 0);
        xQueueSend(q, item, 0);
    }
}

static void post_net(net_evt_type_t type, int32_t arg)
{
    net_evt_t e = { .type = type, .arg = arg };
    xQueueSend(q_net, &e, 0);
}

static bool wifi_has_credentials(void)
{
    wifi_config_t cfg = {0};
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) return false;
    return cfg.sta.ssid[0] != 0;
}

/* ============================ T1: SENSOR READING TASK ================================ */
static void sample_timer_cb(TimerHandle_t t) { xSemaphoreGive(sem_sample); }

static void sensor_task(void *arg)
{
    uint32_t seq = 0;
    for (;;) {
        xSemaphoreTake(sem_sample, portMAX_DELAY);          /* released every SENSOR_PERIOD_MS */
        if (xEventGroupGetBits(eg_sys) & EV_OTA_ACTIVE) continue;

        sensor_msg_t m = { .seq = ++seq, .t_ms = now_ms() };
        esp_err_t err = dht11_read(&m.temp_c, &m.hum_pct);
        m.dht_ok = (err == ESP_OK);
        LOCK();
        if (m.dht_ok) { S.last = m; S.have_data = true; S.dht_fail_streak = 0; }
        else          { S.dht_fail_streak++; }
        int fails = S.dht_fail_streak;
        UNLOCK();

        if (m.dht_ok) {
            ESP_LOGI(TAG, "[T1 SENSOR] #%" PRIu32 " T=%.1fC H=%.0f%%",
                     m.seq, m.temp_c, m.hum_pct);
        } else {
            ESP_LOGW(TAG, "[T1 SENSOR] #%" PRIu32 " DHT11 read failed (%s), streak=%d",
                     m.seq, esp_err_to_name(err), fails);
        }
        queue_send_latest(q_cloud, &m);
        queue_send_latest(q_alert, &m);
        notify_display();
    }
}

/* ============================ T2: CLOUD COMMUNICATION TASK =========================== */
static void cloud_task(void *arg)
{
    sensor_msg_t m, latest = {0};
    bool have = false, pending = false;
    int64_t last_report = -CLOUD_MIN_REPORT_MS;
    char last_status[64] = "";

    for (;;) {
        if (xQueueReceive(q_cloud, &m, pdMS_TO_TICKS(2000)) == pdTRUE) {
            if (m.dht_ok) { latest = m; have = true; }
            pending = true;
#if USE_INSIGHTS_METRICS
            if (m.dht_ok) {
                esp_diag_metrics_add_float("temp", m.temp_c);
                esp_diag_metrics_add_float("hum", m.hum_pct);
            }
#endif
        }
        if (ulTaskNotifyTake(pdTRUE, 0)) {               /* cloud just (re)connected */
            pending = true;
            last_report = -CLOUD_MIN_REPORT_MS;
            ESP_LOGI(TAG, "[T2 CLOUD] Re-sync after reconnect");
        }

        EventBits_t b = xEventGroupGetBits(eg_sys);
        if (!pending || !(b & EV_CLOUD_UP) || (b & EV_OTA_ACTIVE)) continue;
        if (now_ms() - last_report < CLOUD_MIN_REPORT_MS) continue;

        char status[64];
        LOCK(); strlcpy(status, S.status, sizeof(status)); UNLOCK();

        if (have) {
            esp_rmaker_param_update(p_temp, esp_rmaker_float(latest.temp_c));
            esp_rmaker_param_update(p_hum, esp_rmaker_float(latest.hum_pct));
        }
        if (strcmp(status, last_status) != 0 || !have) {
            esp_rmaker_param_update(p_status, esp_rmaker_str(status));
            strlcpy(last_status, status, sizeof(last_status));
        }
        /* One "report" call publishes all params updated above in a single MQTT message */
        esp_rmaker_param_update_and_report(p_status, esp_rmaker_str(status));
        ESP_LOGI(TAG, "[T2 CLOUD] Reported T=%.1f H=%.0f status='%s'", latest.temp_c, latest.hum_pct, status);
        last_report = now_ms();
        pending = false;
    }
}

/* ======================== T3: PUSH NOTIFICATION / ALERT TASK ========================= */
static char pending_alert[ESP_RMAKER_MAX_ALERT_LEN];

static void send_alert(const char *msg)
{
    ESP_LOGW(TAG, "[T3 ALERT] %s", msg);
    if (xEventGroupGetBits(eg_sys) & EV_CLOUD_UP) {
        if (esp_rmaker_raise_alert(msg) == ESP_OK) {
            LOCK(); S.alerts_sent++; UNLOCK();
            pending_alert[0] = 0;
            return;
        }
    }
    strlcpy(pending_alert, msg, sizeof(pending_alert));   /* deliver when cloud is back */
    ESP_LOGW(TAG, "[T3 ALERT] Cloud offline - notification queued");
}

static void alert_task(void *arg)
{
    bool t_high = false, h_high = false, fault = false;
    int64_t last_notify = 0;
    char msg[ESP_RMAKER_MAX_ALERT_LEN];
    sensor_msg_t m, last_good = {0};

    for (;;) {
        if (xQueueReceive(q_alert, &m, pdMS_TO_TICKS(1000)) == pdTRUE) {
            /* On a failed read keep showing the last good values in status/reminders */
            if (m.dht_ok) last_good = m;
            else { m.temp_c = last_good.temp_c; m.hum_pct = last_good.hum_pct; }
            LOCK();
            float tl = S.temp_limit, hl = S.hum_limit;
            int fails = S.dht_fail_streak;
            UNLOCK();
            bool was_alarm = t_high || h_high;

            if (m.dht_ok) {
                if (fault) { fault = false; send_alert("DHT11 sensor recovered"); }
                if (!t_high && m.temp_c >= tl) {
                    t_high = true;
                    snprintf(msg, sizeof(msg), "Warning! High Temperature Detected: %.1f°C", m.temp_c);
                    send_alert(msg); last_notify = now_ms();
                } else if (t_high && m.temp_c < tl - TEMP_HYST_C) {
                    t_high = false;
                    snprintf(msg, sizeof(msg), "Temperature back to normal: %.1f°C", m.temp_c);
                    send_alert(msg);
                }
                if (!h_high && m.hum_pct >= hl) {
                    h_high = true;
                    snprintf(msg, sizeof(msg), "Warning! High Humidity Detected: %.0f%%", m.hum_pct);
                    send_alert(msg); last_notify = now_ms();
                } else if (h_high && m.hum_pct < hl - HUM_HYST_PCT) {
                    h_high = false;
                    snprintf(msg, sizeof(msg), "Humidity back to normal: %.0f%%", m.hum_pct);
                    send_alert(msg);
                }
            } else if (!fault && fails >= DHT_FAILS_FOR_ALERT) {
                fault = true;
                send_alert("Sensor fault: DHT11 not responding - check wiring");
            }
            bool alarm = t_high || h_high;

            /* Reminder while the condition persists */
            if (alarm && now_ms() - last_notify > ALERT_REPEAT_MS) {
                snprintf(msg, sizeof(msg), "Still in alarm: %.1f°C, %.0f%%", m.temp_c, m.hum_pct);
                send_alert(msg); last_notify = now_ms();
            }

            char st[64];
            if (t_high)      snprintf(st, sizeof(st), "HIGH TEMP %.1fC", m.temp_c);
            else if (h_high) snprintf(st, sizeof(st), "HIGH HUMIDITY %.0f%%", m.hum_pct);
            else if (fault)  snprintf(st, sizeof(st), "SENSOR FAULT");
            else             snprintf(st, sizeof(st), "Normal");

            LOCK();
            S.alarm_active = alarm;
            if (!alarm) S.muted = false;              /* re-arm mute for next event */
            strlcpy(S.status, st, sizeof(S.status));
            UNLOCK();

            if (alarm) xEventGroupSetBits(eg_sys, EV_ALARM);
            else       xEventGroupClearBits(eg_sys, EV_ALARM);
            if (alarm != was_alarm) update_buzzer();
            notify_display();
        }

        /* Flush a notification queued while offline */
        if (pending_alert[0] && (xEventGroupGetBits(eg_sys) & EV_CLOUD_UP)) {
            char tmp[ESP_RMAKER_MAX_ALERT_LEN];
            strlcpy(tmp, pending_alert, sizeof(tmp));
            send_alert(tmp);
        }
    }
}

/* ================== T4: CONTROL / VOICE ASSISTANT COMMAND TASK ======================= */
/* Alexa / Google commands arrive from the RainMaker cloud as parameter writes,
 * exactly like app taps. The write callback (RainMaker context) only queues them. */
static esp_err_t write_cb(const esp_rmaker_device_t *device, const esp_rmaker_param_t *param,
                          const esp_rmaker_param_val_t val, void *priv_data, esp_rmaker_write_ctx_t *ctx)
{
    int dev = (int)(intptr_t)priv_data;
    const char *pname = esp_rmaker_param_get_name(param);
    ctrl_cmd_t c = { .src = (ctx && ctx->src == ESP_RMAKER_REQ_SRC_INIT) ? SRC_INIT : SRC_CLOUD };

    if (dev == DEV_LIGHT && strcmp(pname, ESP_RMAKER_DEF_POWER_NAME) == 0)      { c.type = CMD_LIGHT; c.b = val.val.b; }
    else if (dev == DEV_FAN && strcmp(pname, ESP_RMAKER_DEF_POWER_NAME) == 0)   { c.type = CMD_FAN; c.b = val.val.b; }
    else if (dev == DEV_ALARM && strcmp(pname, ESP_RMAKER_DEF_POWER_NAME) == 0) { c.type = CMD_ALARM_ENABLE; c.b = val.val.b; }
    else if (dev == DEV_ROOM && strcmp(pname, "Temp Limit") == 0)     { c.type = CMD_TEMP_LIMIT; c.f = val.val.f; }
    else if (dev == DEV_ROOM && strcmp(pname, "Humidity Limit") == 0) { c.type = CMD_HUM_LIMIT; c.f = val.val.f; }
    else return ESP_OK;

    ESP_LOGI(TAG, "[CB] %s.%s write from %s", esp_rmaker_device_get_name(device), pname,
             c.src == SRC_INIT ? "NVS restore" : "cloud (app/Alexa/Google)");
    return (xQueueSend(q_ctrl, &c, pdMS_TO_TICKS(50)) == pdTRUE) ? ESP_OK : ESP_FAIL;
}

static void report_bool(esp_rmaker_param_t *p, bool v)
{
    if (p) esp_rmaker_param_update_and_report(p, esp_rmaker_bool(v));
}

static void control_task(void *arg)
{
    ctrl_cmd_t c;
    static const char *src_name[] = { "CLOUD(app/voice)", "BUTTON", "NVS" };
    for (;;) {
        xQueueReceive(q_ctrl, &c, portMAX_DELAY);
        LOCK();
        switch (c.type) {
        case CMD_LIGHT_TOGGLE: c.b = !S.light; S.light = c.b; break;
        case CMD_LIGHT:        S.light = c.b; break;
        case CMD_FAN:          S.fan = c.b; break;
        case CMD_ALARM_ENABLE: S.alarm_enabled = c.b; break;
        case CMD_MUTE:         S.muted = true; break;
        case CMD_TEMP_LIMIT:   S.temp_limit = c.f; break;
        case CMD_HUM_LIMIT:    S.hum_limit = c.f; break;
        }
        bool light = S.light, fan = S.fan, alarm_en = S.alarm_enabled;
        UNLOCK();

        gpio_set_level(PIN_LIGHT_LED, light);
        gpio_set_level(PIN_FAN_LED, fan);
        update_buzzer();

        switch (c.type) {
        case CMD_LIGHT: case CMD_LIGHT_TOGGLE:
            ESP_LOGI(TAG, "[T4 CTRL] Light %s (%s)", light ? "ON" : "OFF", src_name[c.src]);
            report_bool(p_light, light); break;
        case CMD_FAN:
            ESP_LOGI(TAG, "[T4 CTRL] Fan %s (%s)", fan ? "ON" : "OFF", src_name[c.src]);
            report_bool(p_fan, fan); break;
        case CMD_ALARM_ENABLE:
            ESP_LOGI(TAG, "[T4 CTRL] Alarm %s (%s)", alarm_en ? "ENABLED" : "DISABLED", src_name[c.src]);
            report_bool(p_alarm, alarm_en); break;
        case CMD_MUTE:
            ESP_LOGI(TAG, "[T4 CTRL] Alarm buzzer muted (%s)", src_name[c.src]); break;
        case CMD_TEMP_LIMIT:
            ESP_LOGI(TAG, "[T4 CTRL] Temp limit = %.1fC", c.f);
            if (p_temp_lim) { esp_rmaker_param_update_and_report(p_temp_lim, esp_rmaker_float(c.f)); }
            break;
        case CMD_HUM_LIMIT:
            ESP_LOGI(TAG, "[T4 CTRL] Humidity limit = %.0f%%", c.f);
            if (p_hum_lim) { esp_rmaker_param_update_and_report(p_hum_lim, esp_rmaker_float(c.f)); }
            break;
        }
        notify_display();
    }
}

/* ================================ T5: OTA UPDATE TASK ================================ */
static void ota_task(void *arg)
{
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "[T5 OTA] Running firmware %s (%s), built %s %s", app->version, FW_NOTE, app->date, app->time);
    int32_t id;
    for (;;) {
        xQueueReceive(q_ota, &id, portMAX_DELAY);
        switch (id) {
        case RMAKER_OTA_EVENT_STARTING:
            ESP_LOGW(TAG, "[T5 OTA] Update starting - pausing sampling & cloud reports");
            xEventGroupSetBits(eg_sys, EV_OTA_ACTIVE);
            xTimerStop(tmr_sample, 0);
            set_status("OTA updating...");
            break;
        case RMAKER_OTA_EVENT_IN_PROGRESS:
            ESP_LOGI(TAG, "[T5 OTA] Downloading...");
            break;
        case RMAKER_OTA_EVENT_SUCCESSFUL:
            ESP_LOGW(TAG, "[T5 OTA] Success - device will reboot into the new firmware");
            set_status("OTA OK - rebooting");
            break;
        case RMAKER_OTA_EVENT_FAILED:
        case RMAKER_OTA_EVENT_REJECTED:
            ESP_LOGE(TAG, "[T5 OTA] Update %s - resuming normal operation",
                     id == RMAKER_OTA_EVENT_FAILED ? "FAILED" : "REJECTED");
            xEventGroupClearBits(eg_sys, EV_OTA_ACTIVE);
            xTimerStart(tmr_sample, 0);
            set_status("OTA failed");
            break;
        default:
            ESP_LOGI(TAG, "[T5 OTA] Event %" PRIi32, id);
            break;
        }
    }
}

/* ======================= T6: CONNECTIVITY RECOVERY TASK ============================== */
static void conn_task(void *arg)
{
    uint32_t backoff_ms = 5000;
    int64_t down_since = 0;
    net_evt_t e;

    for (;;) {
        EventBits_t b = xEventGroupGetBits(eg_sys);
        TickType_t wait = (b & EV_WIFI_UP) ? pdMS_TO_TICKS(30000) : pdMS_TO_TICKS(backoff_ms);

        if (xQueueReceive(q_net, &e, wait) == pdTRUE) {
            switch (e.type) {
            case NET_GOT_IP:
                if (down_since) ESP_LOGI(TAG, "[T6 NET] Wi-Fi recovered after %lld s", (long long)((now_ms() - down_since) / 1000));
                else            ESP_LOGI(TAG, "[T6 NET] Wi-Fi connected, got IP");
                down_since = 0; backoff_ms = 5000;
                break;
            case NET_WIFI_DOWN:
                if (!down_since) down_since = now_ms();
                LOCK(); S.wifi_drops++; UNLOCK();
                ESP_LOGW(TAG, "[T6 NET] Wi-Fi lost (reason %" PRIi32 ") - auto reconnect running", e.arg);
                break;
            case NET_CLOUD_UP:
                ESP_LOGI(TAG, "[T6 NET] RainMaker MQTT handshake complete - cloud ONLINE");
                if (h_cloud) xTaskNotifyGive(h_cloud);
                break;
            case NET_CLOUD_DOWN:
                ESP_LOGW(TAG, "[T6 NET] RainMaker MQTT disconnected - client will retry");
                break;
            case NET_PROV_START:
                ESP_LOGW(TAG, "[T6 NET] Provisioning mode: open the ESP RainMaker app and scan the QR code");
                break;
            case NET_PROV_FAIL:
                ESP_LOGW(TAG, "[T6 NET] Provisioning failed/timeout - press the Wi-Fi button to retry or hold 3 s to reset");
                break;
            case NET_BTN_REHANDSHAKE:
                if (b & EV_PROVISIONING) {
                    ESP_LOGW(TAG, "[T6 NET] Button: still provisioning - finish setup in the app (hold 3 s to restart provisioning)");
                } else if (b & EV_WIFI_UP) {
                    ESP_LOGW(TAG, "[T6 NET] Button: manual re-handshake -> disconnect & reconnect Wi-Fi + MQTT");
                    esp_wifi_disconnect();       /* app_network handler reconnects immediately */
                } else {
                    ESP_LOGW(TAG, "[T6 NET] Button: immediate reconnect attempt");
                    backoff_ms = 5000;
                    esp_wifi_connect();
                }
                break;
            }
            notify_display();
            continue;
        }

        /* Timeout = watchdog tick */
        b = xEventGroupGetBits(eg_sys);
        if (b & EV_WIFI_UP) {
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) { LOCK(); S.rssi = ap.rssi; UNLOCK(); }
        } else if (!(b & EV_PROVISIONING) && wifi_has_credentials()) {
            ESP_LOGW(TAG, "[T6 NET] Still offline (%lld s) - retry, next in %" PRIu32 " s",
                     (long long)(down_since ? (now_ms() - down_since) / 1000 : 0), (uint32_t)(backoff_ms * 2 / 1000));
            esp_wifi_connect();
            backoff_ms = (backoff_ms * 2 > 60000) ? 60000 : backoff_ms * 2;
        }
        notify_display();
    }
}

/* ================================ T7: DISPLAY TASK =================================== */
static void display_task(void *arg)
{
    char l[4][80];
    uint32_t tick = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        tick++;
        LOCK(); app_state_t s = S; UNLOCK();
        EventBits_t b = xEventGroupGetBits(eg_sys);

        if (s.have_data) snprintf(l[0], sizeof(l[0]), "T %4.1fC  H %3.0f%%", s.last.temp_c, s.last.hum_pct);
        else             snprintf(l[0], sizeof(l[0]), "T --.-C  H --%%");

        snprintf(l[1], sizeof(l[1]), "Lim T%2.0fC H%2.0f%% %s", s.temp_limit, s.hum_limit, s.alarm_enabled ? "A" : "-");
        if (b & EV_PROVISIONING)      snprintf(l[2], sizeof(l[2]), "SETUP: RainMaker app");
        else if (!(b & EV_WIFI_UP))   snprintf(l[2], sizeof(l[2]), "WiFi %s reconnect", (tick & 1) ? "*" : " ");
        else if (!(b & EV_CLOUD_UP))  snprintf(l[2], sizeof(l[2]), "WiFi OK Cloud...");
        else                          snprintf(l[2], sizeof(l[2]), "Online %ddBm L%c F%c", s.rssi, s.light ? '1' : '0', s.fan ? '1' : '0');

        if (b & EV_OTA_ACTIVE)        snprintf(l[3], sizeof(l[3]), "OTA in progress...");
        else if (s.alarm_active)      snprintf(l[3], sizeof(l[3]), "!%s%s", s.status, s.muted ? " M" : "");
        else                          snprintf(l[3], sizeof(l[3]), "%s", s.status);

        oled_clear();
        for (int i = 0; i < 4; i++) oled_text(i, l[i]);
        if (s.alarm_active && (tick & 1)) oled_invert_row(3);   /* blink alarm line */
        oled_flush();
    }
}

/* ================================== EVENT HANDLER ==================================== */
/* Runs in the default event-loop task: only sets bits / posts to queues (never blocks) */
static void sys_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(eg_sys, EV_WIFI_UP | EV_CLOUD_UP);
        post_net(NET_WIFI_DOWN, d ? d->reason : 0);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(eg_sys, EV_WIFI_UP);
        xEventGroupClearBits(eg_sys, EV_PROVISIONING);
        post_net(NET_GOT_IP, 0);
    } else if (base == RMAKER_COMMON_EVENT) {
        if (id == RMAKER_MQTT_EVENT_CONNECTED) {
            xEventGroupSetBits(eg_sys, EV_CLOUD_UP);
            post_net(NET_CLOUD_UP, 0);
        } else if (id == RMAKER_MQTT_EVENT_DISCONNECTED) {
            xEventGroupClearBits(eg_sys, EV_CLOUD_UP);
            post_net(NET_CLOUD_DOWN, 0);
        } else if (id == RMAKER_EVENT_REBOOT) {
            ESP_LOGW(TAG, "Rebooting on cloud/button request");
        } else if (id == RMAKER_EVENT_WIFI_RESET) {
            ESP_LOGW(TAG, "Wi-Fi credentials erased - will re-provision after reboot");
        } else if (id == RMAKER_EVENT_FACTORY_RESET) {
            ESP_LOGW(TAG, "Factory reset - node unlinked from user");
        }
    } else if (base == RMAKER_EVENT) {
        if (id == RMAKER_EVENT_INIT_DONE)                 ESP_LOGI(TAG, "RainMaker initialised");
        else if (id == RMAKER_EVENT_CLAIM_STARTED)        ESP_LOGI(TAG, "RainMaker claiming started");
        else if (id == RMAKER_EVENT_CLAIM_SUCCESSFUL)     ESP_LOGI(TAG, "RainMaker claiming successful");
        else if (id == RMAKER_EVENT_CLAIM_FAILED)         ESP_LOGE(TAG, "RainMaker claiming FAILED");
        else if (id == RMAKER_EVENT_USER_NODE_MAPPING_DONE) ESP_LOGI(TAG, "Node linked to your RainMaker account");
    } else if (base == APP_NETWORK_EVENT) {
        if (id == APP_NETWORK_EVENT_QR_DISPLAY) {
            xEventGroupSetBits(eg_sys, EV_PROVISIONING);
            ESP_LOGI(TAG, "Provisioning QR payload: %s", (char *)data);
            post_net(NET_PROV_START, 0);
        } else if (id == APP_NETWORK_EVENT_PROV_TIMEOUT || id == APP_NETWORK_EVENT_PROV_CRED_MISMATCH) {
            post_net(NET_PROV_FAIL, id);
        }
    } else if (base == RMAKER_OTA_EVENT) {
        xQueueSend(q_ota, &id, 0);
    }
}

/* ===================================== BUTTONS ====================================== */
static void btn_wifi_click_cb(void *btn, void *usr) { post_net(NET_BTN_REHANDSHAKE, 0); }

static void btn_boot_click_cb(void *btn, void *usr)
{
    ctrl_cmd_t c = { .type = CMD_MUTE, .src = SRC_BUTTON };
    xQueueSend(q_ctrl, &c, 0);
}

static void btn_boot_double_cb(void *btn, void *usr)
{
    ctrl_cmd_t c = { .type = CMD_LIGHT_TOGGLE, .src = SRC_BUTTON };
    xQueueSend(q_ctrl, &c, 0);
}

static void buttons_init(void)
{
    /* Wi-Fi button on D6 to GND: click = re-handshake, hold 3 s = Wi-Fi reset, 10 s = factory reset */
    button_handle_t b1 = app_reset_button_create(PIN_BTN_WIFI, 0);
    if (b1) {
        app_reset_button_register(b1, WIFI_RESET_HOLD_S, FACTORY_RESET_HOLD_S);
        iot_button_register_cb(b1, BUTTON_SINGLE_CLICK, NULL, btn_wifi_click_cb, NULL);
    } else {
        ESP_LOGE(TAG, "Wi-Fi button init failed");
    }
    /* On-board BOOT button: click = mute alarm, double-click = toggle light */
    button_handle_t b2 = app_reset_button_create(PIN_BTN_BOOT, 0);
    if (b2) {
        iot_button_register_cb(b2, BUTTON_SINGLE_CLICK, NULL, btn_boot_click_cb, NULL);
        iot_button_register_cb(b2, BUTTON_DOUBLE_CLICK, NULL, btn_boot_double_cb, NULL);
    }
}

/* ================================= RAINMAKER MODEL =================================== */
static void rainmaker_model_init(esp_rmaker_node_t *node)
{
    /* Room sensor (temperature-sensor type => supported by Alexa "what's the temperature") */
    dev_room = esp_rmaker_temp_sensor_device_create("Room", (void *)(intptr_t)DEV_ROOM, 0.0f);
    p_temp = esp_rmaker_device_get_param_by_type(dev_room, ESP_RMAKER_PARAM_TEMPERATURE);

    p_hum = esp_rmaker_param_create("Humidity", "custom.param.humidity", esp_rmaker_float(0),
                                    PROP_FLAG_READ | PROP_FLAG_TIME_SERIES);
    esp_rmaker_param_add_ui_type(p_hum, ESP_RMAKER_UI_TEXT);
    esp_rmaker_device_add_param(dev_room, p_hum);


    p_status = esp_rmaker_param_create("Status", "custom.param.status", esp_rmaker_str("Starting"), PROP_FLAG_READ);
    esp_rmaker_param_add_ui_type(p_status, ESP_RMAKER_UI_TEXT);
    esp_rmaker_device_add_param(dev_room, p_status);

    p_temp_lim = esp_rmaker_param_create("Temp Limit", "custom.param.temp-limit", esp_rmaker_float(DEFAULT_TEMP_LIMIT_C),
                                         PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
    esp_rmaker_param_add_ui_type(p_temp_lim, ESP_RMAKER_UI_SLIDER);
    esp_rmaker_param_add_bounds(p_temp_lim, esp_rmaker_float(20), esp_rmaker_float(60), esp_rmaker_float(0.5));
    esp_rmaker_device_add_param(dev_room, p_temp_lim);

    p_hum_lim = esp_rmaker_param_create("Humidity Limit", "custom.param.hum-limit", esp_rmaker_float(DEFAULT_HUM_LIMIT_PCT),
                                        PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
    esp_rmaker_param_add_ui_type(p_hum_lim, ESP_RMAKER_UI_SLIDER);
    esp_rmaker_param_add_bounds(p_hum_lim, esp_rmaker_float(30), esp_rmaker_float(95), esp_rmaker_float(1));
    esp_rmaker_device_add_param(dev_room, p_hum_lim);

    esp_rmaker_device_add_cb(dev_room, write_cb, NULL);
    esp_rmaker_node_add_device(node, dev_room);

    /* Light (lightbulb type => "Alexa/Hey Google, turn on the light") */
    dev_light = esp_rmaker_lightbulb_device_create("Light", (void *)(intptr_t)DEV_LIGHT, false);
    p_light = esp_rmaker_device_get_param_by_type(dev_light, ESP_RMAKER_PARAM_POWER);
    esp_rmaker_device_add_cb(dev_light, write_cb, NULL);
    esp_rmaker_node_add_device(node, dev_light);

    /* Fan (fan type => "Hey Google, turn on the fan") */
    dev_fan = esp_rmaker_fan_device_create("Fan", (void *)(intptr_t)DEV_FAN, false);
    p_fan = esp_rmaker_device_get_param_by_type(dev_fan, ESP_RMAKER_PARAM_POWER);
    esp_rmaker_device_add_cb(dev_fan, write_cb, NULL);
    esp_rmaker_node_add_device(node, dev_fan);

    /* Alarm (switch type => "Alexa, turn off the alarm") */
    dev_alarm = esp_rmaker_switch_device_create("Alarm", (void *)(intptr_t)DEV_ALARM, true);
    p_alarm = esp_rmaker_device_get_param_by_type(dev_alarm, ESP_RMAKER_PARAM_POWER);
    esp_rmaker_device_add_cb(dev_alarm, write_cb, NULL);
    esp_rmaker_node_add_device(node, dev_alarm);
}

/* ===================================== APP MAIN ===================================== */
void app_main(void)
{
    ESP_LOGI(TAG, "==== EGB4143 Smart Environmental Data Logger (%s) ====", FW_NOTE);

    /* NVS (Wi-Fi credentials, RainMaker keys, persisted params) */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Shared state & RTOS objects */
    S = (app_state_t){ .alarm_enabled = true, .temp_limit = DEFAULT_TEMP_LIMIT_C,
                       .hum_limit = DEFAULT_HUM_LIMIT_PCT };
    strlcpy(S.status, "Starting", sizeof(S.status));
    eg_sys     = xEventGroupCreate();
    state_mtx  = xSemaphoreCreateMutex();
    sem_sample = xSemaphoreCreateBinary();
    q_cloud    = xQueueCreate(5, sizeof(sensor_msg_t));
    q_alert    = xQueueCreate(5, sizeof(sensor_msg_t));
    q_ctrl     = xQueueCreate(10, sizeof(ctrl_cmd_t));
    q_net      = xQueueCreate(10, sizeof(net_evt_t));
    q_ota      = xQueueCreate(5, sizeof(int32_t));
    tmr_sample = xTimerCreate("sample", pdMS_TO_TICKS(SENSOR_PERIOD_MS), pdTRUE, NULL, sample_timer_cb);
    tmr_beep   = xTimerCreate("beep", pdMS_TO_TICKS(300), pdTRUE, NULL, beep_timer_cb);
    configASSERT(eg_sys && state_mtx && sem_sample && q_cloud && q_alert && q_ctrl && q_net && q_ota && tmr_sample && tmr_beep);

    /* Hardware */
    outputs_init();
    dht_init();
    oled_init();
    oled_clear();
    oled_text(0, "EGB4143 Env Logger");
    oled_text(1, FW_NOTE);
    oled_text(2, "Mario 22007680");
    oled_text(3, "Booting...");
    oled_flush();
    buzzer_raw(true); vTaskDelay(pdMS_TO_TICKS(80)); buzzer_raw(false);   /* boot chirp */

    /* Events (create loop first; app_network_init tolerates an existing loop) */
    esp_err_t le = esp_event_loop_create_default();
    if (le != ESP_OK && le != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(le);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, sys_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, sys_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(RMAKER_EVENT, ESP_EVENT_ANY_ID, sys_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(RMAKER_COMMON_EVENT, ESP_EVENT_ANY_ID, sys_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(APP_NETWORK_EVENT, ESP_EVENT_ANY_ID, sys_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(RMAKER_OTA_EVENT, ESP_EVENT_ANY_ID, sys_event_handler, NULL));

    /* Wi-Fi + provisioning helper (must be before esp_rmaker_node_init) */
    app_network_init();

    esp_rmaker_config_t rcfg = { .enable_time_sync = false };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&rcfg, "EGB4143 Env Logger", "Environmental Data Logger");
    if (!node) {
        ESP_LOGE(TAG, "RainMaker node init failed - check partition table / sdkconfig. Restarting in 5 s");
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_restart();
    }
    rainmaker_model_init(node);

    esp_rmaker_ota_enable_default();          /* OTA from RainMaker dashboard */
    esp_rmaker_timezone_service_enable();
    esp_rmaker_schedule_enable();             /* schedules for Light/Fan in the app */
    esp_rmaker_system_serv_config_t sys_cfg = {
        .flags = SYSTEM_SERV_FLAGS_ALL, .reboot_seconds = 2, .reset_seconds = 2, .reset_reboot_seconds = 2,
    };
    esp_rmaker_system_service_enable(&sys_cfg);

    app_insights_enable();                    /* ESP Insights (needs CONFIG_ESP_INSIGHTS_ENABLED) */
#if USE_INSIGHTS_METRICS
    esp_diag_metrics_register("Env", "temp", "Temperature (C)", "sensors.env", ESP_DIAG_DATA_TYPE_FLOAT);
    esp_diag_metrics_register("Env", "hum", "Humidity (%)", "sensors.env", ESP_DIAG_DATA_TYPE_FLOAT);
#endif

    buttons_init();

    /* Tasks (priority: alert > sensor = control > cloud = conn > display > ota) */
    xTaskCreate(alert_task,   "T3_alert",   4096, NULL, 6, NULL);
    xTaskCreate(sensor_task,  "T1_sensor",  3072, NULL, 5, NULL);
    xTaskCreate(control_task, "T4_control", 3584, NULL, 5, NULL);
    xTaskCreate(cloud_task,   "T2_cloud",   4096, NULL, 4, &h_cloud);
    xTaskCreate(conn_task,    "T6_conn",    3584, NULL, 4, NULL);
    xTaskCreate(display_task, "T7_display", 3072, NULL, 3, &h_display);
    xTaskCreate(ota_task,     "T5_ota",     3072, NULL, 2, NULL);
    xTimerStart(tmr_sample, 0);

    ESP_ERROR_CHECK(esp_rmaker_start());

    /* Starts provisioning (first boot / after Wi-Fi reset) or connects with saved credentials.
     * With CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION=y this returns immediately, so a
     * missing hotspot after a power cut never blocks the application. */
    err = app_network_start(POP_TYPE_RANDOM);
    if (err == ESP_ERR_NO_MEM) {              /* no random PoP stored yet -> use MAC-based PoP */
        ESP_LOGW(TAG, "Random PoP unavailable, falling back to MAC-based PoP");
        err = app_network_start(POP_TYPE_MAC);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "app_network_start failed (%s) - restarting in 5 s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_restart();
    }
    if (!wifi_has_credentials()) set_status("Setup via app");
    ESP_LOGI(TAG, "app_main done - all work continues in FreeRTOS tasks");
}
