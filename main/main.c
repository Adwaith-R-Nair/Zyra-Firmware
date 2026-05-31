#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"

// ESP-SR
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"

// Our modules
#include "audio_pipeline.h"
#include "websocket_client.h"
#include "display.h"

static const char* TAG = "ZYRA";

// ── Configuration ─────────────────────────────────
#define WIFI_SSID      "your_wifi_ssid"
#define WIFI_PASSWORD  "your_wifi_password"
#define SERVER_IP      "192.168.1.XXX"
#define SERVER_PORT    8765

// ── WiFi event group ──────────────────────────────
static EventGroupHandle_t wifi_events;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

// ── System state ──────────────────────────────────
static volatile DisplayState g_state = DISP_BOOTING;

// ── WiFi event handler ────────────────────────────
static void wifi_event_handler(void* arg,
                                esp_event_base_t base,
                                int32_t id,
                                void* data) {
    if (base == WIFI_EVENT &&
        id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT &&
               id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, retrying");
        esp_wifi_connect();
    } else if (base == IP_EVENT &&
               id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event =
            (ip_event_got_ip_t*)data;
        ESP_LOGI(TAG, "IP: " IPSTR,
                 IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_events,
                           WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void) {
    wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg =
        WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t inst_any;
    esp_event_handler_instance_t inst_got_ip;
    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(
            WIFI_EVENT, ESP_EVENT_ANY_ID,
            &wifi_event_handler, NULL, &inst_any));
    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP,
            &wifi_event_handler, NULL, &inst_got_ip));

    wifi_config_t wifi_cfg = {
        .sta = {
            .ssid     = WIFI_SSID,
            .password = WIFI_PASSWORD,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(
                      WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    xEventGroupWaitBits(wifi_events,
                        WIFI_CONNECTED_BIT,
                        pdFALSE, pdTRUE,
                        portMAX_DELAY);
    ESP_LOGI(TAG, "WiFi connected");
}

// ── Wake word + main pipeline task ────────────────
static void zyra_task(void* param) {
    ESP_LOGI(TAG, "ZYRA task started");
    g_state = DISP_IDLE;

    // Wait for WebSocket connection
    int retries = 0;
    while (!ws_is_connected() && retries < 30) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        retries++;
    }

    if (!ws_is_connected()) {
        ESP_LOGE(TAG, "Server not connected");
        g_state = DISP_ERROR;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Server connected — sending test");

    // Send a test text message to server
    // This tests the full pipeline without mic
    vTaskDelay(pdMS_TO_TICKS(2000));

    // For now send a hardcoded test audio
    // We'll replace this with real mic capture
    // once GDMA bug is fixed
    ESP_LOGI(TAG, "Sending test query to ZYRA server");
    g_state = DISP_PROCESSING;

    // Send a JSON text query instead of audio
    // This tests the server response pipeline
    ws_send_status("test_query");

    // Wait for response
    int timeout = 0;
    while (!ws_response_ready() && timeout < 300) {
        vTaskDelay(pdMS_TO_TICKS(100));
        timeout++;
    }

    if (ws_response_ready()) {
        g_state = DISP_SPEAKING;
        uint8_t* audio_data = NULL;
        int sr   = 22050;
        size_t len = ws_get_response(&audio_data, &sr);
        if (audio_data && len > 0) {
            audio_play_response(audio_data, len, sr);
        }
        ws_free_response();
    }

    g_state = DISP_IDLE;
    ESP_LOGI(TAG, "Test complete");
    vTaskDelete(NULL);
}

// ── App main ──────────────────────────────────────
void app_main(void) {
    ESP_LOGI(TAG, "ZYRA starting...");

    // NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    // Display
    display_init();
    display_update(DISP_BOOTING);

    // Launch display task on Core 1
    xTaskCreatePinnedToCore(
        display_task, "Display",
        4096, NULL, 1, NULL, 1
    );

    // WiFi
    display_update(DISP_CONNECTING);
    wifi_init();

    // Audio pipeline
    audio_pipeline_init();

    // WebSocket to ZYRA server
    ESP_LOGI(TAG, "Connecting to server...");
    esp_err_t ws_err = ws_client_init(
        SERVER_IP, SERVER_PORT);

    if (ws_err != ESP_OK) {
        ESP_LOGE(TAG, "Server connection failed");
        display_update(DISP_ERROR);
        return;
    }

    // Launch main ZYRA task on Core 0
    xTaskCreatePinnedToCore(
        zyra_task, "ZYRA",
        16384, NULL, 5, NULL, 0
    );

    ESP_LOGI(TAG, "ZYRA online");
}