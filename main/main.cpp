#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "mqtt_client.h"

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

static const char *TAG = "SOIL";

#define WIFI_SSID      "iPhone valeriia"
#define WIFI_PASS      ".10011.0"

#define MQTT_URI       "mqtt://172.20.10.6:1883"
#define MQTT_CLIENT_ID "soil_esp32"

#define SENSOR_1_CHANNEL ADC_CHANNEL_4
#define SENSOR_2_CHANNEL ADC_CHANNEL_5

#define PIN_LED_GREEN_1  GPIO_NUM_16
#define PIN_LED_GREEN_2  GPIO_NUM_17
#define PIN_LED_YELLOW   GPIO_NUM_5
#define PIN_LED_RED      GPIO_NUM_18

#define LED_ACTIVE_LOW   false

#define SENSOR1_DRY_MV   3300
#define SENSOR1_WET_MV   670
#define SENSOR2_DRY_MV   3300
#define SENSOR2_WET_MV   990

#define THRESHOLD_OK     50.0f
#define THRESHOLD_WARN   30.0f

static esp_mqtt_client_handle_t mqtt_client = NULL;
static bool mqtt_connected = false;

static void led_set(gpio_num_t pin, bool on) {
    if (LED_ACTIVE_LOW) on = !on;
    gpio_set_level(pin, on ? 1 : 0);
}

static adc_cali_handle_t adc_calibration_init(adc_unit_t unit, adc_atten_t atten) {
    adc_cali_handle_t handle = NULL;
    adc_cali_line_fitting_config_t cali_config = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_12,
        .default_vref = 1100,
    };
    if (adc_cali_create_scheme_line_fitting(&cali_config, &handle) == ESP_OK) {
        ESP_LOGI(TAG, "Калибровка ADC включена (Line Fitting)");
        return handle;
    }
    ESP_LOGW(TAG, "Калибровка ADC недоступна, используем расчёт по умолчанию");
    return NULL;
}

static int read_voltage_mv(adc_oneshot_unit_handle_t adc_handle,
                           adc_cali_handle_t cali_handle,
                           adc_channel_t channel) {
    int total_mv = 0;
    const int samples = 10;
    for (int i = 0; i < samples; i++) {
        int raw = 0;
        if (adc_oneshot_read(adc_handle, channel, &raw) != ESP_OK) {
            ESP_LOGE(TAG, "Ошибка чтения ADC");
            return -1;
        }
        int mv = 0;
        if (cali_handle != NULL) {
            adc_cali_raw_to_voltage(cali_handle, raw, &mv);
        } else {
            mv = (raw * 3300) / 4095;
        }
        total_mv += mv;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return total_mv / samples;
}

static float mv_to_percent(int mv, int dry_mv, int wet_mv) {
    if (mv >= dry_mv) return 0.0f;
    if (mv <= wet_mv) return 100.0f;
    return (float)(dry_mv - mv) * 100.0f / (float)(dry_mv - wet_mv);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi потерян, переподключение...");
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "WiFi подключён, IP: " IPSTR, IP2STR(&e->ip_info.ip));
    }
}

static void wifi_init(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wcfg = {};
    strncpy((char *)wcfg.sta.ssid, WIFI_SSID, sizeof(wcfg.sta.ssid) - 1);
    strncpy((char *)wcfg.sta.password, WIFI_PASS, sizeof(wcfg.sta.password) - 1);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void mqtt_publish_discovery(esp_mqtt_client_handle_t c) {
    char payload[768];

    snprintf(payload, sizeof(payload),
             "{\"name\":\"Влажность почвы 1\",\"unique_id\":\"soil_moisture_1\","
             "\"state_topic\":\"home/soil/moisture1\",\"unit_of_measurement\":\"%%\","
             "\"device_class\":\"moisture\",\"state_class\":\"measurement\","
             "\"device\":{\"identifiers\":[\"soil_esp32\"],\"name\":\"Полив ESP32\",\"manufacturer\":\"DIY\",\"model\":\"ESP32\"}}");
    esp_mqtt_client_publish(c, "homeassistant/sensor/soil_moisture_1/config", payload, 0, 1, 1);

    snprintf(payload, sizeof(payload),
             "{\"name\":\"Влажность почвы 2\",\"unique_id\":\"soil_moisture_2\","
             "\"state_topic\":\"home/soil/moisture2\",\"unit_of_measurement\":\"%%\","
             "\"device_class\":\"moisture\",\"state_class\":\"measurement\","
             "\"device\":{\"identifiers\":[\"soil_esp32\"],\"name\":\"Полив ESP32\",\"manufacturer\":\"DIY\",\"model\":\"ESP32\"}}");
    esp_mqtt_client_publish(c, "homeassistant/sensor/soil_moisture_2/config", payload, 0, 1, 1);

    snprintf(payload, sizeof(payload),
             "{\"name\":\"Критическая сухость\",\"unique_id\":\"soil_critical\","
             "\"state_topic\":\"home/soil/critical\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
             "\"device_class\":\"moisture\","
             "\"device\":{\"identifiers\":[\"soil_esp32\"],\"name\":\"Полив ESP32\"}}");
    esp_mqtt_client_publish(c, "homeassistant/binary_sensor/soil_critical/config", payload, 0, 1, 1);

    snprintf(payload, sizeof(payload),
             "{\"name\":\"Предупреждение\",\"unique_id\":\"soil_warning\","
             "\"state_topic\":\"home/soil/warning\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
             "\"device_class\":\"moisture\","
             "\"device\":{\"identifiers\":[\"soil_esp32\"],\"name\":\"Полив ESP32\"}}");
    esp_mqtt_client_publish(c, "homeassistant/binary_sensor/soil_warning/config", payload, 0, 1, 1);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = event->client;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTT подключён");
            mqtt_connected = true;
            esp_mqtt_client_publish(client, "home/soil/status", "online", 0, 1, 1);
            mqtt_publish_discovery(client);
            break;
        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "MQTT отключён");
            mqtt_connected = false;
            break;
        default:
            break;
    }
}

static void mqtt_init(void) {
    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri = MQTT_URI;
    cfg.credentials.client_id = MQTT_CLIENT_ID;
    cfg.session.keepalive = 30;
    cfg.session.last_will.topic = "home/soil/status";
    cfg.session.last_will.msg = "offline";
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;

    mqtt_client = esp_mqtt_client_init(&cfg);
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(mqtt_client, MQTT_EVENT_ANY, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt_client));
}

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "=== Старт: 2 датчика + 4 LED + Wi-Fi + MQTT ===");

    gpio_config_t led_cfg = {};
    led_cfg.pin_bit_mask = (1ULL << PIN_LED_GREEN_1) | (1ULL << PIN_LED_GREEN_2) |
                           (1ULL << PIN_LED_YELLOW)  | (1ULL << PIN_LED_RED);
    led_cfg.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&led_cfg));

    led_set(PIN_LED_GREEN_1, true);
    led_set(PIN_LED_GREEN_2, true);
    led_set(PIN_LED_YELLOW, true);
    led_set(PIN_LED_RED, true);
    vTaskDelay(pdMS_TO_TICKS(500));
    led_set(PIN_LED_GREEN_1, false);
    led_set(PIN_LED_GREEN_2, false);
    led_set(PIN_LED_YELLOW, false);
    led_set(PIN_LED_RED, false);

    adc_oneshot_unit_handle_t adc_handle = NULL;
    adc_oneshot_unit_init_cfg_t init_cfg = {
        .unit_id = ADC_UNIT_1,
        .clk_src = ADC_RTC_CLK_SRC_DEFAULT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_cfg, &adc_handle));

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle, SENSOR_1_CHANNEL, &chan_cfg));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle, SENSOR_2_CHANNEL, &chan_cfg));

    adc_cali_handle_t cali_handle = adc_calibration_init(ADC_UNIT_1, ADC_ATTEN_DB_12);

    wifi_init();
    mqtt_init();

    char buf[32];
    while (1) {
        int mv1 = read_voltage_mv(adc_handle, cali_handle, SENSOR_1_CHANNEL);
        int mv2 = read_voltage_mv(adc_handle, cali_handle, SENSOR_2_CHANNEL);

        if (mv1 >= 0 && mv2 >= 0) {
            float pct1 = mv_to_percent(mv1, SENSOR1_DRY_MV, SENSOR1_WET_MV);
            float pct2 = mv_to_percent(mv2, SENSOR2_DRY_MV, SENSOR2_WET_MV);

            ESP_LOGI(TAG, "Датчик 1: %d мВ = %.1f%% | Датчик 2: %d мВ = %.1f%%",
                     mv1, pct1, mv2, pct2);

            led_set(PIN_LED_GREEN_1, pct1 >= THRESHOLD_OK);
            led_set(PIN_LED_GREEN_2, pct2 >= THRESHOLD_OK);
            led_set(PIN_LED_YELLOW, (pct1 < THRESHOLD_OK && pct1 >= THRESHOLD_WARN) ||
                                    (pct2 < THRESHOLD_OK && pct2 >= THRESHOLD_WARN));
            led_set(PIN_LED_RED, pct1 < THRESHOLD_WARN || pct2 < THRESHOLD_WARN);

            if (mqtt_connected) {
                snprintf(buf, sizeof(buf), "%.1f", pct1);
                esp_mqtt_client_publish(mqtt_client, "home/soil/moisture1", buf, 0, 0, 1);

                snprintf(buf, sizeof(buf), "%.1f", pct2);
                esp_mqtt_client_publish(mqtt_client, "home/soil/moisture2", buf, 0, 0, 1);

                esp_mqtt_client_publish(mqtt_client, "home/soil/critical",
                                        (pct1 < THRESHOLD_WARN || pct2 < THRESHOLD_WARN) ? "ON" : "OFF",
                                        0, 0, 1);
                esp_mqtt_client_publish(mqtt_client, "home/soil/warning",
                                        ((pct1 < THRESHOLD_OK && pct1 >= THRESHOLD_WARN) ||
                                         (pct2 < THRESHOLD_OK && pct2 >= THRESHOLD_WARN)) ? "ON" : "OFF",
                                        0, 0, 1);
            }
        } else {
            ESP_LOGE(TAG, "Не удалось прочитать ADC");
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}