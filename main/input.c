/**
 * @file input.c
 * @brief 旋钮 AB 正交解码 + ENC_BTN/CONFIRM/BACK 短按长按（轮询式，20ms 调用）
 */
#include "input.h"

#include "driver/gpio.h"
#include "esp_timer.h"

/* ---- 引脚（来自 pocket watch 蓝本） ---- */
#define ENC_A_GPIO     GPIO_NUM_0
#define ENC_B_GPIO     GPIO_NUM_1
#define ENC_BTN_GPIO   GPIO_NUM_6
#define CONFIRM_GPIO   GPIO_NUM_3
#define BACK_GPIO      GPIO_NUM_10

#define HOLD_MS       1000
#define DEBOUNCE_MS   20

/* ---- 事件环形队列 ---- */
#define QUEUE_LEN 16
static input_event_t s_q[QUEUE_LEN];
static volatile int s_head, s_tail;

static void q_push(input_event_t e)
{
    int next = (s_tail + 1) % QUEUE_LEN;
    if (next == s_head) return;            /* 队列满，丢弃最旧策略：直接丢新事件 */
    s_q[s_tail] = e;
    s_tail = next;
}

input_event_t input_poll(void)
{
    if (s_head == s_tail) return INPUT_NONE;
    input_event_t e = s_q[s_head];
    s_head = (s_head + 1) % QUEUE_LEN;
    return e;
}

/* ---- 按键消抖/长按状态机 ---- */
typedef struct {
    bool raw_down;        /* 上次采样的原始电平是否按下 */
    bool pressed;         /* 已确认的稳定按下 */
    int64_t t_raw_change; /* 原始电平变化时刻(ms) */
    int64_t t_down;       /* 确认按下时刻(ms) */
    bool hold_reported;   /* 本次物理按压是否已上报 HOLD */
} btn_t;

static btn_t s_sel;      /* ENC_BTN（旋钮按下） */
static btn_t s_confirm;  /* CONFIRM（锁屏/唤醒键） */
static btn_t s_back;

/* 返回本次产生的事件 */
static input_event_t btn_update(btn_t *b, bool raw_down, int64_t now)
{
    input_event_t ev = INPUT_NONE;

    if (raw_down != b->raw_down) {
        b->raw_down = raw_down;
        b->t_raw_change = now;
    }
    if (now - b->t_raw_change >= DEBOUNCE_MS && raw_down != b->pressed) {
        b->pressed = raw_down;
        if (b->pressed) {
            b->t_down = now;
            b->hold_reported = false;
        } else if (!b->hold_reported) {
            ev = INPUT_PRESS;              /* 短按松开：只报一次 */
        }
    }
    if (b->pressed && !b->hold_reported && (now - b->t_down) >= HOLD_MS) {
        b->hold_reported = true;
        ev = INPUT_HOLD;                   /* 长按到点：只报一次 */
    }
    return ev;
}

/* ---- 旋钮正交解码 ---- */
static int s_enc_last;
static int s_enc_accum = 0;   /* 累计 delta，满 ±4 才走一格（照小电表降灵敏度） */
#define ENC_STEPS_PER_CLICK 4

static void enc_update(void)
{
    int a = gpio_get_level(ENC_A_GPIO) ? 1 : 0;
    int b = gpio_get_level(ENC_B_GPIO) ? 1 : 0;
    int cur = (a << 1) | b;
    static const int8_t table[16] = {
        0, -1,  1,  0,
        1,  0,  0, -1,
       -1,  0,  0,  1,
        0,  1, -1,  0
    };
    int8_t d = table[(s_enc_last << 2) | cur];
    s_enc_last = cur;

    s_enc_accum += d;
    if (s_enc_accum >= ENC_STEPS_PER_CLICK) {
        s_enc_accum = 0;
        q_push(INPUT_ENC_CW);
    } else if (s_enc_accum <= -ENC_STEPS_PER_CLICK) {
        s_enc_accum = 0;
        q_push(INPUT_ENC_CCW);
    }
}

void input_init(void)
{
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << ENC_A_GPIO) | (1ULL << ENC_B_GPIO) |
                        (1ULL << ENC_BTN_GPIO) | (1ULL << CONFIRM_GPIO) |
                        (1ULL << BACK_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in);

    s_head = s_tail = 0;
    s_sel = (btn_t){0};
    s_confirm = (btn_t){0};
    s_back = (btn_t){0};
    s_enc_last = ((gpio_get_level(ENC_A_GPIO) ? 1 : 0) << 1) |
                  (gpio_get_level(ENC_B_GPIO) ? 1 : 0);
}

/* main 循环里以 20ms 周期调用 */
void input_scan(void)
{
    int64_t now = esp_timer_get_time() / 1000;

    enc_update();

    bool sel_down = (gpio_get_level(ENC_BTN_GPIO) == 0);
    input_event_t e = btn_update(&s_sel, sel_down, now);
    if (e == INPUT_PRESS)      q_push(INPUT_PRESS);
    else if (e == INPUT_HOLD)  q_push(INPUT_HOLD);

    /* CONFIRM 独立成键：短按=锁屏/唤醒 */
    bool conf_down = (gpio_get_level(CONFIRM_GPIO) == 0);
    e = btn_update(&s_confirm, conf_down, now);
    if (e == INPUT_PRESS) q_push(INPUT_CONFIRM);

    bool back_down = (gpio_get_level(BACK_GPIO) == 0);
    e = btn_update(&s_back, back_down, now);
    if (e == INPUT_PRESS)      q_push(INPUT_BACK_PRESS);
    else if (e == INPUT_HOLD)  q_push(INPUT_BACK_HOLD);
}
