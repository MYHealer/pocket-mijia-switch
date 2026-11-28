/**
 * @file main.c
 * @brief pocket watch 米家开关：时间页 + 米家单击/长按 + 振动开关
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_private/brownout.h"   /* esp_brownout_disable：全程关闭 BOD 复位 */
#include "driver/uart.h"

#include "miot_config.h"
#include "wifi_port.h"
#include "i2c_bus.h"
#include "oled_ui.h"
#include "drv2605.h"
#include "input.h"
#include "power.h"
#include "alarm.h"
#include "ble_switch.h"

static const char *TAG = "pmj_main";

static bool s_mijia_on = true;
static bool s_vib_on   = true;
static bool s_in_menu  = false;
static bool s_oled_ok  = false;
static int  s_menu_idx = 0;
static int  s_menu_page = 0;   /* 0=MAIN 1=TIMESYNC 2=ALARM */
static bool s_editing = false; /* ALARM 子菜单：编辑态（旋钮改值） */
static bool s_reset_confirm = false; /* RESET AP 二次确认标志 */
static alarm_cfg_t s_edit_cfg; /* 编辑态临时值，退出时才写 NVS */
#define MAIN_MENU_COUNT 5
#define SYNC_MENU_COUNT 1
#define ALARM_MENU_COUNT 3

static void refresh_idle(void)
{
    if (!s_oled_ok) return;
    if (wifi_port_is_provisioning()) {
        oled_ui_show_provision();
        return;
    }
    int h, m, y, mo, d, w;
    wifi_port_get_time(&h, &m, &y, &mo, &d, &w);
    oled_ui_show_time(h, m, y, mo, d,
                      wifi_port_time_synced(),
                      wifi_port_is_connected(),
                      s_mijia_on, s_vib_on);
}

static int menu_count(void)
{
    if (s_menu_page == 0) return MAIN_MENU_COUNT;
    if (s_menu_page == 1) return SYNC_MENU_COUNT;
    return ALARM_MENU_COUNT;
}

static void refresh_menu(void)
{
    if (!s_oled_ok) return;
    char b0[24], b1[24], b2[24];
    const char *items[5];
    const char *title;
    int count;

    if (s_menu_page == 0) {
        snprintf(b0, sizeof(b0), "MIJIA:%s", s_mijia_on ? "ON" : "OFF");
        snprintf(b1, sizeof(b1), "VIBE:%s",  s_vib_on   ? "ON" : "OFF");
        items[0] = b0; items[1] = b1; items[2] = "TIME SYNC"; items[3] = "ALARM";
        items[4] = s_reset_confirm ? "PRESS AGAIN!" : "RESET AP";
        title = "SETTINGS"; count = MAIN_MENU_COUNT;
    } else if (s_menu_page == 1) {
        items[0] = "SYNC NOW";
        title = "TIME SYNC"; count = SYNC_MENU_COUNT;
    } else {
        /* ★编辑态显示临时值 s_edit_cfg，非编辑态才显示 NVS 持久化值。
         *   否则拧旋钮改了 hour/min 但屏幕读 alarm_get() 仍是旧值，
         *   表现为"闹钟无法选时间"。 */
        alarm_cfg_t a = s_editing ? s_edit_cfg : alarm_get();
        snprintf(b0, sizeof(b0), "ALARM:%s", a.enabled ? "ON" : "OFF");
        snprintf(b1, sizeof(b1), "HOUR:%02d", a.hour);
        snprintf(b2, sizeof(b2), "MIN :%02d", a.min);
        items[0] = b0; items[1] = b1; items[2] = b2;
        title = s_editing ? "ALARM EDIT" : "ALARM"; count = ALARM_MENU_COUNT;
    }
    oled_ui_show_menu(title, items, count, s_menu_idx, s_mijia_on, s_vib_on);
}

static void do_click(void)
{
    if (s_mijia_on) ble_switch_button_press();
    if (s_vib_on)   drv2605_play_click();
}

static void do_hold(void)
{
    if (s_mijia_on) ble_switch_button_hold();
    if (s_vib_on)   drv2605_play_click();
}

/* 旋钮转动的触觉反馈：20ms 轮询下一转多格事件很密，做最小节流 */
static int64_t s_last_enc_vib_us = 0;
static void vib_encoder(void)
{
    if (!s_vib_on) return;
    int64_t now = esp_timer_get_time();
    if (now - s_last_enc_vib_us < 60000) return;   /* 60ms */
    s_last_enc_vib_us = now;
    drv2605_play_click();
}

/* ---- 本地串口调试后门：复用 UART0 console，不新增引脚、不打印敏感信息 ---- */
#define DBG_UART UART_NUM_0
static char s_dbg_buf[128];
static int  s_dbg_len = 0;

static void dbg_feed(uint8_t ch)
{
    if (ch == '\n' || ch == '\r') {
        s_dbg_buf[s_dbg_len] = '\0';
        const char *cmd = s_dbg_buf;
        if (strcmp(cmd, "help") == 0) {
            printf("\r\n[PMJ] help|status|click|hold|vibe|vibeon|dc|dcoff|restart\r\n");
        } else if (strcmp(cmd, "status") == 0) {
            printf("\r\n[PMJ] prov=%d wifi=%d ntp=%d mijia=%d vibe=%d menu=%d idx=%d\r\n",
                   wifi_port_is_provisioning(), wifi_port_is_connected(),
                   wifi_port_time_synced(), s_mijia_on, s_vib_on,
                   s_in_menu, s_menu_idx);
        } else if (strcmp(cmd, "click") == 0) {
            do_click();
            printf("\r\n[PMJ] click sent\r\n");
        } else if (strcmp(cmd, "hold") == 0) {
            do_hold();
            printf("\r\n[PMJ] hold sent\r\n");
        } else if (strcmp(cmd, "vibe") == 0) {
            drv2605_play_click();
            printf("\r\n[PMJ] vibe\r\n");
        } else if (strcmp(cmd, "vibeon") == 0) {
            drv2605_rtp_test(3000);     /* 持续满幅 3 秒，诊断用 */
            printf("\r\n[PMJ] vibeon done\r\n");
        } else if (strcmp(cmd, "dc") == 0) {
            drv2605_dc_on();            /* ERM 开环满幅：OUT+ 约 2.5V DC */
            printf("\r\n[PMJ] DC ON - measure OUT+ to GND\r\n");
        } else if (strcmp(cmd, "dcoff") == 0) {
            drv2605_dc_off();
            printf("\r\n[PMJ] DC OFF\r\n");
        } else if (strcmp(cmd, "restart") == 0) {
            printf("\r\n[PMJ] restart\r\n");
            esp_restart();
        } else if (cmd[0]) {
            printf("\r\n[PMJ] unknown: %s\r\n", cmd);
        }
        s_dbg_len = 0;
    } else if (s_dbg_len < (int)sizeof(s_dbg_buf) - 1) {
        s_dbg_buf[s_dbg_len++] = (char)ch;
    }
}

static void dbg_poll(void)
{
    uint8_t ch;
    int n;
    /* ★只用 UART0：USB JTAG 已被 secondary console 独占，从 app 再调
     *   usb_serial_jtag_read_bytes() 会与之并发访问底层 ring buffer，
     *   触发 xt_unhandled_exception panic（每几秒重启一次，疑似"卡 NTP"）。
     *   命令通道从 COM14 进不来是已知限制，不影响系统稳定。 */
    while ((n = uart_read_bytes(DBG_UART, &ch, 1, 0)) > 0) {
        dbg_feed(ch);
    }
}

void app_main(void)
{
    /* ★全程关闭 BOD 复位：这块板标准 3V3 下仍周期性误触发 Brownout，
     *   每几秒 rst:0x3 重启打断 BLE 广播 → 米家永远扫不到。外部供电已保证，
     *   不需要片内欠压保护。 */
    esp_brownout_disable();

    /* NVS 必须先起，store/fcnt 依赖 */
    ESP_ERROR_CHECK(pmj_config_init());

    s_mijia_on = wifi_port_config_get_bool("mijia_on", true);
    s_vib_on   = wifi_port_config_get_bool("vib_on",   true);

    /* ===== 严格串行启动：射频/耗电操作一个完成再下一个，避免并行竞态与电流叠加 ===== */

    /* 1) WiFi driver 预热（只 init，不开射频） */
    wifi_port_init();

    /* 2) I2C + OLED，先显示开机画面 */
    i2c_master_bus_handle_t bus = NULL;
    if (i2c_bus_init(&bus) == ESP_OK) {
        if (oled_ui_init(bus) == ESP_OK) {
            s_oled_ok = true;
            if (wifi_port_is_provisioning()) oled_ui_show_provision();
            else oled_ui_show_startup("PMJ Switch v1.0");
        } else {
            ESP_LOGE(TAG, "OLED init failed");
        }
    } else {
        ESP_LOGE(TAG, "I2C bus init failed");
    }

    /* 3) 串行对时：有凭据时开 WiFi→SNTP→关 WiFi，阻塞完成（此时 BLE 未起，无 2.4G 竞态） */
    if (!wifi_port_is_provisioning()) {
        /* ★电池冷启动：先空转 1.5s 让 LDO 输出/电池电压从开机跌落中恢复，
         *   再开 WiFi 射频。否则 WiFi 校准+发射尖峰叠加冷启动跌落，电池直接
         *   把 3V3 拉垮 → 系统起不来。这段时间 OLED 已亮、功耗很低。 */
        vTaskDelay(pdMS_TO_TICKS(1500));
        oled_ui_show_startup("SYNCING...");
        power_inhibit_sleep(true);
        wifi_port_timesync_once();
        power_inhibit_sleep(false);
        ESP_LOGI(TAG, "boot timesync done, WiFi off");
    }

    /* 4) 串行初始化 DRV2605（WiFi 已关，EN 浪涌无叠加） */
    if (bus && drv2605_init(bus) != ESP_OK) {
        ESP_LOGE(TAG, "DRV2605 init failed (vibration disabled)");
    }

    /* 5) 串行启动 BLE（WiFi 已关、DRV2605 已稳，最后起广播） */
    ble_switch_start();

    /* 6) 输入/电源/调试通道 */
    input_init();
    power_init();

    esp_err_t dbg_err = uart_driver_install(DBG_UART, 256, 0, 0, NULL, 0);
    if (dbg_err == ESP_OK) {
        uart_config_t ucfg = {
            .baud_rate = 115200,
            .data_bits = UART_DATA_8_BITS,
            .parity    = UART_PARITY_DISABLE,
            .stop_bits = UART_STOP_BITS_1,
            .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        };
        uart_param_config(DBG_UART, &ucfg);
    } else if (dbg_err == ESP_ERR_INVALID_STATE) {
        ESP_LOGI(TAG, "UART0 console active, reuse for debug cmds");
    }
    printf("\r\n[PMJ] debug ready: help|status|click|hold|vibe|vibeon|restart\r\n");

    refresh_idle();
    int tick = 0;
    int64_t s_woke_at_us = 0;   /* 最近一次唤醒时刻，用于抑制唤醒瞬间的 CONFIRM 松开事件 */
    while (1) {
        bool was_menu = s_in_menu;
        bool changed = false;

        /* 闲置超时自动息屏进 light sleep；唤醒后返回 true，强制刷新显示 */
        bool woke = power_tick();
        if (woke) {
            s_woke_at_us = esp_timer_get_time();
            if (power_woke_by_back()) {
                /* BACK 唤醒：不亮屏，仅触发米家单击+振动，随后立即回睡 */
                ESP_LOGI(TAG, "BACK wake -> mijia click begin (stack free=%d)",
                         uxTaskGetStackHighWaterMark(NULL));
                if (s_vib_on) drv2605_play_click();
                if (s_mijia_on) ble_switch_button_press();
                ESP_LOGI(TAG, "BACK wake -> mijia click done");
                vTaskDelay(pdMS_TO_TICKS(300));  /* 等振动波形播完 */
                continue;
            }
            changed = true;              /* CONFIRM/闹钟唤醒：刷新显示 */
            s_in_menu = false;
        }

        input_scan();
        input_event_t ev;
        bool got_input = false;
        while ((ev = input_poll()) != INPUT_NONE) {
            got_input = true;

            /* CONFIRM = 锁屏/唤醒键 */
            if (ev == INPUT_CONFIRM) {
                /* 抑制刚唤醒瞬间的 CONFIRM 松开事件，避免"亮屏后马上息屏" */
                if (esp_timer_get_time() - s_woke_at_us < 600000) {
                    break;   /* 忽略这次，不锁屏 */
                }
                if (s_vib_on) drv2605_play_click();   /* CONFIRM 振动反馈 */
                power_lock_now();        /* 阻塞睡->唤醒，返回后刷新 */
                changed = true;
                s_woke_at_us = esp_timer_get_time();  /* 更新，抑制 power_lock_now 唤醒后的松开事件 */
                break;
            }

            /* 菜单内 PUSH（确认）也给振动反馈；非菜单态 do_click 已含振动 */
            if (ev == INPUT_PRESS && s_vib_on && s_in_menu) drv2605_play_click();

            if (!s_in_menu) {
                switch (ev) {
                    case INPUT_ENC_CW:
                    case INPUT_ENC_CCW:
                        vib_encoder();              /* 转动进入菜单也给反馈 */
                        s_in_menu = true;
                        s_menu_idx = 0;
                        s_menu_page = 0;
                        s_editing = false;
                        changed = true;
                        break;
                    case INPUT_PRESS:
                    case INPUT_BACK_PRESS:
                        do_click();
                        break;
                    case INPUT_HOLD:
                    case INPUT_BACK_HOLD:
                        do_hold();
                        break;
                    default:
                        break;
                }
            } else {
                int n = menu_count();
                switch (ev) {
                    case INPUT_ENC_CW:
                        vib_encoder();
                        if (s_editing) {
                            /* 编辑态：只改内存临时值，退出时才写 NVS（省资源） */
                            if (s_menu_idx == 1) s_edit_cfg.hour = (s_edit_cfg.hour + 1) % 24;
                            else if (s_menu_idx == 2) s_edit_cfg.min = (s_edit_cfg.min + 1) % 60;
                            else s_edit_cfg.enabled = !s_edit_cfg.enabled;
                        } else if (s_menu_idx < n - 1) {
                            s_menu_idx++;                       /* 到头停，不 wrap */
                            s_reset_confirm = false;            /* 换项即取消 RESET 确认 */
                        }
                        changed = true;
                        break;
                    case INPUT_ENC_CCW:
                        vib_encoder();
                        if (s_editing) {
                            if (s_menu_idx == 1) s_edit_cfg.hour = (s_edit_cfg.hour + 23) % 24;
                            else if (s_menu_idx == 2) s_edit_cfg.min = (s_edit_cfg.min + 59) % 60;
                            else s_edit_cfg.enabled = !s_edit_cfg.enabled;
                        } else if (s_menu_idx > 0) {
                            s_menu_idx--;                       /* 到头停，不 wrap */
                            s_reset_confirm = false;            /* 换项即取消 RESET 确认 */
                        }
                        changed = true;
                        break;
                    case INPUT_PRESS:
                        if (s_menu_page == 0) {
                            /* 主菜单 */
                            if (s_menu_idx == 0) {
                                s_mijia_on = !s_mijia_on;
                                wifi_port_config_set_bool("mijia_on", s_mijia_on);
                            } else if (s_menu_idx == 1) {
                                s_vib_on = !s_vib_on;
                                wifi_port_config_set_bool("vib_on", s_vib_on);
                            } else if (s_menu_idx == 2) {
                                s_menu_page = 1; s_menu_idx = 0; s_editing = false;  /* 进 TIME SYNC */
                            } else if (s_menu_idx == 3) {
                                s_menu_page = 2; s_menu_idx = 0; s_editing = false;  /* 进 ALARM */
                            } else {
                                /* RESET AP：二次确认，防误触清掉配网 */
                                if (!s_reset_confirm) {
                                    s_reset_confirm = true;   /* 等第二次按下，菜单项显示 PRESS AGAIN */
                                } else {
                                    wifi_port_reset_config();   /* 清 pwcfg 凭据+配置 */
                                    esp_restart();              /* 重启进 SoftAP 配网 */
                                }
                            }
                        } else if (s_menu_page == 1) {
                            /* TIME SYNC：立即对时 */
                            oled_ui_show_startup("SYNCING...");
                            power_inhibit_sleep(true);
                            wifi_port_timesync_once();
                            power_inhibit_sleep(false);
                        } else {
                            /* ALARM：PUSH 进入/退出编辑态 */
                            if (!s_editing) {
                                /* 进入编辑：拷贝当前值到临时区 */
                                s_edit_cfg = alarm_get();
                                if (s_menu_idx == 0) {
                                    /* 开/关即时生效，无需编辑态 */
                                    s_edit_cfg.enabled = !s_edit_cfg.enabled;
                                    alarm_set(s_edit_cfg);
                                } else {
                                    s_editing = true;   /* 时/分：进编辑态 */
                                }
                            } else {
                                /* 退出编辑：一次性写 NVS */
                                alarm_set(s_edit_cfg);
                                s_editing = false;
                            }
                        }
                        changed = true;
                        break;
                    case INPUT_BACK_PRESS:
                        /* BACK 在菜单内 = 返回上级（不触发米家） */
                        if (s_editing) {
                            alarm_set(s_edit_cfg);   /* 退出编辑：保存临时值 */
                            s_editing = false;
                        } else if (s_menu_page == 0) {
                            s_in_menu = false;
                        } else {
                            s_menu_page = 0; s_menu_idx = 0;
                        }
                        changed = true;
                        break;
                    default:
                        break;
                }
            }
        }
        if (got_input) power_feed();

        dbg_poll();

        /* 振动闹钟：到点轻提醒一次（仅时间已同步时） */
        if (wifi_port_time_synced()) {
            int ah, am, ay, amo, ad, aw;
            wifi_port_get_time(&ah, &am, &ay, &amo, &ad, &aw);
            alarm_tick(ah, am);
        }

        if (s_in_menu) {
            if (changed || !was_menu) refresh_menu();
        } else {
            if (tick % 50 == 0 || was_menu) refresh_idle();
            tick++;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
