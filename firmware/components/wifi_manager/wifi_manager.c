#include "wifi_manager.h"

#include <string.h>

#include "esp_event.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "settings.h"

static wifi_manager_status_t status = { .state = WIFI_MANAGER_UNCONFIGURED };
static esp_netif_t *station_netif;
static bool started;
static bool configured;
static bool scan_pending;
static esp_timer_handle_t reconnect_timer;
static esp_timer_handle_t scan_timer;
static unsigned scan_attempts;
#define WIFI_MANAGER_MAX_NETWORKS 8
static wifi_manager_network_t networks[WIFI_MANAGER_MAX_NETWORKS];
static size_t network_count;
static const char *TAG = "wifi_manager";
static void bump_generation(void);
static void schedule_reconnect(void);

static void reconnect_callback(void *arg)
{
    (void)arg;
    if (!configured || status.scanning || scan_pending || status.state == WIFI_MANAGER_CONNECTED) return;
    esp_err_t result = esp_wifi_connect();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Connection attempt failed to start: %s", esp_err_to_name(result));
        status.state = WIFI_MANAGER_FAILED;
        bump_generation();
        schedule_reconnect();
    }
}

static void schedule_reconnect(void)
{
    if (!configured || status.scanning || scan_pending) return;
    esp_timer_stop(reconnect_timer);
    esp_timer_start_once(reconnect_timer, 2000000);
}

static esp_err_t begin_scan(void)
{
    scan_pending = false;
    /* Arm before starting the driver: even an immediate completion event can
     * then cancel the watchdog without racing its creation. */
    esp_err_t timer_result = esp_timer_start_once(scan_timer, 20000000);
    if (timer_result != ESP_OK) {
        status.scanning = false;
        status.scan_error = true;
        bump_generation();
        schedule_reconnect();
        return timer_result;
    }
    esp_err_t result = esp_wifi_scan_start(NULL, false);
    if (result == ESP_OK) return ESP_OK;
    esp_timer_stop(scan_timer);
    if (result == ESP_ERR_WIFI_STATE && ++scan_attempts < 20) {
        scan_pending = true;
        esp_timer_start_once(scan_timer, 250000);
    } else {
        scan_pending = false;
        status.scanning = false;
        status.scan_error = true;
        bump_generation();
        schedule_reconnect();
    }
    return result;
}

static void scan_timer_callback(void *arg)
{
    (void)arg;
    if (!status.scanning) return;
    if (scan_pending) {
        begin_scan();
    } else {
        status.scanning = false;
        status.scan_error = true;
        esp_wifi_scan_stop();
        bump_generation();
        schedule_reconnect();
    }
}

static void bump_generation(void)
{
    ++status.generation;
}

static void update_ip(void)
{
    esp_netif_ip_info_t ip_info;
    if (station_netif != NULL && esp_netif_get_ip_info(station_netif, &ip_info) == ESP_OK) {
        inet_ntoa_r(ip_info.ip.addr, status.ip, sizeof(status.ip));
    }
}

static void event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (!configured) return;
        status.state = WIFI_MANAGER_CONNECTING;
        bump_generation();
        if (!status.scanning) esp_wifi_connect();
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool changed = (configured && status.state != WIFI_MANAGER_FAILED) || status.ip[0] != '\0';
        if (configured) status.state = WIFI_MANAGER_FAILED;
        status.ip[0] = '\0';
        if (changed) bump_generation();
        schedule_reconnect();
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        if (!status.scanning || scan_pending) return;
        esp_timer_stop(scan_timer);
        wifi_ap_record_t records[WIFI_MANAGER_MAX_NETWORKS];
        uint16_t found = WIFI_MANAGER_MAX_NETWORKS;
        network_count = 0;
        status.scanning = false;
        status.scan_error = ((wifi_event_sta_scan_done_t *)data)->status != 0;
        esp_err_t result = esp_wifi_scan_get_ap_records(&found, records);
        if (result == ESP_OK) {
            for (uint16_t i = 0; i < found; ++i) {
                if (records[i].ssid[0] == '\0') continue;
                bool duplicate = false;
                for (size_t j = 0; j < network_count; ++j) {
                    if (strcmp(networks[j].ssid, (char *)records[i].ssid) == 0) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) continue;
                strlcpy(networks[network_count].ssid, (char *)records[i].ssid,
                        sizeof(networks[network_count].ssid));
                networks[network_count++].rssi = records[i].rssi;
            }
        } else {
            status.scan_error = true;
            ESP_LOGW(TAG, "Could not read scan results: %s", esp_err_to_name(result));
        }
        bump_generation();
        if (status.state != WIFI_MANAGER_CONNECTED) schedule_reconnect();
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        /* Moonraker consumes this state from another task.  Publish the
         * address before CONNECTED so it cannot open a TCP socket during the
         * short interval in which lwIP has no usable local IPv4 address. */
        esp_timer_stop(reconnect_timer);
        update_ip();
        status.state = status.ip[0] != '\0' ? WIFI_MANAGER_CONNECTED : WIFI_MANAGER_CONNECTING;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) status.rssi = ap.rssi;
        bump_generation();
    }
}

static esp_err_t apply_settings(void)
{
    settings_wifi_t saved;
    ESP_RETURN_ON_ERROR(settings_get_wifi(&saved), "wifi_manager", "read Wi-Fi settings");
    configured = settings_wifi_is_configured(&saved);
    if (!configured) {
        status.state = WIFI_MANAGER_UNCONFIGURED;
        return ESP_ERR_INVALID_STATE;
    }
    wifi_config_t config = { 0 };
    /* ESP-IDF permits fully populated, non-NUL-terminated 32/64-byte fields. */
    memcpy(config.sta.ssid, saved.ssid, strnlen(saved.ssid, sizeof(config.sta.ssid)));
    memcpy(config.sta.password, saved.password, strnlen(saved.password, sizeof(config.sta.password)));
    config.sta.threshold.authmode = saved.password[0] == '\0' ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;
    return esp_wifi_set_config(WIFI_IF_STA, &config);
}

esp_err_t wifi_manager_init(void)
{
    const esp_timer_create_args_t timer_args = { .callback = reconnect_callback, .name = "wifi_retry" };
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &reconnect_timer), "wifi_manager", "create retry timer");
    const esp_timer_create_args_t scan_timer_args = { .callback = scan_timer_callback, .name = "wifi_scan" };
    ESP_RETURN_ON_ERROR(esp_timer_create(&scan_timer_args, &scan_timer), "wifi_manager", "create scan timer");
    ESP_RETURN_ON_ERROR(esp_netif_init(), "wifi_manager", "netif init");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), "wifi_manager", "event loop init");
    station_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), "wifi_manager", "Wi-Fi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), "wifi_manager", "Wi-Fi RAM storage");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL, NULL), "wifi_manager", "Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL, NULL), "wifi_manager", "IP events");
    return esp_wifi_set_mode(WIFI_MODE_STA);
}

esp_err_t wifi_manager_start(void)
{
    esp_err_t result = apply_settings();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) return result;
    result = esp_wifi_start();
    if (result == ESP_OK) started = true;
    return result;
}

esp_err_t wifi_manager_reconfigure(void)
{
    esp_timer_stop(reconnect_timer);
    if (status.scanning) {
        scan_pending = false;
        esp_timer_stop(scan_timer);
        esp_wifi_scan_stop();
        status.scanning = false;
    }
    esp_err_t result = apply_settings();
    if (result != ESP_OK) return result;
    if (!started) return wifi_manager_start();
    status.state = WIFI_MANAGER_CONNECTING;
    status.ip[0] = '\0';
    bump_generation();
    result = esp_wifi_disconnect();
    if (result != ESP_OK && result != ESP_ERR_WIFI_NOT_CONNECT) {
        status.state = WIFI_MANAGER_FAILED;
        bump_generation();
    }
    /* A cancelled connection attempt may not emit STA_DISCONNECTED. */
    schedule_reconnect();
    return result == ESP_ERR_WIFI_NOT_CONNECT ? ESP_OK : result;
}

void wifi_manager_get_status(wifi_manager_status_t *result)
{
    if (result != NULL) *result = status;
}

esp_err_t wifi_manager_scan_start(void)
{
    if (!started) ESP_RETURN_ON_ERROR(wifi_manager_start(), "wifi_manager", "start Wi-Fi for scan");
    if (status.scanning) return ESP_ERR_INVALID_STATE;
    network_count = 0;
    status.scanning = true;
    status.scan_error = false;
    scan_pending = true;
    scan_attempts = 0;
    bump_generation();
    esp_timer_stop(reconnect_timer);
    if (status.state == WIFI_MANAGER_CONNECTING || status.state == WIFI_MANAGER_RECONNECTING ||
        status.state == WIFI_MANAGER_FAILED) {
        esp_err_t result = esp_wifi_disconnect();
        if (result != ESP_OK && result != ESP_ERR_WIFI_NOT_CONNECT) {
            scan_pending = false;
            status.scanning = false;
            status.scan_error = true;
            bump_generation();
            schedule_reconnect();
            return result;
        }
    }
    /* Disconnecting a connection attempt need not emit STA_DISCONNECTED.
     * Start independently and retry briefly while the driver becomes idle. */
    esp_err_t result = esp_timer_start_once(scan_timer, 250000);
    if (result != ESP_OK) {
        scan_pending = false;
        status.scanning = false;
        status.scan_error = true;
        bump_generation();
        schedule_reconnect();
    }
    return result;
}

size_t wifi_manager_get_networks(wifi_manager_network_t *result, size_t capacity)
{
    if (result == NULL || capacity == 0) return network_count;
    size_t count = network_count < capacity ? network_count : capacity;
    memcpy(result, networks, count * sizeof(*result));
    return count;
}

const char *wifi_manager_state_name(wifi_manager_state_t state)
{
    switch (state) {
    case WIFI_MANAGER_UNCONFIGURED: return "not configured";
    case WIFI_MANAGER_CONNECTING: return "connecting";
    case WIFI_MANAGER_CONNECTED: return "connected";
    case WIFI_MANAGER_RECONNECTING: return "reconnecting";
    case WIFI_MANAGER_FAILED: return "cannot connect";
    default: return "error";
    }
}
