#include "vesta_led.h"

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "led_strip.h"
#include "sdkconfig.h"

static const char *TAG = "vesta_led";

static led_strip_handle_t s_strip = NULL;
static SemaphoreHandle_t s_lock = NULL;
static vesta_led_state_t s_base_state = VESTA_LED_OFFLINE_OR_SETUP;
static vesta_led_state_t s_override_state = VESTA_LED_OFFLINE_OR_SETUP;
static int64_t s_override_until_us = 0;

static void led_apply_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_strip) {
        return;
    }
    /* led_strip_set_pixel expects logical R, G, B and maps according to color_component_format */
    led_strip_set_pixel(s_strip, 0, r, g, b);
    led_strip_refresh(s_strip);
}

static void led_task(void *arg)
{
    (void)arg;
    bool slow_phase = false;
    bool fast_phase = false;
    uint32_t tick_count = 0;
    const uint8_t br = (uint8_t)CONFIG_VESTA_LED_BRIGHTNESS;

    while (true) {
        vesta_led_state_t active_state;
        int64_t now_us = esp_timer_get_time();

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_override_until_us > now_us) {
            active_state = s_override_state;
        } else {
            s_override_until_us = 0;
            active_state = s_base_state;
        }
        xSemaphoreGive(s_lock);

        if ((tick_count % 10) == 0) {
            slow_phase = !slow_phase; /* ~1.0s on / 1.0s off at 100ms ticks */
        }
        fast_phase = !fast_phase;     /* ~100ms on / 100ms off */

        switch (active_state) {
            case VESTA_LED_OFFLINE_OR_SETUP:
                if (slow_phase) {
                    led_apply_rgb(0, 0, br);
                } else {
                    led_apply_rgb(0, 0, 0);
                }
                break;

            case VESTA_LED_CONNECTED:
                led_apply_rgb(0, 0, br); /* Azul: conectada e pronta */
                break;

            case VESTA_LED_PROCESSING:
                led_apply_rgb(br, 0, br); /* Roxo: processando */
                break;

            case VESTA_LED_SUCCESS:
                led_apply_rgb(0, br, 0); /* Verde: comando executado */
                break;

            case VESTA_LED_ERROR:
                led_apply_rgb(br, 0, 0); /* Vermelho: erro */
                break;

            case VESTA_LED_RESET_WARNING:
                if (fast_phase) {
                    led_apply_rgb(br, 0, 0);
                } else {
                    led_apply_rgb(0, 0, 0);
                }
                break;
        }

        tick_count++;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

esp_err_t vesta_led_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    led_strip_config_t strip_config = {
        .strip_gpio_num = CONFIG_VESTA_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
#if CONFIG_VESTA_LED_COLOR_ORDER_RGB
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_RGB,
#else
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
#endif
        .flags = {
            .invert_out = false,
        },
    };

    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, /* 10 MHz */
        .mem_block_symbols = 64,
        .flags = {
            .with_dma = false,
        },
    };

    esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize RGB LED on GPIO %d: %s",
                 CONFIG_VESTA_LED_GPIO, esp_err_to_name(err));
        return err;
    }

    led_strip_clear(s_strip);
    ESP_LOGI(TAG, "RGB LED initialized on GPIO %d (order=%s, brightness=%d)",
             CONFIG_VESTA_LED_GPIO,
#if CONFIG_VESTA_LED_COLOR_ORDER_RGB
             "RGB",
#else
             "GRB",
#endif
             CONFIG_VESTA_LED_BRIGHTNESS);

#if CONFIG_VESTA_LED_BOOT_SELFTEST
    vesta_led_run_selftest();
#endif

    BaseType_t ok = xTaskCreate(led_task, "vesta_led", 3072, NULL, 4, NULL);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

void vesta_led_run_selftest(void)
{
    const uint8_t br = (uint8_t)CONFIG_VESTA_LED_BRIGHTNESS;
    ESP_LOGI(TAG, "LED self-test start (verify colors on real board)");

    ESP_LOGI(TAG, "LED self-test: RED (erro)");
    led_apply_rgb(br, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(1200));

    ESP_LOGI(TAG, "LED self-test: GREEN (executado)");
    led_apply_rgb(0, br, 0);
    vTaskDelay(pdMS_TO_TICKS(1200));

    ESP_LOGI(TAG, "LED self-test: BLUE (conectada)");
    led_apply_rgb(0, 0, br);
    vTaskDelay(pdMS_TO_TICKS(1200));

    ESP_LOGI(TAG, "LED self-test: PURPLE (processando)");
    led_apply_rgb(br, 0, br);
    vTaskDelay(pdMS_TO_TICKS(1200));

    led_apply_rgb(0, 0, 0);
    ESP_LOGI(TAG, "LED self-test complete");
}

void vesta_led_set_base_state(vesta_led_state_t state)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_base_state = state;
    xSemaphoreGive(s_lock);
}

void vesta_led_pulse_state(vesta_led_state_t state, uint32_t duration_ms)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_override_state = state;
    s_override_until_us = esp_timer_get_time() + ((int64_t)duration_ms * 1000LL);
    xSemaphoreGive(s_lock);
}
