/* The ESP32-S3 gateway: ESP-IDF around ../../app/gateway.c, which does the
 * work and is tested on the Mac. This file only gives it a UART to the
 * CC1312, NVS, the clock, WiFi, MQTT and the setup page's HTTP server
 * (docs/PLAN.md 4.2, 3.9).
 *
 * One task owns the gateway; the MQTT and HTTP tasks hand it their work
 * through a queue, as the gateway is not thread-safe. */
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "bootloader_random.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "gateway.h"
#include "logbook.h"
#include "netcfg.h"
#include "web.h"

static const char *TAG = "tado";

#define CC1312_UART      UART_NUM_1
#define CC1312_BAUD      460800
#define NVS_NAMESPACE    "tado"
/* Before this the clock is not set (2025-01-01): no time answers. */
#define CLOCK_SET_AFTER  1735689600

/* --- the log ---------------------------------------------------------------- */

/* The gateway's recent lines for the page and diagnostics (logbook.h, in
 * PSRAM), and the last few in RTC memory, which a restart other than a power
 * cut keeps (the reset button too): after a crash they show again, marked as from before it. */
#define LOGBOOK_BYTES (64 * 1024)
#define RTC_LOG_MAGIC 0x4c6f6b61u /* "Loka" */
static struct logbook logbook;
static SemaphoreHandle_t log_lock;
static RTC_NOINIT_ATTR struct {
    uint32_t magic, len;
    char text[3072];
} rtc_log;

static void log_stamp(char *out, size_t cap)
{
    time_t t = time(NULL);
    struct tm tm;
    if (t > CLOCK_SET_AFTER && localtime_r(&t, &tm))
        strftime(out, cap, "%m-%d %H:%M:%S", &tm);
    else
        snprintf(out, cap, "+%llus", (unsigned long long)(esp_timer_get_time() / 1000000));
}

/* To the console (at its level), the logbook and the RTC copy. Any task
 * with a few KB of stack: not the default event loop's (2.3 KB), whose WiFi
 * events the gateway task logs instead (watch_wifi). */
static void log_at(esp_log_level_t level, const char *line)
{
    ESP_LOG_LEVEL(level, TAG, "%s", line);
    if (!log_lock)
        return;
    char stamp[24], kept[256];
    log_stamp(stamp, sizeof stamp);
    int n = snprintf(kept, sizeof kept, "%s %s\n", stamp, line);
    if (n >= (int)sizeof kept) /* cut short: still a whole line */
        kept[sizeof kept - 2] = '\n', n = sizeof kept - 1;
    xSemaphoreTake(log_lock, portMAX_DELAY);
    logbook_add(&logbook, stamp, line);
    if (rtc_log.len + (size_t)n > sizeof rtc_log.text) { /* keep the newest: drop from the front */
        size_t cut = rtc_log.len + (size_t)n - sizeof rtc_log.text;
        memmove(rtc_log.text, rtc_log.text + cut, rtc_log.len - cut);
        rtc_log.len -= cut;
    }
    memcpy(rtc_log.text + rtc_log.len, kept, (size_t)n); /* no NUL: its length says where it ends */
    rtc_log.len += (uint32_t)n;
    xSemaphoreGive(log_lock);
}

static void log_line(const char *line) { log_at(ESP_LOG_INFO, line); }

static void log_f(esp_log_level_t level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_f(esp_log_level_t level, const char *fmt, ...)
{
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_at(level, line);
}

/* The RTC copy as the last start left it: not what RAM holds after the power
 * was off (random), but kept over a press of the reset button, which this
 * chip reports as a power-on as well. */
static bool rtc_log_intact(void)
{
    if (rtc_log.magic != RTC_LOG_MAGIC || rtc_log.len > sizeof rtc_log.text)
        return false;
    for (size_t i = 0; i < rtc_log.len; i++)
        if ((unsigned char)rtc_log.text[i] < 0x20 && rtc_log.text[i] != '\n')
            return false;
    return rtc_log.len == 0 || rtc_log.text[rtc_log.len - 1] == '\n';
}

/* At start: the logbook, and what the RTC copy kept from before a restart. */
static void log_start(void)
{
    size_t size = LOGBOOK_BYTES;
    char *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!buf) /* no PSRAM: a short one */
        buf = heap_caps_malloc(size = 8 * 1024, MALLOC_CAP_INTERNAL);
    logbook_init(&logbook, buf, buf ? size : 0);
    bool kept = rtc_log_intact();
    if (kept) {
        char line[256];
        size_t a = 0;
        for (size_t i = 0; i < rtc_log.len; i++)
            if (rtc_log.text[i] == '\n') {
                size_t n = i - a < sizeof line - 1 ? i - a : sizeof line - 1;
                memcpy(line, rtc_log.text + a, n);
                line[n] = '\0';
                logbook_add(&logbook, "before the restart:", line);
                a = i + 1;
            }
    }
    if (!kept) /* else kept on: a second restart still shows what led to the first */
        rtc_log.len = 0;
    rtc_log.magic = RTC_LOG_MAGIC;
    log_lock = xSemaphoreCreateMutex();
}

/* --- NVS -------------------------------------------------------------------- */

static nvs_handle_t nvs;

/* Stops here rather than run with an identity the devices do not know. */
static void __attribute__((noreturn)) halt(const char *why)
{
    log_f(ESP_LOG_ERROR, "%s; not starting", why);
    for (;;)
        vTaskDelay(portMAX_DELAY);
}

static bool nvs_ok(esp_err_t err, const char *what)
{
    if (err != ESP_OK)
        log_f(ESP_LOG_ERROR, "nvs %s: %s", what, esp_err_to_name(err));
    return err == ESP_OK;
}

/* A set, then the commit that makes it last. */
static bool save(esp_err_t set, const char *what)
{
    return nvs_ok(set, what) && nvs_ok(nvs_commit(nvs), "commit");
}

static bool load_identity(struct gateway_identity *id)
{
    size_t eui_len = sizeof id->coordinator, key_len = sizeof id->network_key;
    esp_err_t eui = nvs_get_blob(nvs, "eui", id->coordinator, &eui_len);
    esp_err_t key = nvs_get_blob(nvs, "key", id->network_key, &key_len);
    if (eui == ESP_ERR_NVS_NOT_FOUND && key == ESP_ERR_NVS_NOT_FOUND)
        return false;
    if (eui != ESP_OK || key != ESP_OK || eui_len != 8 || key_len != 16) {
        /* Never mint a new key over a damaged one: joined devices need it. */
        halt("the identity in NVS is incomplete");
    }
    /* Left as they are when missing: no floor stops the gateway (gateway.c). */
    id->channel_khz = GATEWAY_CHANNEL_KHZ;
    nvs_get_u32(nvs, "floor", &id->counter_floor);
    nvs_get_u32(nvs, "channel", &id->channel_khz);
    if (nvs_get_u32(nvs, "home", &id->home_id) != ESP_OK || id->home_id == 0) {
        /* The devices know their home by its id: a new one would orphan them. */
        halt("no home id in NVS");
    }
    return true;
}

/* Rooms and devices: a bad copy loses the rooms, not the devices' key. */
static void load_install(struct install *in)
{
    static uint8_t blob[INSTALL_MAX_SCHEDULES_BLOB]; /* off the main task's small stack; fits both */
    _Static_assert(INSTALL_MAX_SCHEDULES_BLOB >= INSTALL_MAX_BLOB, "the load buffer fits both blobs");
    size_t len = sizeof blob;
    esp_err_t err = nvs_get_blob(nvs, "inst", blob, &len);
    if (err == ESP_OK && !install_decode(blob, len, in))
        log_at(ESP_LOG_ERROR, "the rooms in NVS are damaged: starting without rooms and devices");
    else if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND)
        nvs_ok(err, "inst");
    /* The schedules, into those rooms: a room without one heats to its setpoint. */
    len = sizeof blob;
    err = nvs_get_blob(nvs, "sched", blob, &len);
    if (err == ESP_OK && !install_decode_schedules(blob, len, in))
        log_at(ESP_LOG_ERROR, "the schedules in NVS are damaged: the rooms without one heat to their setpoint");
    else if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND)
        nvs_ok(err, "sched");
}

static void save_identity(const struct gateway_identity *id)
{
    bool ok = nvs_ok(nvs_set_blob(nvs, "eui", id->coordinator, 8), "eui") &&
              nvs_ok(nvs_set_blob(nvs, "key", id->network_key, 16), "key") &&
              nvs_ok(nvs_set_u32(nvs, "floor", id->counter_floor), "floor") &&
              nvs_ok(nvs_set_u32(nvs, "channel", id->channel_khz), "channel") &&
              save(nvs_set_u32(nvs, "home", id->home_id), "home");
    if (!ok)
        halt("could not save a new identity");
}

/* --- the network settings ---------------------------------------------------- */

/* WiFi, MQTT and the page's password (netcfg.h): from NVS where the setup page
 * saved them, else what the build carries (sdkconfig.secrets), so a gateway
 * built with them runs on as before. Never logged or shown. */
static struct netcfg net;
static const char *const NET_KEYS[] = {"net_ssid", "net_wpass", "net_uri", "net_user", "net_mpass", "net_web"};

static char *net_field(size_t i)
{
    char *f[] = {net.ssid, net.wifi_pass, net.mqtt_uri, net.mqtt_user, net.mqtt_pass, net.web_pass};
    return f[i];
}
static size_t net_cap(size_t i)
{
    size_t c[] = {sizeof net.ssid, sizeof net.wifi_pass, sizeof net.mqtt_uri, sizeof net.mqtt_user, sizeof net.mqtt_pass,
                  sizeof net.web_pass};
    return c[i];
}

/* True when any came from NVS. */
static bool load_netcfg(void)
{
    const char *built[] = {CONFIG_TADO_WIFI_SSID,     CONFIG_TADO_WIFI_PASSWORD, CONFIG_TADO_MQTT_URI,
                           CONFIG_TADO_MQTT_USERNAME, CONFIG_TADO_MQTT_PASSWORD, CONFIG_TADO_WEB_PASSWORD};
    bool stored = false;
    for (size_t i = 0; i < 6; i++) {
        size_t len = net_cap(i);
        if (nvs_get_str(nvs, NET_KEYS[i], net_field(i), &len) == ESP_OK)
            stored = true;
        else
            snprintf(net_field(i), net_cap(i), "%s", built[i]);
    }
    return stored;
}

/* Setup mode: an open access point with the setup page alone. For a gateway
 * that has no WiFi name at all, or after its button was held (setup_request,
 * kept over the restart in RTC memory). */
#define SETUP_REQUEST_MAGIC 0x53657475u /* "Setu" */
static RTC_NOINIT_ATTR uint32_t setup_request;
static bool setup_mode;

/* --- the gateway's platform ------------------------------------------------- */

static struct gateway gw;
static esp_mqtt_client_handle_t mqtt;
static atomic_bool mqtt_up;
static atomic_bool wifi_up;
static atomic_bool wifi_ever_up; /* since this start */
static atomic_bool mqtt_failing; /* a failed connect already logged since the last connect */

static void gw_log(void *ctx, const char *line)
{
    (void)ctx;
    log_line(line);
}

static void gw_rng(void *ctx, uint8_t *out, size_t n)
{
    (void)ctx;
    esp_fill_random(out, n); /* a true RNG while WiFi runs (and see app_main) */
}

static uint32_t gw_unix(void *ctx)
{
    (void)ctx;
    time_t t = time(NULL);
    return t > CLOCK_SET_AFTER ? (uint32_t)t : 0;
}

static void gw_publish(void *ctx, const char *topic, const char *payload, bool retain);

/* A line for the console and the gateway's MQTT log, as notice() in gateway.c. */
static void esp_notice(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void esp_notice(const char *fmt, ...)
{
    char line[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    gw_log(NULL, line);
    gw_publish(NULL, HA_LOG_TOPIC, line, false);
}

static void gw_publish(void *ctx, const char *topic, const char *payload, bool retain)
{
    (void)ctx;
    /* Queued, not sent from this task: a slow broker must not hold up the
     * devices' answers (time has to go within 5 s). */
    if (atomic_load(&mqtt_up))
        esp_mqtt_client_enqueue(mqtt, topic, payload, 0, retain ? 1 : 0, retain, true);
}

static bool gw_save_floor(void *ctx, uint32_t floor)
{
    (void)ctx;
    return save(nvs_set_u32(nvs, "floor", floor), "floor");
}

static void gw_save_channel(void *ctx, uint32_t khz)
{
    (void)ctx;
    save(nvs_set_u32(nvs, "channel", khz), "channel");
}

static void gw_save_schedules(void *ctx, const uint8_t *blob, size_t len)
{
    (void)ctx;
    save(nvs_set_blob(nvs, "sched", blob, len), "sched");
}

/* The observers of driven rooms' measures, as the session lists them: a
 * blob of whole records, none when the list is empty. */
static bool gw_save_observers(void *ctx, const struct session_observer_saved *list, size_t n)
{
    (void)ctx;
    if (n)
        return save(nvs_set_blob(nvs, "obs", list, n * sizeof *list), "obs");
    esp_err_t err = nvs_erase_key(nvs, "obs");
    return err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && nvs_commit(nvs) == ESP_OK);
}

static void restore_observers(void)
{
    static struct session_observer_saved list[INSTALL_MAX_ROOMS * SESSION_MAX_OBSERVERS];
    size_t len = sizeof list;
    if (nvs_get_blob(nvs, "obs", list, &len) == ESP_OK && len % sizeof list[0] == 0)
        gateway_restore_observers(&gw, list, len / sizeof list[0]);
}

static void gw_save_install(void *ctx, const uint8_t *blob, size_t len)
{
    (void)ctx;
    save(nvs_set_blob(nvs, "inst", blob, len), "inst");
}

static void link_write(void *ctx, const uint8_t *bytes, size_t len)
{
    (void)ctx;
    uart_write_bytes(CC1312_UART, bytes, len);
}

/* Waits for the first byte only, then takes what else is buffered. */
static size_t link_read(void *ctx, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
    (void)ctx;
    /* Every wait on the CC1312 reads here, a TX it answers busy for 8 s too:
     * a task still waiting on it is not stuck. */
    esp_task_wdt_reset();
    int n = uart_read_bytes(CC1312_UART, buf, 1, pdMS_TO_TICKS(timeout_ms));
    if (n <= 0)
        return 0;
    size_t more = 0;
    uart_get_buffered_data_len(CC1312_UART, &more);
    if (more > cap - 1)
        more = cap - 1;
    if (more) {
        int m = uart_read_bytes(CC1312_UART, buf + 1, more, 0);
        if (m > 0)
            n += m;
    }
    return (size_t)n;
}

static uint32_t link_now(void *ctx)
{
    (void)ctx;
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* --- the CC1312 ------------------------------------------------------------- */

/* Pulls nRST low for 10 ms; the gateway's reset_radio too. */
static void cc1312_reset(void *ctx)
{
    (void)ctx;
    gpio_set_level(CONFIG_TADO_CC1312_RESET_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(CONFIG_TADO_CC1312_RESET_GPIO, 1);
}

/* Only the ESP restarted (an update, esp_restart, a crash, a watchdog): the
 * CC1312 kept running and kept the devices joined; it gets CONFIG again,
 * which it takes while running. */
static bool esp_restarted_alone(esp_reset_reason_t r)
{
    return r == ESP_RST_SW || r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT ||
           r == ESP_RST_WDT;
}

static void cc1312_init(void)
{
    const uart_config_t uart = {
        .baud_rate = CC1312_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    /* Its interrupt in IRAM (CONFIG_UART_ISR_IN_IRAM): it keeps taking the
     * CC1312's bytes while a flash write (NVS, an update) stops the cache. */
    ESP_ERROR_CHECK(uart_driver_install(CC1312_UART, 4096, 0, 0, NULL, ESP_INTR_FLAG_IRAM));
    ESP_ERROR_CHECK(uart_param_config(CC1312_UART, &uart));
    ESP_ERROR_CHECK(uart_set_pin(CC1312_UART, CONFIG_TADO_CC1312_TX_GPIO, CONFIG_TADO_CC1312_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    /* nRST: open drain, only ever pulled low or released (docs/WIRING.md). */
    const gpio_config_t reset = {
        .pin_bit_mask = 1ull << CONFIG_TADO_CC1312_RESET_GPIO,
        .mode = GPIO_MODE_OUTPUT_OD,
    };
    ESP_ERROR_CHECK(gpio_set_level(CONFIG_TADO_CC1312_RESET_GPIO, 1));
    ESP_ERROR_CHECK(gpio_config(&reset));
    /* Otherwise start it from reset, so its state is known; the gateway
     * configures it, and resets it again if it stays silent. */
    if (!esp_restarted_alone(esp_reset_reason()))
        cc1312_reset(NULL);
}

/* --- MQTT and its messages to the gateway task ------------------------------ */

enum command_kind { COMMAND_ANNOUNCE, COMMAND_MESSAGE, COMMAND_WEB, COMMAND_RESTART };

struct command {
    enum command_kind kind;
    char topic[INSTALL_TOPIC_MAX + sizeof "/availability"]; /* a room's sensor topic is the longest */
    /* The longest is a room's week (schedule/set); a setpoint is short but
     * may come as Python prints floats, "20.200000000000003". */
    char payload[SCHEDULE_TEXT_MAX];
    size_t len;
    bool retained;
};

static QueueHandle_t commands;

/* Zigbee2MQTT's device list, scanned as it comes in pieces on the MQTT task
 * (z2m.h); a whole one is handed to the gateway task under the lock. */
static struct z2m_scan z2m_scanning, z2m_found;
static bool z2m_in_list;
static atomic_bool z2m_ready;
static SemaphoreHandle_t z2m_lock;

static void on_z2m_piece(esp_mqtt_event_handle_t ev)
{
    if (ev->current_data_offset == 0) /* a new message: its topic says whether it is the list */
        z2m_in_list = ev->topic_len == (int)strlen(Z2M_DEVICES) && memcmp(ev->topic, Z2M_DEVICES, (size_t)ev->topic_len) == 0;
    if (!z2m_in_list)
        return;
    if (ev->current_data_offset == 0)
        z2m_scan_start(&z2m_scanning);
    z2m_scan_feed(&z2m_scanning, ev->data, (size_t)ev->data_len);
    if (ev->current_data_offset + ev->data_len >= ev->total_data_len) {
        z2m_in_list = false;
        xSemaphoreTake(z2m_lock, portMAX_DELAY);
        z2m_found = z2m_scanning;
        xSemaphoreGive(z2m_lock);
        atomic_store(&z2m_ready, true);
    }
}

static void on_mqtt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg, (void)base;
    esp_mqtt_event_handle_t ev = data;
    static struct command c; /* about 1 KB, off the MQTT task's stack; only that task runs this */
    memset(&c, 0, sizeof c);
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        log_line("mqtt connected");
        atomic_store(&mqtt_failing, false);
        atomic_store(&mqtt_up, true);
        esp_mqtt_client_subscribe(mqtt, HA_PAIR_TOPIC, 1);
        esp_mqtt_client_subscribe(mqtt, HA_ZONE_COMMANDS, 1);
        esp_mqtt_client_subscribe(mqtt, HA_DEVICE_COMMANDS, 1);
        esp_mqtt_client_subscribe(mqtt, HA_HOME_SET_TOPIC, 1);
        esp_mqtt_client_subscribe(mqtt, Z2M_DEVICES, 0); /* retained: it comes at once */
        c.kind = COMMAND_ANNOUNCE;
        xQueueSend(commands, &c, 0);
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (atomic_exchange(&mqtt_up, false)) /* a drop, not each failed retry */
            log_at(ESP_LOG_WARN, "mqtt disconnected");
        else if (!atomic_exchange(&mqtt_failing, true)) /* the first failed try since the last connect */
            log_at(ESP_LOG_WARN, "mqtt: cannot reach the broker, trying again every 10 s");
        break;
    case MQTT_EVENT_ERROR:
        if (ev->error_handle && !atomic_load(&mqtt_up) && !atomic_load(&mqtt_failing))
            log_f(ESP_LOG_WARN, "mqtt: connect failed (error type %d, broker answer %d)", (int)ev->error_handle->error_type,
                  (int)ev->error_handle->connect_return_code);
        break;
    case MQTT_EVENT_DATA:
        on_z2m_piece(ev);
        if (z2m_in_list || (ev->topic_len > 0 && (size_t)ev->topic_len == strlen(Z2M_DEVICES) &&
                            memcmp(ev->topic, Z2M_DEVICES, (size_t)ev->topic_len) == 0))
            break; /* the list, or a later piece of it: not a command */
        /* Whole messages only, never the first part of a longer one. */
        if (ev->topic_len <= 0 || (size_t)ev->topic_len >= sizeof c.topic || ev->data_len != ev->total_data_len ||
            ev->current_data_offset != 0 || (size_t)ev->data_len > sizeof c.payload)
            break;
        /* A sensor's reading (a room's temperature topic, not under tado/)
         * gives way to the gateway's commands when the queue fills: another
         * comes within the hour, a lost setpoint does not. */
        if (!((size_t)ev->topic_len >= 5 && memcmp(ev->topic, "tado/", 5) == 0) && uxQueueSpacesAvailable(commands) < 3)
            break;
        c.kind = COMMAND_MESSAGE;
        memcpy(c.topic, ev->topic, (size_t)ev->topic_len);
        memcpy(c.payload, ev->data, (size_t)ev->data_len);
        c.len = (size_t)ev->data_len;
        c.retained = ev->retain;
        xQueueSend(commands, &c, 0);
        break;
    default:
        break;
    }
}

static void mqtt_start(void)
{
    if (setup_mode || !net.mqtt_uri[0]) {
        log_line(setup_mode ? "mqtt: not in setup mode" : "mqtt: no broker set");
        return;
    }
    const esp_mqtt_client_config_t cfg = {
        .broker.address.uri = net.mqtt_uri,
        .credentials.username = net.mqtt_user[0] ? net.mqtt_user : NULL,
        .credentials.authentication.password = net.mqtt_pass[0] ? net.mqtt_pass : NULL,
        .credentials.client_id = "lokado",
        .buffer.size = 2048, /* a room's climate config is up to about 1.6 KB (HA_PAYLOAD_MAX); the default is 1024 */
        .session.last_will = {.topic = HA_STATUS_TOPIC, .msg = HA_OFFLINE, .qos = 1, .retain = 1},
    };
    mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt, ESP_EVENT_ANY_ID, on_mqtt, NULL);
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt));
}

/* --- the setup page -------------------------------------------------------- */

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

/* The one request in flight: the server runs one handler at a time, and the
 * gateway task answers it (web_handle) and gives done. */
static struct {
    char method[8];
    char path[64];
    char body[WEB_MAX_BODY + 1];
    size_t len;
    int status;
    char out[8192];
    SemaphoreHandle_t done;
} call;

static bool authorized(httpd_req_t *req)
{
    char header[256] = {0}; /* "Basic " and the base64 of web_auth_ok's longest */
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof header) == ESP_OK &&
        web_auth_ok(header, CONFIG_TADO_WEB_USERNAME, net.web_pass))
        return true;
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Lokado\"");
    httpd_resp_sendstr(req, "");
    return false;
}

/* The status line needs its reason phrase. */
static const char *status_line(int status)
{
    switch (status) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 403: return "403 Forbidden";
    case 409: return "409 Conflict";
    default: return "500 Internal Server Error";
    }
}

static esp_err_t refuse(httpd_req_t *req, int status, const char *error)
{
    httpd_resp_set_status(req, status_line(status));
    httpd_resp_set_type(req, "application/json");
    char out[160];
    snprintf(out, sizeof out, "{\"error\":\"%s\"}", error);
    return httpd_resp_sendstr(req, out);
}

static esp_err_t on_page(httpd_req_t *req)
{
    if (!authorized(req))
        return ESP_OK;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1); /* without the NUL EMBED_TXTFILES adds */
}

/* A header a cross-site form cannot set: no changes from other pages. */
static bool marked(httpd_req_t *req)
{
    char marker[4];
    if (httpd_req_get_hdr_value_str(req, "X-Tado", marker, sizeof marker) == ESP_OK)
        return true;
    refuse(req, 403, "X-Tado header required");
    return false;
}

/* GET /api/log[?before=<position>]: the logbook's lines as logbook_json,
 * read here under its lock, not on the gateway task. */
static esp_err_t on_log(httpd_req_t *req)
{
    if (!authorized(req))
        return ESP_OK;
    uint64_t before = UINT64_MAX;
    char query[48], v[24];
    if (httpd_req_get_url_query_str(req, query, sizeof query) == ESP_OK &&
        httpd_query_key_value(query, "before", v, sizeof v) == ESP_OK)
        before = strtoull(v, NULL, 10);
    static char out[8192]; /* one request at a time: the server runs one task */
    xSemaphoreTake(log_lock, portMAX_DELAY);
    size_t n = logbook_json(&logbook, before, out, sizeof out);
    xSemaphoreGive(log_lock);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, (ssize_t)n);
}

static esp_err_t on_api(httpd_req_t *req)
{
    if (!authorized(req))
        return ESP_OK;
    bool post = req->method == HTTP_POST;
    if (post && !marked(req))
        return ESP_OK;
    if (req->content_len > WEB_MAX_BODY || strlen(req->uri) >= sizeof call.path)
        return refuse(req, 400, "too long");
    call.len = 0;
    while (call.len < req->content_len) {
        int n = httpd_req_recv(req, call.body + call.len, req->content_len - call.len);
        if (n <= 0)
            return ESP_FAIL;
        call.len += (size_t)n;
    }
    call.body[call.len] = '\0';
    strcpy(call.method, post ? "POST" : "GET");
    strcpy(call.path, req->uri);
    static struct command c = {.kind = COMMAND_WEB}; /* off the server's stack; one request at a time */
    xQueueSend(commands, &c, portMAX_DELAY);
    xSemaphoreTake(call.done, portMAX_DELAY);
    httpd_resp_set_status(req, status_line(call.status));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, call.out);
}

/* --- firmware updates over WiFi ------------------------------------------ */

/* The running build is new and not kept yet (firmware_settled). */
static atomic_bool firmware_pending;
/* How long a new build may run without WiFi before it goes back. */
#define FIRMWARE_NO_WIFI_US (5 * 60 * 1000000LL)

/* POST /api/firmware, the body a gateway build (build/tado_gateway.bin): it
 * goes to the other app slot, erased as it is written, so the flash never
 * stalls the CC1312's UART for long. Only a whole, valid image of this
 * project is booted; the gateway task restarts into it, and the bootloader
 * goes back to this one unless it comes up (firmware_settled). */
static const char *image_error(esp_err_t err)
{
    return err == ESP_ERR_OTA_VALIDATE_FAILED ? "not a valid image" : esp_err_to_name(err);
}

static esp_err_t on_firmware(httpd_req_t *req)
{
    if (!authorized(req) || !marked(req))
        return ESP_OK;
    if (atomic_load(&firmware_pending))
        return refuse(req, 409, "the running build is not kept yet: try again in 30 s");
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot)
        return refuse(req, 500, "no app slot to update");
    if (req->content_len == 0 || req->content_len > slot->size)
        return refuse(req, 400, "not a gateway build: wrong size");
    esp_ota_handle_t ota;
    esp_err_t err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (err != ESP_OK)
        return refuse(req, 500, esp_err_to_name(err));
    log_f(ESP_LOG_INFO, "firmware: receiving %u bytes for %s", (unsigned)req->content_len, slot->label);
    static char chunk[4096];
    size_t got = 0;
    int waits = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, chunk, sizeof chunk);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++waits < 4)
            continue; /* up to 4 in a row */
        if (n <= 0) {
            esp_ota_abort(ota);
            return ESP_FAIL;
        }
        err = esp_ota_write(ota, chunk, (size_t)n);
        if (err != ESP_OK) {
            esp_ota_abort(ota);
            return refuse(req, 400, image_error(err));
        }
        got += (size_t)n;
        waits = 0;
    }
    err = esp_ota_end(ota); /* checks the image: its chip, segments and hash */
    if (err != ESP_OK)
        return refuse(req, 400, image_error(err));
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(slot, &desc) != ESP_OK ||
        strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof desc.project_name) != 0)
        return refuse(req, 400, "not a gateway build");
    err = esp_ota_set_boot_partition(slot);
    if (err != ESP_OK)
        return refuse(req, 500, esp_err_to_name(err));
    char out[160];
    snprintf(out, sizeof out, "{\"firmware\":\"%.32s\",\"restarting\":true}", desc.version);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    static struct command c = {.kind = COMMAND_RESTART}; /* off the server's stack */
    snprintf(c.payload, sizeof c.payload, "into firmware %.32s", desc.version);
    xQueueSend(commands, &c, portMAX_DELAY);
    return ESP_OK;
}

/* A new build that runs and can be reached is kept: after 30 s with WiFi up
 * (the next update needs it) and the gateway task running. Until then, a
 * crash or watchdog restart boots the previous one. Only the bootloader sets
 * a build pending, at boot: read once (firmware_pending, app_main). */

static void firmware_settled(void)
{
    if (!atomic_load(&firmware_pending) || esp_timer_get_time() < 30 * 1000000LL)
        return;
    if (!atomic_load(&wifi_up)) {
        /* Never on WiFi since it started: it can never be kept, nor be
         * replaced over WiFi, so after 5 minutes it goes back to the build
         * before it, which had WiFi. A router down later is not its fault. */
        if (atomic_load(&wifi_ever_up) || esp_timer_get_time() < FIRMWARE_NO_WIFI_US)
            return;
        esp_notice("firmware %s: no WiFi in 5 minutes since it started, going back to the previous build",
                   esp_app_get_description()->version);
        gateway_flush(&gw);
        vTaskDelay(pdMS_TO_TICKS(500)); /* the line into the RTC log and the console */
        esp_ota_mark_app_invalid_rollback_and_reboot();
        atomic_store(&firmware_pending, false); /* it returned: no build to go back to; try once only */
        esp_notice("no previous build to go back to: this one stays");
        return;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK)
        return;
    atomic_store(&firmware_pending, false);
    esp_notice("firmware %s kept: it runs", esp_app_get_description()->version);
}

extern const char setup_html_start[] asm("_binary_setup_html_start");
extern const char setup_html_end[] asm("_binary_setup_html_end");

static esp_err_t on_setup_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, setup_html_start, setup_html_end - setup_html_start - 1);
}

/* GET setup/scan: the networks in range, strongest first, each once, as a
 * JSON list of names. */
static esp_err_t on_setup_scan(httpd_req_t *req)
{
    static wifi_ap_record_t aps[20];
    uint16_t n = sizeof aps / sizeof aps[0];
    wifi_scan_config_t scan = {.show_hidden = false};
    if (esp_wifi_scan_start(&scan, true) != ESP_OK || esp_wifi_scan_get_ap_records(&n, aps) != ESP_OK)
        n = 0;
    static char out[1024];
    size_t o = 0;
    out[o++] = '[';
    for (uint16_t i = 0; i < n; i++) {
        const char *name = (const char *)aps[i].ssid;
        bool seen = !name[0];
        for (uint16_t k = 0; k < i && !seen; k++)
            seen = strcmp(name, (const char *)aps[k].ssid) == 0;
        if (seen || o + 2 * strlen(name) + 8 > sizeof out)
            continue;
        if (o > 1)
            out[o++] = ',';
        out[o++] = '"';
        for (const char *c = name; *c; c++) {
            if (*c == '"' || *c == '\\')
                out[o++] = '\\';
            out[o++] = (unsigned char)*c < 0x20 ? ' ' : *c;
        }
        out[o++] = '"';
    }
    out[o++] = ']';
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, (ssize_t)o);
}

/* POST setup: the network settings, checked (netcfg_from_form), into NVS;
 * then a restart into them, through the gateway task, which saves first. */
static esp_err_t on_setup_save(httpd_req_t *req)
{
    static char body[1024];
    if (req->content_len >= sizeof body)
        return refuse(req, 400, "too long");
    size_t len = 0;
    while (len < req->content_len) {
        int n = httpd_req_recv(req, body + len, req->content_len - len);
        if (n <= 0)
            return ESP_FAIL;
        len += (size_t)n;
    }
    body[len] = '\0';
    static struct netcfg c;
    const char *why = netcfg_from_form(body, len, &c);
    bool saved = false;
    if (!why) {
        /* All six, one commit; none on a failure, so a later start never
         * mixes some saved with some built. */
        const char *v[] = {c.ssid, c.wifi_pass, c.mqtt_uri, c.mqtt_user, c.mqtt_pass, c.web_pass};
        saved = true;
        for (size_t i = 0; i < 6 && saved; i++)
            saved = nvs_ok(nvs_set_str(nvs, NET_KEYS[i], v[i]), NET_KEYS[i]);
        if (!saved)
            for (size_t i = 0; i < 6; i++)
                nvs_erase_key(nvs, NET_KEYS[i]);
        saved = nvs_ok(nvs_commit(nvs), "commit") && saved;
    }
    memset(&c, 0, sizeof c); /* the passwords gone from RAM, whatever happened */
    memset(body, 0, sizeof body);
    if (why)
        return refuse(req, 400, why);
    if (!saved)
        return refuse(req, 500, "could not save them");
    log_line("network settings saved on the setup page: restarting into them");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{}");
    static struct command r = {.kind = COMMAND_RESTART};
    snprintf(r.payload, sizeof r.payload, "with the new network settings");
    xQueueSend(commands, &r, portMAX_DELAY);
    return ESP_OK;
}

static void web_start(void)
{
    if (setup_mode) { /* the setup page alone: nothing of the gateway's, no login */
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.stack_size = 6144;
        httpd_handle_t server;
        ESP_ERROR_CHECK(httpd_start(&server, &cfg));
        static const httpd_uri_t setup[] = {
            {.uri = "/", .method = HTTP_GET, .handler = on_setup_page},
            {.uri = "/setup/scan", .method = HTTP_GET, .handler = on_setup_scan},
            {.uri = "/setup", .method = HTTP_POST, .handler = on_setup_save},
        };
        for (size_t i = 0; i < sizeof setup / sizeof setup[0]; i++)
            ESP_ERROR_CHECK(httpd_register_uri_handler(server, &setup[i]));
        return;
    }
    call.done = xSemaphoreCreateBinary();
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.stack_size = 8192; /* on_firmware: esp_ota_end hashes the image on it */
    httpd_handle_t server;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = on_page},
        /* Before the wildcard, which would take it. */
        {.uri = "/api/firmware", .method = HTTP_POST, .handler = on_firmware},
        {.uri = "/api/log", .method = HTTP_GET, .handler = on_log}, /* ahead of the wildcard below */
        {.uri = "/api/*", .method = HTTP_GET, .handler = on_api},
        {.uri = "/api/*", .method = HTTP_POST, .handler = on_api},
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++)
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uris[i]));
}

/* --- WiFi and time ---------------------------------------------------------- */

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg, (void)data;
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        /* The gateway keeps serving the devices without WiFi (PLAN.md 3.2). */
        atomic_store(&wifi_up, false);
        if (!setup_mode) /* there, the station only scans */
            esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        atomic_store(&wifi_up, true);
        atomic_store(&wifi_ever_up, true);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        atomic_store(&wifi_up, false);
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    if (setup_mode)
        esp_netif_create_default_wifi_ap();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_wifi, NULL));
    if (setup_mode) {
        /* Open, as chosen (docs/PLAN.md): only while setting up, and its
         * page takes nothing but the network settings. */
        wifi_config_t ap = {.ap = {.ssid = "Lokado-setup", .ssid_len = 12, .channel = 1, .max_connection = 2,
                                   .authmode = WIFI_AUTH_OPEN}};
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        ESP_ERROR_CHECK(esp_wifi_start());
        log_line("setup mode: join the WiFi network Lokado-setup and open http://192.168.4.1");
        return;
    }
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, net.ssid, strlen(net.ssid)); /* 32 bytes, no NUL needed */
    memcpy(cfg.sta.password, net.wifi_pass, strlen(net.wifi_pass));
    cfg.sta.threshold.authmode = net.wifi_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_TADO_SNTP_SERVER);
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntp));
}

/* --- the gateway task ------------------------------------------------------- */

/* Why this start: a crash or a watchdog shows here, a flash or power-on too. */
static const char *reset_reason;
/* The running build: its git describe and when it was built. */
static char firmware[64];

static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "panic (crash)";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb (flash or console)";
    case ESP_RST_JTAG: return "jtag";
    default: return "unknown";
    }
}

/* The gateway task stuck this long restarts the ESP; the CC1312 keeps the
 * devices joined meanwhile (PLAN.md 3.2; cc1312_init does not reset it after
 * such a restart). Fed per command and per wait on the CC1312 (link_read);
 * the longest wait without either is the MQTT client's lock during a write
 * to a broker gone silent (its 10 s network timeout). */
#define GATEWAY_TASK_WDT_MS 60000u

static void watch_gateway_task(void)
{
    uint32_t idle_cores = 0; /* still watched, as configured */
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0
    idle_cores |= 1u;
#endif
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1
    idle_cores |= 2u;
#endif
    const esp_task_wdt_config_t wdt = {
        .timeout_ms = GATEWAY_TASK_WDT_MS,
        .idle_core_mask = idle_cores,
        .trigger_panic = true, /* a restart, not only a log line */
    };
    ESP_ERROR_CHECK(esp_task_wdt_reconfigure(&wdt));
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
}

/* The rooms' temperature topics, the outdoor one last, and their
 * "/availability", subscribed while MQTT is up: again after each connect (a
 * clean session keeps none) and when a topic moves (measure_topics_gen).
 * Gateway task only. */
static char subscribed[INSTALL_MAX_ROOMS + 1][INSTALL_TOPIC_MAX + 1];
static bool topics_current;
static uint32_t topics_gen;

static void subscribe_measure_topics(void)
{
    if (!atomic_load(&mqtt_up) || (topics_current && topics_gen == gw.measure_topics_gen))
        return;
    char t[INSTALL_TOPIC_MAX + sizeof "/availability"];
    bool all = true;
    /* Every old one off first, then the new set: a topic two slots share
     * (a room's and the outdoor one) must not be unsubscribed after another
     * slot subscribed it again; MQTT counts no references. */
    for (size_t i = 0; topics_current && i <= INSTALL_MAX_ROOMS; i++)
        if (subscribed[i][0]) { /* the old ones, still subscribed in this session */
            esp_mqtt_client_unsubscribe(mqtt, subscribed[i]);
            snprintf(t, sizeof t, "%s/availability", subscribed[i]);
            esp_mqtt_client_unsubscribe(mqtt, t);
        }
    for (size_t i = 0; i <= INSTALL_MAX_ROOMS; i++) {
        if (i == INSTALL_MAX_ROOMS) {
            memcpy(subscribed[i], gw.outdoor_topic, sizeof subscribed[i]);
        } else {
            const struct gateway_room *r = &gw.rooms[i];
            memcpy(subscribed[i], r->used ? r->measure_topic : "", r->used ? sizeof subscribed[i] : 1);
        }
        if (subscribed[i][0]) {
            snprintf(t, sizeof t, "%s/availability", subscribed[i]);
            all &= esp_mqtt_client_subscribe(mqtt, subscribed[i], 0) >= 0 && esp_mqtt_client_subscribe(mqtt, t, 0) >= 0;
        }
    }
    topics_current = all; /* a failed one: all again at the next run */
    topics_gen = gw.measure_topics_gen;
}

/* Held for 5 s, the setup button (BOOT on most boards) restarts the gateway
 * into setup mode, for a new WiFi or broker. Polled from the gateway task. */
static void watch_setup_button(void)
{
    static bool ready;
    static int64_t down_since;
    if (!ready) {
        const gpio_config_t in = {.pin_bit_mask = 1ULL << CONFIG_TADO_SETUP_BUTTON_GPIO,
                                  .mode = GPIO_MODE_INPUT,
                                  .pull_up_en = GPIO_PULLUP_ENABLE};
        ready = gpio_config(&in) == ESP_OK;
        return;
    }
    if (gpio_get_level(CONFIG_TADO_SETUP_BUTTON_GPIO)) {
        down_since = 0;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (!down_since)
        down_since = now;
    if (now - down_since < 5 * 1000000LL)
        return;
    if (atomic_load(&firmware_pending)) { /* a restart now would go back to the build before */
        log_line("setup button held: not while a new build is on trial; again in a minute");
        down_since = 0;
        return;
    }
    log_line("setup button held: restarting into setup mode");
    setup_request = SETUP_REQUEST_MAGIC;
    gateway_flush(&gw);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

/* WiFi coming and going, logged here: its events run on a small stack. */
static void watch_wifi(void)
{
    static bool was;
    bool up = atomic_load(&wifi_up);
    if (up != was)
        log_at(up ? ESP_LOG_INFO : ESP_LOG_WARN, up ? "wifi up" : "wifi down");
    was = up;
}

static void gateway_task(void *arg)
{
    (void)arg;
    struct command c;
    watch_gateway_task();
    for (;;) {
        esp_task_wdt_reset();
        while (xQueueReceive(commands, &c, 0) == pdTRUE) {
            esp_task_wdt_reset();
            if (c.kind == COMMAND_ANNOUNCE) {
                gateway_announce(&gw);
                topics_current = false; /* a new session: subscribe them again */
            } else if (c.kind == COMMAND_WEB) {
                /* Taken here, when a request may show them: the largest-block
                 * walk holds the heap lock, not something for every run. */
                gw.resources = (struct gateway_resources){
                    .heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                    .heap_min_free = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                    .heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                    .stack_min_free = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t),
                    .psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                    .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000),
                    .reset_reason = reset_reason,
                    .firmware = firmware,
                };
                call.status = web_handle(&gw, call.method, call.path, call.body, call.len, call.out, sizeof call.out);
                xSemaphoreGive(call.done);
            } else if (c.kind == COMMAND_RESTART) {
                gateway_flush(&gw);
                esp_notice("restarting %.64s", c.payload);
                vTaskDelay(pdMS_TO_TICKS(500)); /* the line out over MQTT */
                esp_restart();
            } else {
                gateway_command(&gw, c.topic, c.payload, c.len, c.retained);
            }
        }
        firmware_settled();
        watch_wifi();
        watch_setup_button();
        subscribe_measure_topics();
        if (atomic_exchange(&z2m_ready, false)) {
            xSemaphoreTake(z2m_lock, portMAX_DELAY);
            gateway_set_sensors(&gw, &z2m_found);
            xSemaphoreGive(z2m_lock);
        }
        gateway_run(&gw, 50);
    }
}

void app_main(void)
{
    reset_reason = reset_reason_name(esp_reset_reason());
    log_start();
    const esp_app_desc_t *app = esp_app_get_description();
    snprintf(firmware, sizeof firmware, "%.32s, %.11s %.5s", app->version, app->date, app->time);
    esp_ota_img_states_t st;
    atomic_store(&firmware_pending, esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
                                        st == ESP_OTA_IMG_PENDING_VERIFY);
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        /* Not erased here: the partition holds the network key. */
        ESP_LOGE(TAG, "nvs_flash_init: %s; not starting", esp_err_to_name(err));
        return;
    }
    ESP_ERROR_CHECK(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs));
    bool net_stored = load_netcfg();
    /* A build not yet kept never opens the setup network: with no WiFi it
     * goes back to the one before (firmware_settled). */
    setup_mode = !atomic_load(&firmware_pending) && (!net.ssid[0] || setup_request == SETUP_REQUEST_MAGIC);
    setup_request = 0;
    commands = xQueueCreate(8, sizeof(struct command));
    z2m_lock = xSemaphoreCreateMutex();

    struct gateway_identity id = {0};
    static struct install install; /* off the main task's small stack */
    install_empty(&install);
    if (load_identity(&id)) {
        load_install(&install);
    } else {
        /* The network key must be truly random: without WiFi running yet, the
         * RNG needs its entropy source switched on (esp_random.h). */
        bootloader_random_enable();
        gateway_new_identity(&id, gw_rng, NULL);
        bootloader_random_disable();
        save_identity(&id);
        log_f(ESP_LOG_WARN, "new identity: home %lu; devices must be paired to it", (unsigned long)id.home_id);
    }
    /* The home's time zone now, as the gateway sets it later, so the log's
     * first lines are in it too. */
    setenv("TZ", install.timezone[0] ? install.timezone : "UTC0", 1);
    tzset();
    log_line(net_stored ? "network settings: as saved on the setup page" : "network settings: as built");
    log_f(ESP_LOG_INFO, "started: %s; firmware %s", reset_reason, firmware);
    log_f(ESP_LOG_INFO, "home %lu, %u room(s), %u device(s), counter floor %lu", (unsigned long)id.home_id,
             (unsigned)install.n_rooms, (unsigned)install.n_devices, (unsigned long)id.counter_floor);

    wifi_start();
    cc1312_init();
    static const struct gateway_ops ops = {.log = gw_log,
                                           .rng = gw_rng,
                                           .unix_time = gw_unix,
                                           .publish = gw_publish,
                                           .save_counter_floor = gw_save_floor,
                                           .save_channel = gw_save_channel,
                                           .save_install = gw_save_install,
                                           .save_schedules = gw_save_schedules,
                                           .save_observers = gw_save_observers,
                                           .reset_radio = cc1312_reset};
    static const struct gwlink_ops link = {.write = link_write, .read = link_read, .now_ms = link_now};
    gateway_init(&gw, &id, &install, &ops, &link);
    restore_observers();

    mqtt_start();
    xTaskCreate(gateway_task, "gateway", 16384, NULL, 5, NULL);
    web_start();
}
