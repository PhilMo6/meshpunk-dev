#include "wifi_radio.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <freertos/semphr.h>
#include <string.h>

#include "ble_transport.h"      // ble_transport_stack_running
#include "../meshpunk_sync.h"   // SLog
#include "../net_boot.h"        // net_boot_residents

// ── The WiFi seam ───────────────────────────────────────────────────────────
// wifi_radio.h has the contract of each function.

// The hook's counters and the network whose failed joins it counts. The
// event task writes the counters; the loop task writes s_join_ssid.
static volatile uint32_t s_scan_events = 0;
static volatile uint32_t s_join_fails = 0;
static char              s_join_ssid[33] = "";

static bool s_booted = false;

// The task wifi_radio_boot() ran on: the loop task.
static TaskHandle_t s_loop_task = nullptr;

// Keep-awake state, under awake_mux(): the holders, whether the Bluetooth
// stack is up or starting (its start and stop report it), whether modem
// sleep is off now, and the mode that was on before.
static int            s_awake_depth = 0;
static bool           s_bt_active = false;
static bool           s_awake_set = false;
static wifi_ps_type_t s_awake_saved = WIFI_PS_NONE;

// ── Boot ────────────────────────────────────────────────────────────────────

void wifi_radio_boot(void) {
    if (s_booted) return;
    s_booted = true;
    s_loop_task = xTaskGetCurrentTaskHandle();
    // The credentials live on the internal drive and every join calls
    // begin() with them, so Arduino keeps no NVS copy (an NVS write is an
    // internal-flash write). Process-wide: this covers every later begin().
    WiFi.persistent(false);
    // Arduino's own reconnect retries an unreachable network without end;
    // the station's rounds are the reconnect policy.
    WiFi.setAutoReconnect(false);
    // Each scan's end as the driver reported it (status 0 = done, 1 =
    // failed), and a failed join of the network wifi_radio_join_watch named.
    WiFi.onEvent([](arduino_event_id_t event, arduino_event_info_t info) {
        switch (event) {
            case ARDUINO_EVENT_WIFI_SCAN_DONE:
                // One write: the event count and this event's status.
                s_scan_events = (((s_scan_events >> 8) + 1) << 8) |
                                (uint32_t)(info.wifi_scan_done.status & 0xFF);
                break;
            case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
                unsigned n = info.wifi_sta_disconnected.ssid_len;
                if (n > 32) n = 32;
                // ASSOC_LEAVE is our own disconnect, not a failure.
                if (info.wifi_sta_disconnected.reason != WIFI_REASON_ASSOC_LEAVE &&
                    n == strlen(s_join_ssid) &&
                    memcmp(info.wifi_sta_disconnected.ssid, s_join_ssid, n) == 0) {
                    s_join_fails = s_join_fails + 1;
                }
                break;
            }
            default: break;
        }
    });
}

bool wifi_radio_on_loop_task(void) {
    return s_loop_task != nullptr && xTaskGetCurrentTaskHandle() == s_loop_task;
}

// ── Radio on / off ──────────────────────────────────────────────────────────

bool wifi_radio_up(void) {
    bool ok = WiFi.mode(WIFI_STA);
    if (ok) net_boot_residents();
    return ok;
}

bool wifi_radio_down(void) {
    return WiFi.mode(WIFI_OFF);
}

wifi_mode_t wifi_radio_mode(void) { return WiFi.getMode(); }

// ── Join / leave ────────────────────────────────────────────────────────────

void wifi_radio_begin(const char* ssid, const char* pass, int32_t channel) {
    WiFi.begin(ssid, pass, channel);
}

bool wifi_radio_disconnect(bool radio_off) {
    return WiFi.disconnect(radio_off);
}

// ── Event counters ──────────────────────────────────────────────────────────

uint32_t wifi_radio_scan_events(void) { return s_scan_events; }

void wifi_radio_join_watch(const char* ssid) {
    strncpy(s_join_ssid, ssid, sizeof(s_join_ssid) - 1);
    s_join_ssid[sizeof(s_join_ssid) - 1] = '\0';
}

uint32_t wifi_radio_join_fails(void) { return s_join_fails; }

// ── Scan ────────────────────────────────────────────────────────────────────

bool wifi_radio_scan_start_ex(bool active, uint32_t dwell_ms, uint8_t channel,
                              bool show_hidden) {
    // The driver's default passive time. Arduino's config for an active
    // scan leaves the passive time 0, which the driver takes as this
    // default: it is what an active scan listens on the channels the
    // country setting keeps passive (360 ms while none is set). The other
    // defaults stay the driver's own (0). The driver refuses a new default
    // while a scan runs, and scanNetworks() starts nothing then.
    if (WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
        wifi_scan_default_params_t def = {};
        def.scan_time.passive = dwell_ms;
        const esp_err_t err = esp_wifi_set_scan_parameters(&def);
        if (err != ESP_OK) {
            SLog.printf("[WIFI] scan not started: the driver refused %u ms as its passive time (0x%x)\n",
                        (unsigned)dwell_ms, (unsigned)err);
            return false;
        }
    }
    // The active scan's minimum time per channel; a passive scan does not
    // read it.
    WiFi.setScanActiveMinTime(dwell_ms);
    return WiFi.scanNetworks(true, show_hidden, !active, dwell_ms, channel) == WIFI_SCAN_RUNNING;
}

bool wifi_radio_scan_start(uint32_t listen_ms) {
    return wifi_radio_scan_start_ex(true, listen_ms, 0, false);
}

bool wifi_radio_scan_end(uint32_t bound_ms) {
    if (WiFi.scanComplete() != WIFI_SCAN_RUNNING) return true;
    esp_wifi_scan_stop();
    const uint32_t t0 = millis();
    while (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
        if ((uint32_t)(millis() - t0) >= bound_ms) return false;
        delay(5);
    }
    return true;
}

int16_t          wifi_radio_scan_count(void)           { return WiFi.scanComplete(); }
String           wifi_radio_scan_ssid(uint8_t i)       { return WiFi.SSID(i); }
int32_t          wifi_radio_scan_rssi(uint8_t i)       { return WiFi.RSSI(i); }
int32_t          wifi_radio_scan_channel(uint8_t i)    { return WiFi.channel(i); }
wifi_auth_mode_t wifi_radio_scan_auth(uint8_t i)       { return WiFi.encryptionType(i); }
void             wifi_radio_scan_delete(void)          { WiFi.scanDelete(); }
void             wifi_radio_scan_stop(void)            { esp_wifi_scan_stop(); }

const wifi_ap_record_t* wifi_radio_scan_record(int i) {
    return static_cast<const wifi_ap_record_t*>(WiFiScanClass::getScanInfoByIndex(i));
}

// ── Status ──────────────────────────────────────────────────────────────────

wl_status_t wifi_radio_status(void)    { return WiFi.status(); }
String      wifi_radio_ssid(void)      { return WiFi.SSID(); }
bool        wifi_radio_connected(void) { return WiFi.status() == WL_CONNECTED; }
IPAddress   wifi_radio_ip(void)        { return WiFi.localIP(); }

// ── Keep awake ──────────────────────────────────────────────────────────────

// The keep-awake state's lock. Its callers run on several tasks (the loop
// task, a module's task, a plugin's worker); made at the first call.
static SemaphoreHandle_t awake_mux(void) {
    static portMUX_TYPE      init_mux = portMUX_INITIALIZER_UNLOCKED;
    static SemaphoreHandle_t mux = nullptr;
    if (mux) return mux;
    SemaphoreHandle_t fresh = xSemaphoreCreateMutex();
    if (!fresh) {
        SLog.println("[WIFI] FATAL: no memory for the keep-awake lock");
        abort();
    }
    portENTER_CRITICAL(&init_mux);
    if (!mux) { mux = fresh; fresh = nullptr; }
    portEXIT_CRITICAL(&init_mux);
    if (fresh) vSemaphoreDelete(fresh);
    return mux;
}

// Under awake_mux(). Modem sleep is off exactly while a keep-awake is held
// and the Bluetooth stack is neither up nor starting: switches it when that
// changes. Turning it off needs a readable mode that is not WIFI_PS_NONE
// already (WiFi running).
static void awake_apply(void) {
    if (!s_bt_active && ble_transport_stack_running()) {
        // Every start reports first (wifi_radio_bt_starting); a stack that
        // came up without it is a start path the seam does not know.
        SLog.println("[WIFI] keep-awake: the Bluetooth stack is up without a start report;"
                     " modem sleep stays on");
        s_bt_active = true;
    }
    const bool want = s_awake_depth > 0 && !s_bt_active;
    if (want == s_awake_set) return;
    if (want) {
        if (esp_wifi_get_ps(&s_awake_saved) == ESP_OK && s_awake_saved != WIFI_PS_NONE)
            s_awake_set = (esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK);
    } else {
        esp_wifi_set_ps(s_awake_saved);
        s_awake_set = false;
    }
}

void wifi_radio_awake_begin(void) {
    xSemaphoreTake(awake_mux(), portMAX_DELAY);
    s_awake_depth++;
    awake_apply();
    xSemaphoreGive(awake_mux());
}

void wifi_radio_awake_end(void) {
    xSemaphoreTake(awake_mux(), portMAX_DELAY);
    if (s_awake_depth == 0) {
        SLog.println("[WIFI] keep-awake end without a begin");
    } else {
        s_awake_depth--;
        awake_apply();
    }
    xSemaphoreGive(awake_mux());
}

bool wifi_radio_awake_full(void) {
    xSemaphoreTake(awake_mux(), portMAX_DELAY);
    const bool on = s_awake_set;
    xSemaphoreGive(awake_mux());
    return on;
}

void wifi_radio_bt_starting(void) {
    xSemaphoreTake(awake_mux(), portMAX_DELAY);
    s_bt_active = true;
    awake_apply();
    xSemaphoreGive(awake_mux());
}

void wifi_radio_bt_stopped(void) {
    xSemaphoreTake(awake_mux(), portMAX_DELAY);
    s_bt_active = false;
    awake_apply();
    xSemaphoreGive(awake_mux());
}
