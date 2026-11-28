/**
 * @file power.c
 * @brief Light sleep 休眠/唤醒管理
 *        - 闲置超时 → OLED 息屏 → light sleep（BLE 广播保持，米家随时可用）
 *        - CONFIRM(GPIO3) 唤醒 → 亮屏恢复
 *        - BACK(GPIO10) 唤醒 → 不亮屏，仅触发米家（主循环处理），执行后自动回睡
 */
#include "power.h"

#include "driver/gpio.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "oled_ui.h"
#include "alarm.h"
#include "drv2605.h"

/* 配网态查询（wifi_port.c 提供）。外部声明避免 include wifi_port.h 造成双向耦合：
 * power 只需知道"现在能不能睡"，不需要 WiFi 全套 API。 */
extern bool wifi_port_is_provisioning(void);

#define CONFIRM_GPIO  GPIO_NUM_3
#define BACK_GPIO     GPIO_NUM_10

#define IDLE_MS       (30 * 1000)   /* 30s 无操作息屏 */
#define WAKE_DEBOUNCE 200           /* 唤醒后等按键松开/稳定的宽限(ms) */

static const char *TAG = "power";

static int64_t s_last_active_us = 0;
static bool s_sleeping = false;
static bool s_inhibit = false;   /* 对时等敏感操作期间禁止休眠 */
static bool s_woke_confirm = false;
static bool s_woke_back = false;

void power_init(void)
{
    s_last_active_us = esp_timer_get_time();

    /* Light sleep：任意 GPIO 都可唤醒，低电平触发（按键按下=低，内部上拉已开）。
     * CONFIRM=亮屏键；BACK=米家键（唤醒后不亮屏）。 */
    gpio_wakeup_enable(CONFIRM_GPIO, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(BACK_GPIO, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();

    ESP_LOGI(TAG, "light-sleep ready: wake=CONFIRM(GPIO3)/BACK(GPIO10), idle=%dms", IDLE_MS);
}

void power_feed(void)
{
    s_last_active_us = esp_timer_get_time();
}

void power_inhibit_sleep(bool inhibit)
{
    s_inhibit = inhibit;
    if (!inhibit) s_last_active_us = esp_timer_get_time();
}

bool power_woke_by_confirm(void) { return s_woke_confirm; }
bool power_woke_by_back(void)    { return s_woke_back; }

bool power_tick(void)
{
    s_woke_confirm = false;
    s_woke_back = false;

    if (s_sleeping) return false;   /* 不会重入（单线程主循环） */
    if (s_inhibit) { power_feed(); return false; }   /* 对时期间禁止休眠，避免与 WiFi 冲突 */

    /* SoftAP 配网期绝不能睡：休眠会同时断掉 AP 射频 + DNS + HTTP，手机连上后
     * 30s 空闲即掉线、配网页打不开、凭证存不下来。配网结束（存好凭证重启）前一直保持唤醒。 */
    if (wifi_port_is_provisioning()) { power_feed(); return false; }

    int64_t idle_us = esp_timer_get_time() - s_last_active_us;
    if (idle_us < (int64_t)IDLE_MS * 1000) return false;

    /* ---- 进入 light sleep ---- */
    ESP_LOGI(TAG, "idle %lldms -> light sleep", (long long)(idle_us / 1000));
    oled_ui_set_power(false);       /* OLED 0xAE 睡眠 */
    drv2605_set_enabled(false);     /* ★IO7 拉低：DRV2605 掉电，休眠不常开省电 */

    /* 闹钟：用本地 RTC 时间算距下次闹钟秒数，设精确唤醒（休眠中到点也能振）
     * 无闹钟或太远(>12h)则不设，避免定时器溢出。 */
    int alarm_s = alarm_seconds_until_next();
    if (alarm_s > 0 && alarm_s < 12 * 3600) {
        esp_sleep_enable_timer_wakeup((uint64_t)alarm_s * 1000000ULL);
        ESP_LOGI(TAG, "alarm armed in %ds", alarm_s);
    } else {
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    }
    esp_err_t err = esp_light_sleep_start();   /* 阻塞直到按键/闹钟唤醒 */
    if (err != ESP_OK) {
        /* sleep reject（如 BLE/WiFi 活动未允许休眠）：恢复显示，稍后重试 */
        ESP_LOGW(TAG, "light sleep rejected: %s", esp_err_to_name(err));
        drv2605_wake();              /* 没睡成，恢复 DRV */
        oled_ui_set_power(true);
        power_feed();
        return false;
    }

    /* ---- 唤醒源判定（确定性方案）----
     * CONFIRM(GPIO3) 是 RTC GPIO，wakeup status 里必有 bit3 → 亮屏。
     * BACK(GPIO10) 非 RTC 脚，不进 wakeup status；故只要"不是明确的 CONFIRM"，
     * 一律按 BACK(米家) 处理——不亮屏、执行米家后回睡。
     * 这样不依赖 GPIO10 的 mask 位，IO3/IO10 绝不会混淆。 */
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    uint64_t gpio_mask = (cause == ESP_SLEEP_WAKEUP_GPIO)
                         ? esp_sleep_get_gpio_wakeup_status() : 0;
    bool by_conf = !!(gpio_mask & (1ULL << CONFIRM_GPIO)) ||
                   (gpio_mask == 0 && cause == ESP_SLEEP_WAKEUP_GPIO &&
                    gpio_get_level(CONFIRM_GPIO) == 0);
    bool by_timer = (cause == ESP_SLEEP_WAKEUP_TIMER);
    s_woke_confirm = by_conf;
    s_woke_back = !by_conf && !by_timer;

    /* ★唤醒即恢复 DRV2605：EN 拉高 + 重写寄存器（休眠掉电后配置丢失）。
     *   闹钟定时器唤醒要立刻振动，必须先恢复；CONFIRM/BACK 同理。 */
    drv2605_wake();

    ESP_LOGI(TAG, "woke: cause=%d mask=0x%llx -> %s",
             cause, (unsigned long long)gpio_mask,
             by_conf ? "CONFIRM/light-on" : (by_timer ? "TIMER/alarm" : "BACK/mijia"));

    if (by_timer) {
        /* 闹钟到点：休眠中被 RTC 定时器唤醒 → 满幅 3 下节奏振动。
         * DRV2605 已由 drv2605_wake() 恢复供电+寄存器，可以正常驱动。 */
        ESP_LOGI(TAG, "alarm timer woke -> full-strength 3 vibes");
        drv2605_alarm();
        alarm_mark_fired();   /* 防主循环 alarm_tick() 同分钟再振一次 */
        oled_ui_set_power(true);
        power_feed();
    } else if (by_conf) {
        oled_ui_set_power(true);    /* CONFIRM：亮屏 */
        power_feed();
    } else {
        /* BACK（或任何非 CONFIRM 唤醒）：不亮屏，等松开后主循环执行米家并回睡 */
        while (gpio_get_level(BACK_GPIO) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

/** 手动锁屏（CONFIRM 键在亮屏时按下调用）：立即息屏进 light sleep。 */
void power_lock_now(void)
{
    if (s_sleeping) return;
    ESP_LOGI(TAG, "manual lock -> light sleep");
    oled_ui_set_power(false);
    drv2605_set_enabled(false);     /* ★IO7 拉低：休眠期间 DRV2605 掉电省电 */

    /* ★闹钟定时器唤醒：手动锁屏也必须能被闹钟唤醒（此前只有 power_tick 设了，
     *   导致手动锁屏后闹钟永不响）。用本地 RTC 算距下次闹钟秒数。 */
    int alarm_s = alarm_seconds_until_next();
    if (alarm_s > 0 && alarm_s < 12 * 3600) {
        esp_sleep_enable_timer_wakeup((uint64_t)alarm_s * 1000000ULL);
        ESP_LOGI(TAG, "lock: alarm armed in %ds", alarm_s);
    } else {
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    }

    esp_err_t err = esp_light_sleep_start();
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    uint64_t gpio_mask = (cause == ESP_SLEEP_WAKEUP_GPIO)
                         ? esp_sleep_get_gpio_wakeup_status() : 0;
    bool by_conf = !!(gpio_mask & (1ULL << CONFIRM_GPIO)) ||
                   (gpio_mask == 0 && cause == ESP_SLEEP_WAKEUP_GPIO &&
                    gpio_get_level(CONFIRM_GPIO) == 0);
    bool by_timer = (cause == ESP_SLEEP_WAKEUP_TIMER);
    s_woke_confirm = by_conf;
    s_woke_back = !by_conf && !by_timer;

    drv2605_wake();              /* ★唤醒恢复 DRV2605（EN + 寄存器） */

    ESP_LOGI(TAG, "lock woke: cause=%d mask=0x%llx -> %s", cause,
             (unsigned long long)gpio_mask,
             by_conf ? "CONFIRM" : (by_timer ? "TIMER" : "BACK/mijia"));

    if (by_timer) {
        /* ★手动锁屏态下闹钟到点：满幅 3 下振动（DRV2605 已 wake 恢复） */
        ESP_LOGI(TAG, "lock: alarm timer woke -> full-strength 3 vibes");
        drv2605_alarm();
        alarm_mark_fired();   /* 防主循环重复振 */
        oled_ui_set_power(true);
    } else if (by_conf) {
        oled_ui_set_power(true);   /* CONFIRM：亮屏 */
        while (gpio_get_level(CONFIRM_GPIO) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    } else {
        while (gpio_get_level(BACK_GPIO) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "lock sleep rejected: %s", esp_err_to_name(err));
        drv2605_wake();              /* 没睡成，恢复 DRV */
        oled_ui_set_power(true);
    }
    power_feed();
}
