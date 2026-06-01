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

#define CAPTURE_SAMPLE_RATE 16000

static const char* TAG = "ZYRA";

// ── Configuration ─────────────────────────────────
#define WIFI_SSID      "AirFiber-Renjesh"
#define WIFI_PASSWORD  "Kunjuaadi23"
#define SERVER_IP      "192.168.31.26"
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

    ESP_LOGI(TAG, "ZYRA ready — speak to interact");

    // ── VAD settings ──────────────────────────────
    #define VAD_SPEECH_THRESHOLD  12000
    #define VAD_SILENCE_THRESHOLD 8000
    #define VAD_SILENCE_FRAMES    30
    #define VAD_MIN_SPEECH_FRAMES 40

    // ── Capture buffer (20 seconds max) ────────────
    size_t   max_capture = CAPTURE_SAMPLE_RATE * 2 * 20;
    uint8_t* capture_buf = malloc(max_capture);
    if (!capture_buf) {
        ESP_LOGE(TAG, "Failed to alloc capture buffer");
        vTaskDelete(NULL);
        return;
    }

    int16_t frame[256];

    while (true) {
        // ── PHASE 1: Wait for speech to start ─────
        g_state = DISP_IDLE;
        ESP_LOGI(TAG, "Listening...");

        bool speech_detected = false;
        while (!speech_detected) {
            int count = audio_read_wakenet_frame(
                          frame, 256);
            if (count <= 0) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }

            int32_t peak = 0;
            for (int i = 0; i < count; i++) {
                int32_t v = frame[i] < 0 ?
                            -frame[i] : frame[i];
                if (v > peak) peak = v;
            }

            if (peak > VAD_SPEECH_THRESHOLD) {
                speech_detected = true;
                ESP_LOGI(TAG,
                    "Speech detected — capturing");
            }

            vTaskDelay(pdMS_TO_TICKS(10));
        }

        // ── PHASE 2: Capture full utterance ───────
        g_state = DISP_LISTENING;

        size_t  captured      = 0;
        int     silence_cnt   = 0;
        int     speech_frames = 0;
        bool    capturing     = true;

        // Store the triggering frame first
        for (int i = 0;
             i < 256 && captured + 2 <= max_capture;
             i++) {
            capture_buf[captured++] =
                frame[i] & 0xFF;
            capture_buf[captured++] =
                (frame[i] >> 8) & 0xFF;
        }

        while (capturing &&
               captured < max_capture) {
            int count = audio_read_wakenet_frame(
                          frame, 256);
            if (count <= 0) continue;

            // Calculate peak
            int32_t peak = 0;
            for (int i = 0; i < count; i++) {
                int32_t v = frame[i] < 0 ?
                            -frame[i] : frame[i];
                if (v > peak) peak = v;
            }

            // Store samples
            for (int i = 0;
                 i < count &&
                 captured + 2 <= max_capture;
                 i++) {
                capture_buf[captured++] =
                    frame[i] & 0xFF;
                capture_buf[captured++] =
                    (frame[i] >> 8) & 0xFF;
            }

            // VAD logic
            if (peak > VAD_SPEECH_THRESHOLD) {
                speech_frames++;
                silence_cnt = 0;
            } else if (peak < VAD_SILENCE_THRESHOLD) {
                silence_cnt++;
                if (silence_cnt >= VAD_SILENCE_FRAMES
                    && speech_frames >=
                       VAD_MIN_SPEECH_FRAMES) {
                    capturing = false;
                    ESP_LOGI(TAG,
                        "End of speech — "
                        "captured %d bytes",
                        captured);
                }
            }

            vTaskDelay(pdMS_TO_TICKS(10));
        }

        // Too short — probably noise, ignore
        if (speech_frames < VAD_MIN_SPEECH_FRAMES) {
            ESP_LOGW(TAG, "Too short — ignoring");
            continue;
        }

        // ── PHASE 3: Send to server ────────────────
        g_state = DISP_PROCESSING;
        ESP_LOGI(TAG,
            "Sending %d bytes to server", captured);

        esp_err_t err = ws_send_audio(
            capture_buf, captured);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Send failed");
            g_state = DISP_IDLE;
            continue;
        }

        // ── PHASE 4: Wait for response ─────────────
        // ── PHASE 4: Wait for response ─────────────────
        int timeout = 0;
        while (!ws_response_ready() &&
            timeout < 300) {
            vTaskDelay(pdMS_TO_TICKS(100));
            timeout++;
        }

        if (!ws_response_ready()) {
            // Timeout OR no speech detected
            // Just go back to listening — don't disconnect
            ESP_LOGI(TAG,
                "No response received — back to listening");
            g_state = DISP_IDLE;

            // Flush mic buffer before listening again
            int16_t flush_buf[256];
            for (int i = 0; i < 10; i++) {
                audio_read_wakenet_frame(flush_buf, 256);
            }
            continue;  // loop back to listening
        }

        // ── PHASE 5: Play response ─────────────────
        g_state = DISP_SPEAKING;

        uint8_t* audio_data = NULL;
        int      sr         = 22050;
        size_t   audio_len  = ws_get_response(
                                &audio_data, &sr);

        if (audio_data && audio_len > 0) {
            ESP_LOGI(TAG,
                "Playing %d bytes at %dHz",
                audio_len, sr);
            audio_play_response(
                audio_data, audio_len, sr);
        }

        ws_free_response();
        g_state = DISP_IDLE;

        // Brief pause before listening again
        vTaskDelay(pdMS_TO_TICKS(1500));
    }

    free(capture_buf);
    vTaskDelete(NULL);
}   
// ── App main ──────────────────────────────────────
void app_main(void) {
    ESP_LOGI(TAG, "ZYRA starting...");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    display_init();
    display_update(DISP_BOOTING);

    xTaskCreatePinnedToCore(
        display_task, "Display",
        4096, NULL, 1, NULL, 1
    );

    display_update(DISP_CONNECTING);
    wifi_init();

    audio_pipeline_init();

    ESP_LOGI(TAG, "Connecting to server...");
    esp_err_t ws_err = ws_client_init(
        SERVER_IP, SERVER_PORT);

    if (ws_err != ESP_OK) {
        ESP_LOGE(TAG, "Server connection failed");
        display_update(DISP_ERROR);
        return;
    }

    xTaskCreatePinnedToCore(
        zyra_task, "ZYRA",
        16384, NULL, 5, NULL, 0
    );

    ESP_LOGI(TAG, "ZYRA online");
}