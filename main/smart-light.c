#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "mdns.h"

#include "web_ui.h"

/* ------------------------------------------------------------------ */
/*  Config                                                              */
/* ------------------------------------------------------------------ */
static const char *TAG = "smart-light";

#define AP_SSID         "SmartLight"
#define AP_PASS         ""      
#define AP_CHANNEL      6
#define AP_MAX_STA      4

#define NVS_NAMESPACE   "smart_light"
#define NVS_KEY_SSID    "wifi_ssid"
#define NVS_KEY_PASS    "wifi_pass"

#define WIFI_CONNECT_MAX_RETRY  5
#define WIFI_CONNECT_TIMEOUT_MS 20000

#define CONNECTED_BIT   BIT0
#define FAIL_BIT        BIT1

/* ------------------------------------------------------------------ */
/*  Globals                                                             */
/* ------------------------------------------------------------------ */
static EventGroupHandle_t s_wifi_event_group = NULL;
static int                s_retry_num        = 0;

/* ------------------------------------------------------------------ */
/*  NVS helpers                                                         */
/* ------------------------------------------------------------------ */
static bool nvs_read_credentials(char *ssid, size_t ssid_sz,
                                  char *pass, size_t pass_sz)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;

    bool ok = (nvs_get_str(h, NVS_KEY_SSID, ssid, &ssid_sz) == ESP_OK &&
               nvs_get_str(h, NVS_KEY_PASS, pass, &pass_sz) == ESP_OK &&
               strlen(ssid) > 0);
    nvs_close(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  WiFi event handler (STA mode)                                       */
/* ------------------------------------------------------------------ */
static void wifi_event_handler(void *arg, esp_event_base_t base,
                                int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < WIFI_CONNECT_MAX_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGW(TAG, "Retrying WiFi connection (%d/%d) ...",
                     s_retry_num, WIFI_CONNECT_MAX_RETRY);
        } else {
            ESP_LOGE(TAG, "Failed to connect after %d attempts", WIFI_CONNECT_MAX_RETRY);
            xEventGroupSetBits(s_wifi_event_group, FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, CONNECTED_BIT);
    }
}

/* ------------------------------------------------------------------ */
/*  Start STA and wait for result                                       */
/* ------------------------------------------------------------------ */
static bool wifi_connect_sta(const char *ssid, const char *pass)
{
    s_wifi_event_group = xEventGroupCreate();
    s_retry_num        = 0;

    /* Create default STA netif */
    esp_netif_create_default_wifi_sta();

    /* Register event handlers */
    esp_event_handler_instance_t h_any, h_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, &h_any));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, &h_ip));

    /* Configure STA */
    wifi_config_t cfg = {0};
    strncpy((char *)cfg.sta.ssid,     ssid, sizeof(cfg.sta.ssid)     - 1);
    strncpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = strlen(pass) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Wait for CONNECTED or FAIL */
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                            CONNECTED_BIT | FAIL_BIT,
                                            pdFALSE, pdFALSE,
                                            pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));

    /* Unregister handlers */
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, h_ip);
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, h_any);
    vEventGroupDelete(s_wifi_event_group);
    s_wifi_event_group = NULL;

    return (bits & CONNECTED_BIT) != 0;
}

/* ------------------------------------------------------------------ */
/*  Start AP mode                                                       */
/* ------------------------------------------------------------------ */
static void wifi_start_ap(void)
{
    esp_netif_create_default_wifi_ap();

    wifi_config_t cfg = {
        .ap = {
            .ssid            = AP_SSID,
            .ssid_len        = (uint8_t)strlen(AP_SSID),
            .channel         = AP_CHANNEL,
            .password        = AP_PASS,
            .max_connection  = AP_MAX_STA,
            .authmode        = strlen(AP_PASS) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "AP started  SSID=\"%s\"  IP=192.168.4.1", AP_SSID);
}

/* ------------------------------------------------------------------ */
/*  mDNS – advertise as http://192.168.1.43                        */
/* ------------------------------------------------------------------ */
static void start_mdns(void)
{
    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set("smartlight");
    mdns_instance_name_set("Smart Light Controller");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    ESP_LOGI(TAG, "mDNS: http://192.168.1.43");
}

/* ------------------------------------------------------------------ */
/*  app_main                                                            */
/* ------------------------------------------------------------------ */
void app_main(void)
{
    /* 1. NVS flash init */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition erased (no free pages / new version)");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 2. Network interface + event loop */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* 3. WiFi driver init (once; mode is set later) */
    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

    /* 4. PWM / light peripheral */
    web_ui_light_init();

    /* 5. Read saved WiFi credentials */
    char ssid[32] = {0};
    char pass[64] = {0};
    bool has_creds = nvs_read_credentials(ssid, sizeof(ssid), pass, sizeof(pass));

    if (has_creds) {
        ESP_LOGI(TAG, "Found credentials – connecting to \"%s\" ...", ssid);

        if (wifi_connect_sta(ssid, pass)) {
            ESP_LOGI(TAG, "WiFi connected – starting control UI");
            start_mdns();
            web_ui_start(UI_MODE_CONTROL);
            return;   /* FreeRTOS continues running; HTTP server handles everything */
        }

        /* Connection failed – reconfigure as AP for re-provisioning */
        ESP_LOGW(TAG, "WiFi connection failed – falling back to AP mode");
        ESP_ERROR_CHECK(esp_wifi_stop());
    }

    /* 6. No credentials (or STA failed) – start AP + provisioning UI */
    wifi_start_ap();
    web_ui_start(UI_MODE_PROVISION);

    /*
     * AP mode note:
     *  - Connect to WiFi: "SmartLight"  password: "12345678"
     *  - Open browser:    http://192.168.4.1
     *  - Enter home WiFi credentials and tap "Kết nối & Lưu"
     *  - Device reboots, connects to home WiFi, serves control UI
     *  - Access control UI: http://192.168.1.43  (or the assigned IP)
     */
}
