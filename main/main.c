#include <stdio.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp_lvgl.h"
#include "core/lv_obj.h"
#include "display/lv_display.h"
#include "driver/gpio.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "font/lv_font.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/lcd_types.h"
#include "layouts/flex/lv_flex.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ping/ping_sock.h"
#include "bsp/power.h"
#include "wifi_connection.h"
#include "wifi_remote.h"
#include "zh4ck_w5500_ethernet.h"
#include "widgets/bar/lv_bar.h"
#include "widgets/button/lv_button.h"
#include "widgets/label/lv_label.h"
#include "widgets/textarea/lv_textarea.h"

static char const TAG[] = "speedtest";

#define NVS_NAMESPACE   "speedtest"
#define NVS_KEY_URL     "url"
#define MAX_URL_LEN     256
#define DOWNLOAD_BUF_SZ 8192
#define TEST_DURATION_S 10
#define PING_COUNT      3

// Display handles
static esp_lcd_panel_handle_t       display_lcd_panel      = NULL;
static esp_lcd_panel_io_handle_t    display_lcd_panel_io   = NULL;
static size_t                       display_h_res          = 0;
static size_t                       display_v_res          = 0;
static lcd_color_rgb_pixel_format_t display_color_format;
static lcd_rgb_data_endian_t        display_data_endian;
static QueueHandle_t                input_event_queue = NULL;

// LVGL widgets
static lv_obj_t* url_textarea    = NULL;
static lv_obj_t* start_btn       = NULL;
static lv_obj_t* start_btn_label = NULL;
static lv_obj_t* status_label    = NULL;
static lv_obj_t* ping_label      = NULL;
static lv_obj_t* speed_label     = NULL;
static lv_obj_t* downloaded_label = NULL;
static lv_obj_t* duration_label  = NULL;
static lv_obj_t* progress_bar    = NULL;

// Test state
static volatile bool test_running = false;
static char          url_buf[MAX_URL_LEN];

// --- NVS helpers ---

static esp_err_t load_url_from_nvs(char* out, size_t max_len) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) return err;
    err = nvs_get_str(handle, NVS_KEY_URL, out, &max_len);
    nvs_close(handle);
    return err;
}

static esp_err_t save_url_to_nvs(const char* url) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_str(handle, NVS_KEY_URL, url);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

// --- Network ---

static bool wifi_initialized = false;

static bool init_network(void) {
    bool network_ok = false;

    // Try WiFi first
    ESP_LOGI(TAG, "Initializing WiFi radio...");
    if (wifi_remote_initialize() == ESP_OK) {
        wifi_connection_init_stack();
        wifi_initialized = true;
        ESP_LOGI(TAG, "Connecting to stored WiFi networks...");
        if (wifi_connect_try_all() == ESP_OK) {
            ESP_LOGI(TAG, "WiFi connected");
            network_ok = true;
        } else {
            ESP_LOGW(TAG, "Failed to connect to any WiFi network");
        }
    } else {
        bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_OFF);
        ESP_LOGW(TAG, "WiFi radio not responding");
    }

    // Init netif/event loop if WiFi stack didn't do it
    if (!wifi_initialized) {
        esp_netif_init();
        esp_event_loop_create_default();
    }

    // Try Ethernet (W5500 on J4 PMOD) as fallback
    esp_err_t eth_res = ethernet_init();
    if (eth_res == ESP_OK) {
        ESP_LOGI(TAG, "Ethernet initialized, waiting for IP...");
        if (!network_ok) {
            for (int i = 0; i < 50 && !ethernet_connected(); i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (ethernet_connected()) {
                ESP_LOGI(TAG, "Ethernet connected");
                network_ok = true;
            }
        }
    } else if (eth_res != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Ethernet init failed: %s", esp_err_to_name(eth_res));
    }

    return network_ok;
}

// --- ICMP Ping ---

typedef struct {
    float    total_ms;
    uint32_t received;
    bool     done;
} ping_result_t;

static void ping_on_success(esp_ping_handle_t hdl, void* args) {
    ping_result_t* result = (ping_result_t*)args;
    uint32_t elapsed;
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));
    result->total_ms += (float)elapsed;
    result->received++;
}

static void ping_on_timeout(esp_ping_handle_t hdl, void* args) {
    (void)hdl;
    (void)args;
    ESP_LOGW(TAG, "Ping timeout");
}

static void ping_on_end(esp_ping_handle_t hdl, void* args) {
    (void)hdl;
    ping_result_t* result = (ping_result_t*)args;
    result->done = true;
}

static float do_ping(const char* hostname) {
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo* res = NULL;
    if (getaddrinfo(hostname, NULL, &hints, &res) != 0 || res == NULL) {
        ESP_LOGE(TAG, "DNS lookup failed for %s", hostname);
        return -1.0f;
    }

    ip_addr_t target_addr;
    struct sockaddr_in* addr_in = (struct sockaddr_in*)res->ai_addr;
    inet_addr_to_ip4addr(ip_2_ip4(&target_addr), &addr_in->sin_addr);
    freeaddrinfo(res);

    ping_result_t ping_result = {0};

    esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
    ping_config.target_addr = target_addr;
    ping_config.count = PING_COUNT;
    ping_config.interval_ms = 500;
    ping_config.timeout_ms = 2000;

    esp_ping_callbacks_t cbs = {
        .on_ping_success = ping_on_success,
        .on_ping_timeout = ping_on_timeout,
        .on_ping_end = ping_on_end,
        .cb_args = &ping_result,
    };

    esp_ping_handle_t ping_handle;
    if (esp_ping_new_session(&ping_config, &cbs, &ping_handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create ping session");
        return -1.0f;
    }

    esp_ping_start(ping_handle);

    while (!ping_result.done) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    esp_ping_stop(ping_handle);
    esp_ping_delete_session(ping_handle);

    if (ping_result.received == 0) {
        return -1.0f;
    }
    return ping_result.total_ms / (float)ping_result.received;
}

// --- UI update helpers (must be called with LVGL lock) ---

static void ui_set_status(const char* text) {
    lvgl_lock();
    lv_label_set_text(status_label, text);
    lvgl_unlock();
}

static void ui_set_ping(float ms) {
    char buf[32];
    if (ms < 0) {
        snprintf(buf, sizeof(buf), "Ping: failed");
    } else {
        snprintf(buf, sizeof(buf), "Ping: %.1f ms", (double)ms);
    }
    lvgl_lock();
    lv_label_set_text(ping_label, buf);
    lvgl_unlock();
}

static void ui_update_stats(
    float speed_mbps, float downloaded_mb, float elapsed_s
) {
    char spd[32], dl[32], dur[32];
    snprintf(spd, sizeof(spd), "Speed: %.2f MB/s", (double)speed_mbps);
    snprintf(dl, sizeof(dl), "Downloaded: %.2f MB", (double)downloaded_mb);
    snprintf(dur, sizeof(dur), "Duration: %.1f s", (double)elapsed_s);
    lvgl_lock();
    lv_label_set_text(speed_label, spd);
    lv_label_set_text(downloaded_label, dl);
    lv_label_set_text(duration_label, dur);
    lvgl_unlock();
}

static void ui_set_progress(int percent) {
    lvgl_lock();
    lv_bar_set_value(progress_bar, percent, LV_ANIM_OFF);
    lvgl_unlock();
}

static void ui_set_button_enabled(bool enabled) {
    lvgl_lock();
    if (enabled) {
        lv_obj_remove_state(start_btn, LV_STATE_DISABLED);
        lv_label_set_text(start_btn_label, "Start Test");
    } else {
        lv_obj_add_state(start_btn, LV_STATE_DISABLED);
        lv_label_set_text(start_btn_label, "Testing...");
    }
    lvgl_unlock();
}

// --- Extract hostname from URL ---

static bool extract_hostname(const char* url, char* host, size_t host_len) {
    const char* start = strstr(url, "://");
    if (start) {
        start += 3;
    } else {
        start = url;
    }
    const char* end = strchr(start, '/');
    const char* port = strchr(start, ':');
    if (port && (!end || port < end)) {
        end = port;
    }
    if (!end) {
        end = start + strlen(start);
    }
    size_t len = (size_t)(end - start);
    if (len == 0 || len >= host_len) return false;
    memcpy(host, start, len);
    host[len] = '\0';
    return true;
}

// --- Speed test task ---

static void speedtest_task(void* arg) {
    (void)arg;
    ESP_LOGI(TAG, "Speedtest task started");

    // Get URL from text area
    lvgl_lock();
    const char* url_text = lv_textarea_get_text(url_textarea);
    strncpy(url_buf, url_text, MAX_URL_LEN - 1);
    url_buf[MAX_URL_LEN - 1] = '\0';
    lvgl_unlock();
    ESP_LOGI(TAG, "URL: %s", url_buf);

    if (strlen(url_buf) == 0) {
        ESP_LOGW(TAG, "Empty URL");
        ui_set_status("Error: enter a URL");
        ui_set_button_enabled(true);
        test_running = false;
        vTaskDelete(NULL);
        return;
    }

    // Extract hostname for ping
    char hostname[128];
    if (!extract_hostname(url_buf, hostname, sizeof(hostname))) {
        ESP_LOGE(TAG, "Failed to extract hostname from URL");
        ui_set_status("Error: invalid URL");
        ui_set_button_enabled(true);
        test_running = false;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Hostname: %s", hostname);

    // Phase 1: Ping
    ui_set_status("Pinging...");
    ui_set_progress(0);
    ESP_LOGI(TAG, "Starting ping...");
    float ping_ms = do_ping(hostname);
    ESP_LOGI(TAG, "Ping result: %.1f ms", (double)ping_ms);
    ui_set_ping(ping_ms);

    // Phase 2: Download
    ui_set_status("Downloading...");
    save_url_to_nvs(url_buf);

    ESP_LOGI(TAG, "Starting HTTP download...");
    esp_http_client_config_t config = {
        .url = url_buf,
        .timeout_ms = 5000,
        .buffer_size = 16384,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "esp_http_client_init returned NULL");
        ui_set_status("Error: HTTP init failed");
        ui_set_button_enabled(true);
        test_running = false;
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        ui_set_status("Error: connection failed");
        esp_http_client_cleanup(client);
        ui_set_button_enabled(true);
        test_running = false;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "HTTP connection opened");

    int content_length = esp_http_client_fetch_headers(client);
    ESP_LOGI(TAG, "Content-Length: %d", content_length);
    bool has_length = (content_length > 0);
    int64_t total_bytes = 0;
    char buf[DOWNLOAD_BUF_SZ];

    int64_t start_time = esp_timer_get_time();
    int64_t last_update = start_time;
    int64_t deadline = start_time + (int64_t)TEST_DURATION_S * 1000000;

    while (true) {
        int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            ESP_LOGI(TAG, "Time limit reached");
            break;
        }

        int read_len = esp_http_client_read(client, buf, sizeof(buf));
        if (read_len < 0) {
            ESP_LOGE(TAG, "HTTP read error: %d", read_len);
            break;
        }
        if (read_len == 0) {
            ESP_LOGI(TAG, "Download complete (EOF)");
            break;
        }

        total_bytes += read_len;

        // Update UI every ~250ms
        if (now - last_update >= 250000) {
            float elapsed_s = (float)(now - start_time) / 1000000.0f;
            float downloaded_mb = (float)total_bytes / (1024.0f * 1024.0f);
            float speed_mbps = downloaded_mb / elapsed_s;

            ESP_LOGI(TAG, "%.2f MB @ %.2f MB/s (%.1fs)",
                     (double)downloaded_mb, (double)speed_mbps,
                     (double)elapsed_s);

            ui_update_stats(speed_mbps, downloaded_mb, elapsed_s);

            int progress;
            if (has_length) {
                progress = (int)(total_bytes * 100 / content_length);
                if (progress > 100) progress = 100;
            } else {
                float time_pct = elapsed_s / (float)TEST_DURATION_S;
                progress = (int)(time_pct * 100.0f);
                if (progress > 100) progress = 100;
            }
            ui_set_progress(progress);
            last_update = now;
        }
    }

    int64_t end_time = esp_timer_get_time();
    float elapsed_s = (float)(end_time - start_time) / 1000000.0f;
    float downloaded_mb = (float)total_bytes / (1024.0f * 1024.0f);
    float speed_mbps = (elapsed_s > 0) ? downloaded_mb / elapsed_s : 0;

    ESP_LOGI(TAG, "Test done: %.2f MB in %.1fs = %.2f MB/s",
             (double)downloaded_mb, (double)elapsed_s, (double)speed_mbps);

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    // Final stats
    ui_update_stats(speed_mbps, downloaded_mb, elapsed_s);
    ui_set_progress(100);
    ui_set_status("Test complete");

    ui_set_button_enabled(true);
    test_running = false;
    ESP_LOGI(TAG, "Speedtest task exiting");
    vTaskDelete(NULL);
}

// --- Button click handler ---

static void on_start_btn_click(lv_event_t* e) {
    (void)e;
    ESP_LOGI(TAG, "Start button clicked");
    if (test_running) {
        ESP_LOGW(TAG, "Test already running, ignoring");
        return;
    }
    test_running = true;

    // Reset labels (already inside LVGL lock from event context)
    lv_label_set_text(status_label, "Starting...");
    lv_label_set_text(ping_label, "Ping: --");
    lv_label_set_text(speed_label, "Speed: --");
    lv_label_set_text(downloaded_label, "Downloaded: --");
    lv_label_set_text(duration_label, "Duration: --");
    lv_bar_set_value(progress_bar, 0, LV_ANIM_OFF);
    lv_obj_add_state(start_btn, LV_STATE_DISABLED);
    lv_label_set_text(start_btn_label, "Testing...");

    xTaskCreate(speedtest_task, "speedtest", 16384, NULL, 5, NULL);
}

// --- Build UI ---

static void build_ui(void) {
    lvgl_lock();

    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(
        screen, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
        LV_FLEX_ALIGN_CENTER
    );
    lv_obj_set_style_pad_all(screen, 16, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(screen, 8, LV_STATE_DEFAULT);

    // Title
    lv_obj_t* title = lv_label_create(screen);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, LV_STATE_DEFAULT);
    lv_label_set_text(title, "Network Speed Test");

    // Get default input group for keyboard navigation
    lv_group_t* group = lv_group_get_default();

    // URL input
    url_textarea = lv_textarea_create(screen);
    lv_textarea_set_one_line(url_textarea, true);
    lv_textarea_set_placeholder_text(url_textarea, "http://example.com/file");
    lv_obj_set_width(url_textarea, lv_pct(100));
    if (group) lv_group_add_obj(group, url_textarea);

    // Load saved URL
    char saved_url[MAX_URL_LEN] = {0};
    if (load_url_from_nvs(saved_url, sizeof(saved_url)) == ESP_OK) {
        lv_textarea_set_text(url_textarea, saved_url);
    }

    // Start button
    start_btn = lv_button_create(screen);
    lv_obj_set_size(start_btn, lv_pct(60), LV_SIZE_CONTENT);
    lv_obj_add_event_cb(start_btn, on_start_btn_click, LV_EVENT_CLICKED, NULL);
    if (group) lv_group_add_obj(group, start_btn);

    start_btn_label = lv_label_create(start_btn);
    lv_label_set_text(start_btn_label, "Start Test");
    lv_obj_center(start_btn_label);

    // Status
    status_label = lv_label_create(screen);
    lv_label_set_text(status_label, "Status: idle");

    // Stats labels
    ping_label = lv_label_create(screen);
    lv_label_set_text(ping_label, "Ping: --");

    speed_label = lv_label_create(screen);
    lv_label_set_text(speed_label, "Speed: --");

    downloaded_label = lv_label_create(screen);
    lv_label_set_text(downloaded_label, "Downloaded: --");

    duration_label = lv_label_create(screen);
    lv_label_set_text(duration_label, "Duration: --");

    // Progress bar
    progress_bar = lv_bar_create(screen);
    lv_obj_set_width(progress_bar, lv_pct(100));
    lv_obj_set_height(progress_bar, 20);
    lv_bar_set_range(progress_bar, 0, 100);
    lv_bar_set_value(progress_bar, 0, LV_ANIM_OFF);

    lvgl_unlock();
}

// --- Main ---

void app_main(void) {
    gpio_install_isr_service(0);

    // Initialize NVS
    esp_err_t res = nvs_flash_init();
    if (res == ESP_ERR_NVS_NO_FREE_PAGES
        || res == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        res = nvs_flash_init();
    }
    ESP_ERROR_CHECK(res);

    // Initialize BSP
    const bsp_configuration_t bsp_configuration = {
        .display = {
            .requested_color_format = LCD_COLOR_PIXEL_FORMAT_RGB888,
            .num_fbs = 1,
        },
    };
    ESP_ERROR_CHECK(bsp_device_initialize(&bsp_configuration));

    // Initialize display
    res = bsp_display_get_panel(&display_lcd_panel);
    ESP_ERROR_CHECK(res);
    bsp_display_get_panel_io(&display_lcd_panel_io);
    res = bsp_display_get_parameters(
        &display_h_res, &display_v_res, &display_color_format,
        &display_data_endian
    );
    ESP_ERROR_CHECK(res);
    ESP_ERROR_CHECK(bsp_input_get_queue(&input_event_queue));

    // Initialize LVGL
    lvgl_init(
        display_h_res, display_v_res, display_color_format,
        display_lcd_panel, display_lcd_panel_io, input_event_queue
    );

    // Initialize network (WiFi + Ethernet fallback)
    bool wifi_ok = init_network();

    // Build UI
    build_ui();

    if (!wifi_ok) {
        ui_set_status("Error: no network");
    } else {
        ui_set_status("Status: ready");
    }
}
