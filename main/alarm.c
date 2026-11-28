/**
 * @file alarm.c
 * @brief 振动闹钟：NVS 存开关/时/分，主循环轮询到点触发振动
 */
#include "alarm.h"

#include <time.h>
#include "nvs.h"
#include "esp_log.h"
#include "drv2605.h"

#define NVS_NS   "pwcfg"
#define KEY_EN   "alm_en"
#define KEY_HOUR "alm_h"
#define KEY_MIN  "alm_m"

static const char *TAG = "alarm";
static bool s_fired_today = false;

alarm_cfg_t alarm_get(void)
{
    alarm_cfg_t c = { .enabled = false, .hour = 7, .min = 0 };
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return c;
    uint8_t en = 0;
    if (nvs_get_u8(h, KEY_EN, &en) == ESP_OK) c.enabled = (en != 0);
    uint8_t v = 0;
    if (nvs_get_u8(h, KEY_HOUR, &v) == ESP_OK) c.hour = v;
    if (nvs_get_u8(h, KEY_MIN,  &v) == ESP_OK) c.min  = v;
    nvs_close(h);
    return c;
}

void alarm_set(alarm_cfg_t c)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, KEY_EN,   c.enabled ? 1 : 0);
    nvs_set_u8(h, KEY_HOUR, (uint8_t)c.hour);
    nvs_set_u8(h, KEY_MIN,  (uint8_t)c.min);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "set: en=%d %02d:%02d", c.enabled, c.hour, c.min);
}

int alarm_seconds_until_next(void)
{
    alarm_cfg_t c = alarm_get();
    if (!c.enabled) return -1;

    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    int cur_s = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    int tgt_s = c.hour * 3600 + c.min * 60;
    int delta = tgt_s - cur_s;
    if (delta <= 0) delta += 24 * 3600;   /* 已过则等明天 */
    return delta;
}

bool alarm_tick(int hour, int min)
{
    static int last_min = -1;
    if (min != last_min) {
        last_min = min;
        s_fired_today = false;   /* 跨过一分钟即可重新触发（简化，防重复靠分钟粒度） */
    }
    alarm_cfg_t c = alarm_get();
    if (!c.enabled) return false;
    if (hour == c.hour && min == c.min && !s_fired_today) {
        s_fired_today = true;
        ESP_LOGI(TAG, "FIRE %02d:%02d -> full-strength 3 vibes", hour, min);
        drv2605_alarm();
        return true;
    }
    return false;
}

void alarm_mark_fired(void)
{
    s_fired_today = true;
}
