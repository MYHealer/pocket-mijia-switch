idf_component_register(
    SRCS
        "main.c"
        "ble_switch.c"
        "store.c"
        "fcnt_store.c"
        "miot_config.c"
        "i2c_bus.c"
        "oled_ui.c"
        "input.c"
        "power.c"
        "alarm.c"
        "wifi_port.c"
        "drv2605.c"
        # ---- miot-ble-sdk（vendored，逐字节复制自已验证底座） ----
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_spec.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_props.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_crypto.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_ag2.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_device.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_auth.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_profiles.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/src/miot_beacon.c"
        "../miot-ble-sdk-main/miot-ble-sdk-main/port/esp32/miot_port_esp32.c"
    INCLUDE_DIRS
        "."
        "../miot-ble-sdk-main/miot-ble-sdk-main/include"
        "../miot-ble-sdk-main/miot-ble-sdk-main/port/esp32"
    PRIV_REQUIRES
        nvs_flash esp_wifi esp_netif esp_event esp_timer driver esp_adc
        esp_http_client esp_http_server esp-tls json mbedtls lwip bt esp_common
)  # C3 无 PSRAM
