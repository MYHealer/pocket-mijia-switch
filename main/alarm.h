/**
 * @file alarm.h
 * @brief 振动闹钟：NVS 存开关/时/分，主循环轮询到点触发 DRV2605L 振动
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool enabled;
    int hour;
    int min;
} alarm_cfg_t;

/** 读取闹钟配置（NVS "pwcfg"）。 */
alarm_cfg_t alarm_get(void);

/** 保存闹钟配置。 */
void alarm_set(alarm_cfg_t cfg);

/** 主循环每秒调用一次：到点且未触发过则播放振动，返回 true。 */
bool alarm_tick(int hour, int min);

/** 距下一次闹钟的秒数（基于本地 RTC 时间）；未启用返回 -1。
 *  供 light sleep 前设置 RTC 定时唤醒。 */
int alarm_seconds_until_next(void);

/** 标记本分钟闹钟已触发（休眠定时器唤醒振动后调用，防主循环重复振）。 */
void alarm_mark_fired(void);

#ifdef __cplusplus
}
#endif
