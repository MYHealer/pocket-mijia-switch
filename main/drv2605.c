/**
 * @file drv2605.c
 * @brief DRV2605L 驱动（内部触发 + LRA库波形，复用共享 I2C）
 *        执行器：0916 X轴 LRA，谐振 130Hz（LRARESON=0x4E）
 */
#include "drv2605.h"

#include <string.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "haptic_waveforms.h"

#define DRV_EN_GPIO   GPIO_NUM_7
#define DRV_ADDR      0x5A

/* 寄存器（地址取自 Adafruit_DRV2605.h / TI DRV2605L datasheet） */
#define REG_STATUS     0x00
#define REG_MODE       0x01
#define REG_RTPIN      0x02
#define REG_LIBRARY    0x03
#define REG_WAVESEQ1   0x04   /* 原误名 REG_WAVEFORM，实为波形序列槽1 */
#define REG_WAVESEQ2   0x05
#define REG_GO         0x0C
#define REG_OVERDRIVE  0x0D
#define REG_SUSTAINPOS 0x0E
#define REG_SUSTAINNEG 0x0F
#define REG_BREAK      0x10
#define REG_AUDIOMAX   0x13
#define REG_RATEDV     0x16   /* 额定电压（LRA 闭环幅度基准） */
#define REG_CLAMPV     0x17   /* 钳位电压 */
#define REG_FEEDBACK   0x1A   /* bit7=N_ERM_LRA，1=LRA */
#define REG_CONTROL1   0x1B   /* bit7=1 = LRA 模式 */
#define REG_CONTROL2   0x1C
#define REG_CONTROL3   0x1D   /* bit5=ERM_OPEN_LOOP，LRA 必须为 0（闭环） */
#define REG_CONTROL4   0x1E   /* bit5-4=AUTO_CAL_TIME, bit7-6=ZC_DET_TIME */
#define REG_OL_LRA     0x20   /* OL_LRA_PERIOD[6:0]：LRA开环驱动周期 */
#define REG_LRARESON   0x22   /* LRA 谐振周期（闭环报告值） */

#define MODE_RESET    0x80   /* bit7 自清零复位 */
#define MODE_INT_TRIG 0x00
#define MODE_AUTOCAL  0x07   /* 自动校准模式 */
/* Adafruit: 库 0=Empty，1~5=ERM，6=LRA。
 * 原代码 LIB_LRA_A=0x00 是空库，GO=1 时无任何波形输出——这是不振的首因。 */
#define LIB_LRA       6
#define EFF_LRA_CLICK 1      /* LRA 库效果1：强点击（库6 波形表） */

/* 输出幅度：按键/旋钮用限流值防累积电流重启；闹钟短时满幅确保可感知 */
#define RATEDV_LIMITED 0x70
#define RATEDV_FULL    0x99

static const char *TAG = "drv2605";
static i2c_master_dev_handle_t s_dev = NULL;

static void wr(uint8_t reg, uint8_t val)
{
    if (!s_dev) return;
    uint8_t b[2] = {reg, val};
    i2c_bus_lock();
    esp_err_t err = i2c_master_transmit(s_dev, b, sizeof(b), 100);
    i2c_bus_unlock();
    if (err != ESP_OK) ESP_LOGW(TAG, "wr 0x%02X: %s", reg, esp_err_to_name(err));
}

/* 读单字节：用于读-改-写保留未涉及的配置位。失败返回 0（probe 已保证链路通）。 */
static uint8_t rd(uint8_t reg)
{
    if (!s_dev) return 0;
    uint8_t val = 0;
    i2c_bus_lock();
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, &val, 1, 100);
    i2c_bus_unlock();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "rd 0x%02X: %s", reg, esp_err_to_name(err));
        return 0;
    }
    return val;
}

void drv2605_set_enabled(bool on)
{
    gpio_set_level(DRV_EN_GPIO, on ? 1 : 0);
}

void drv2605_play_click(void)
{
    /* EN 恒高，且不受 s_dev 状态影响 */
    drv2605_set_enabled(true);
    if (!s_dev) return;
    vTaskDelay(pdMS_TO_TICKS(20));          /* HZ=100，2ms 取整为 0 */
    /* 回退到验证过能震的 ROM 库 + GO 触发（开环 LRA，OL_LRA_PERIOD=130Hz）。
     * RTP 8kHz 忙等推送在 400kHz I2C 下实际达不到，波形频率错乱 → 不震。 */
    wr(REG_WAVESEQ1, EFF_LRA_CLICK);
    wr(REG_WAVESEQ2, 0x00);
    wr(REG_GO, 0x01);
}

void drv2605_stop(void)
{
    wr(REG_GO, 0x00);
}

/* 闹钟：规律振动 n 下，独立任务非阻塞执行（每次 click + 400ms 间隔） */
static void alarm_vibe_task(void *arg)
{
    int times = (int)(intptr_t)arg;
    for (int i = 0; i < times; i++) {
        drv2605_play_click();
        vTaskDelay(pdMS_TO_TICKS(400));   /* HZ=100，400ms=4 tick */
    }
    vTaskDelete(NULL);
}

void drv2605_play_pattern(int times)
{
    if (times < 1) times = 1;
    if (times > 10) times = 10;
    xTaskCreate(alarm_vibe_task, "alm_vibe", 2048, (void *)(intptr_t)times, 1, NULL);
}

/* 闹钟专用：满幅 3 下 + 紧凑节奏（400ms/下），确保用户能感觉到。
 * 按键/旋钮仍用限流 0x70，闹钟是低频短时事件，满幅不会持续拉低电压。
 * 结束后恢复 0x70，避免后续按键电流过大。 */
static void alarm_full_task(void *arg)
{
    (void)arg;
    drv2605_set_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(20));
    wr(REG_RATEDV, RATEDV_FULL);      /* 临时满幅 */
    for (int i = 0; i < 3; i++) {
        wr(REG_WAVESEQ1, EFF_LRA_CLICK);
        wr(REG_WAVESEQ2, 0x00);
        wr(REG_GO, 0x01);
        vTaskDelay(pdMS_TO_TICKS(400));   /* 节奏：400ms/下 */
    }
    wr(REG_RATEDV, RATEDV_LIMITED);   /* 恢复限流，避免后续按键电流过大 */
    vTaskDelete(NULL);
}

void drv2605_alarm(void)
{
    xTaskCreate(alarm_full_task, "alm_full", 2048, NULL, 1, NULL);
}

/* 诊断：RTP 模式满幅持续驱动，绕开 ROM 库与 GO 触发。
 * 保持 LRA 开环(CONTROL3 bit0=1)，只把 MODE 切到 5(RTP)，
 * 然后往 RTPIN(0x02) 写满幅 0xFF。开环 LRA 会以 OL_LRA_PERIOD(130Hz) 持续振荡。
 * 结束后回内部触发模式、RTPIN=0x80(双向中点=停)。 */
void drv2605_rtp_test(uint32_t ms)
{
    if (!s_dev) return;
    drv2605_set_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(20));
    wr(REG_MODE, 0x05);                    /* RTP 模式 */
    wr(REG_RTPIN, 0xFF);                   /* 满幅正向驱动 */
    ESP_LOGI(TAG, "RTP test: mode=0x%02X rtp=0x%02X for %ums",
             rd(REG_MODE), rd(REG_RTPIN), (unsigned)ms);
    vTaskDelay(pdMS_TO_TICKS(ms));
    wr(REG_RTPIN, 0x80);                   /* 双向中点 = 停 */
    wr(REG_MODE, MODE_INT_TRIG);           /* 回内部触发 */
}

/* 直流自检：ERM 开环 RTP 满幅。OUT+ 对 GND 输出约 2.5V 直流，万用表可读。
 * 与 LRA 130Hz 方波不同，这是静态电平，专门用来验证输出级/焊点是否通。 */
void drv2605_dc_on(void)
{
    if (!s_dev) return;
    drv2605_set_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(30));
    wr(REG_MODE, MODE_INT_TRIG);   /* 先回内部触发再改配置 */
    wr(REG_FEEDBACK, 0x28);        /* bit7=0 → ERM（不是 LRA） */
    wr(REG_CONTROL3, 0x00);        /* bit0=0 → 退出 LRA 开环 */
    wr(REG_MODE, 0x05);            /* RTP 模式 */
    wr(REG_RTPIN, 0xFF);           /* 满幅正向 → OUT+ 约 2.5V DC */
    ESP_LOGI(TAG, "DC ON: mode=0x%02X fb=0x%02X c3=0x%02X rtp=0x%02X (measure OUT+ to GND ~2.5V)",
             rd(REG_MODE), rd(REG_FEEDBACK), rd(REG_CONTROL3), rd(REG_RTPIN));
}

void drv2605_dc_off(void)
{
    if (!s_dev) return;
    wr(REG_RTPIN, 0x80);           /* 双向中点=停 */
    wr(REG_MODE, MODE_INT_TRIG);
    wr(REG_FEEDBACK, 0xA8);        /* 恢复 LRA */
    wr(REG_CONTROL3, 0x01);        /* 恢复 LRA 开环 130Hz */
    ESP_LOGI(TAG, "DC OFF: restored LRA open-loop");
}

/* 诊断：播放瞬间读回 MODE/GO/STATUS/EN，判断芯片是否真的在工作态 */
void drv2605_diag(void)
{
    if (!s_dev) { ESP_LOGE(TAG, "diag: s_dev=NULL"); return; }
    ESP_LOGI(TAG, "diag BEFORE: en=%d mode=0x%02X go=0x%02X st=0x%02X",
             gpio_get_level(DRV_EN_GPIO), rd(REG_MODE), rd(REG_GO), rd(REG_STATUS));
    wr(REG_WAVESEQ1, EFF_LRA_CLICK);
    wr(REG_WAVESEQ2, 0x00);
    wr(REG_GO, 0x01);
    vTaskDelay(pdMS_TO_TICKS(30));
    ESP_LOGI(TAG, "diag AFTER GO: en=%d mode=0x%02X go=0x%02X st=0x%02X lib=0x%02X",
             gpio_get_level(DRV_EN_GPIO), rd(REG_MODE), rd(REG_GO), rd(REG_STATUS), rd(REG_LIBRARY));
}

esp_err_t drv2605_init(i2c_master_bus_handle_t bus)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << DRV_EN_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,     /* 兜底：确保 EN 不会因浮空为 0 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) return err;

    drv2605_set_enabled(false);
    vTaskDelay(pdMS_TO_TICKS(20));
    drv2605_set_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(20));          /* EN 建立时间（≥2 tick，勿用 5ms=0tick） */
    ESP_LOGI(TAG, "EN(GPIO%d) level=%d after enable", DRV_EN_GPIO, gpio_get_level(DRV_EN_GPIO));

    err = i2c_bus_add_dev(bus, DRV_ADDR, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add dev 0x5A: %s (检查 EN/供电/5脚定义)",
                 esp_err_to_name(err));
        return err;
    }

    /* 探测：读 MODE 寄存器，确认器件挂在线上 */
    uint8_t reg = REG_MODE, val = 0;
    i2c_bus_lock();
    err = i2c_master_transmit_receive(s_dev, &reg, 1, &val, 1, 100);
    i2c_bus_unlock();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "probe 0x5A: %s (检查 EN/供电/5脚定义)",
                 esp_err_to_name(err));
        return err;
    }

    /* ===== LRA 开环模式（datasheet 8.5.4.2）=====
     * 闭环 autocal 对 0916 小 LRA 失败（DIAG_RESULT=1），输出饱和直流（OUT+=5V/OUT-=0V），
     * 无交流振荡 → 不震。改为开环：N_ERM_LRA=1 + LRA_OPEN_LOOP=1，
     * 驱动频率由 OL_LRA_PERIOD 直接给出，跳过失败的 autocal。 */
    wr(REG_MODE, MODE_INT_TRIG);                   /* 退出 standby */

    /* FEEDBACK: bit7=N_ERM_LRA=1(LRA), FB_BRAKE=2, LOOP_GAIN=2 */
    wr(REG_FEEDBACK, 0xA8);
    /* ★限流主手段：RATEDV 从满幅 0x99 降到 0x70（约 73%）。开环 LRA 的输出
     *   幅度正比于 RATEDV，H 桥电流随之线性下降 → 振动峰值电流显著减小，
     *   避免电池供电下电压跌落导致系统重启。 */
    wr(REG_RATEDV, RATEDV_LIMITED);
    /* ★钳位电压 0xAC→0x80：限制电荷泵/输出峰值电压，进一步削尖峰电流。 */
    wr(REG_CLAMPV, 0x80);

    /* CONTROL3: bit0=LRA_OPEN_LOOP=1（开环），bit5=ERM_OPEN_LOOP=0
     * 其余保持默认（0x80 是保留位常见上电值，这里直接用 0x01 更干净）*/
    wr(REG_CONTROL3, 0x01);
    /* ★CONTROL1: STARTUP_BOOST(bit7) 从 1 改 0，去掉启动瞬间过驱尖峰电流。
     *   bit4:2 OVERDRIVE_TIME 保持默认(0)，不加额外过驱。 */
    wr(REG_CONTROL1, 0x00);

    /* 130Hz → T=7692us → OL_LRA_PERIOD = 7692/98.46 ≈ 78 = 0x4E */
    wr(REG_OL_LRA, 0x4E);

    /* 库6（LRA 波形表）+ 序列 strong click */
    wr(REG_LIBRARY, LIB_LRA);
    wr(REG_WAVESEQ1, EFF_LRA_CLICK);
    wr(REG_WAVESEQ2, 0x00);
    wr(REG_RTPIN, 0x00);
    wr(REG_OVERDRIVE, 0x00);
    wr(REG_SUSTAINPOS, 0x00);
    wr(REG_SUSTAINNEG, 0x00);
    wr(REG_BREAK, 0x00);
    wr(REG_AUDIOMAX, 0x64);
    wr(REG_GO, 0x00);

    /* 读回确认：期望 lib=0x06 fb=0xA8 c3=0x01 ol=0x4E */
    ESP_LOGI(TAG, "DRV2605L init OK (LRA open-loop) mode=0x%02X lib=0x%02X fb=0x%02X "
             "c3=0x%02X ol=0x%02X st=0x%02X",
             rd(REG_MODE), rd(REG_LIBRARY), rd(REG_FEEDBACK),
             rd(REG_CONTROL3), rd(REG_OL_LRA), rd(REG_STATUS));
    return ESP_OK;
}
