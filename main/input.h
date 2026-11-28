/**
 * @file input.h
 * @brief 旋钮 + 按键输入（轮询式，带事件队列）
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    INPUT_NONE = 0,
    INPUT_PRESS,      /* ENC_BTN(旋钮按下) 短按 */
    INPUT_HOLD,       /* ENC_BTN(旋钮按下) 长按 >= 1s */
    INPUT_CONFIRM,    /* CONFIRM(GPIO3) 短按 = 锁屏/唤醒键 */
    INPUT_ENC_CW,     /* 旋钮顺时针 */
    INPUT_ENC_CCW,    /* 旋钮逆时针 */
    INPUT_BACK_PRESS, /* BACK 短按 -> 米家单击 */
    INPUT_BACK_HOLD,  /* BACK 长按 >= 1s -> 米家长按 */
} input_event_t;

void input_init(void);

/** 扫描一次硬件，把事件压入内部队列。建议 20ms 调用一次。 */
void input_scan(void);

/** 从队列取一个事件；无事件返回 INPUT_NONE。 */
input_event_t input_poll(void);

#ifdef __cplusplus
}
#endif
