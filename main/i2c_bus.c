/**
 * @file i2c_bus.c
 * @brief 共享 I2C 总线（SDA=GPIO4 / SCL=GPIO5）
 */
#include "i2c_bus.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "i2cbus";
static i2c_master_bus_handle_t s_bus = NULL;
static SemaphoreHandle_t s_lock = NULL;
static portMUX_TYPE s_lock_init_mux = portMUX_INITIALIZER_UNLOCKED;

void i2c_bus_lock(void)
{
    /* 两次检查：快路径无锁，慢路径用临界区保证只创建一次 mutex */
    if (!s_lock) {
        portENTER_CRITICAL(&s_lock_init_mux);
        if (!s_lock) s_lock = xSemaphoreCreateMutex();
        portEXIT_CRITICAL(&s_lock_init_mux);
    }
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

void i2c_bus_unlock(void)
{
    if (s_lock) xSemaphoreGive(s_lock);
}

esp_err_t i2c_bus_init(i2c_master_bus_handle_t *out_bus)
{
    if (s_bus) {
        *out_bus = s_bus;
        return ESP_OK;
    }
    i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = 4,
        .scl_io_num = 5,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus: %s", esp_err_to_name(err));
        return err;
    }
    *out_bus = s_bus;
    ESP_LOGI(TAG, "I2C bus ready (SDA=4 SCL=5)");
    return ESP_OK;
}

esp_err_t i2c_bus_add_dev(i2c_master_bus_handle_t bus, uint8_t addr,
                          i2c_master_dev_handle_t *out_dev)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    return i2c_master_bus_add_device(bus, &cfg, out_dev);
}
