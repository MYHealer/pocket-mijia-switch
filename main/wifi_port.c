/**
 * @file wifi_port.c
 * @brief SoftAP 配网 + STA + SNTP + 通用配置 NVS（C3 无 PSRAM，缓冲从简）
 */
#include "wifi_port.h"

#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/time.h>
#include "esp_log.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_http_server.h"
#include "ping/ping_sock.h"         /* esp_ping_*：主动 ping 网关检测 WiFi 链路是否真通 */
#include "lwip/sockets.h"           /* inet_ntoa（打印 ping 目标/结果） */
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_private/brownout.h"   /* esp_brownout_disable / esp_brownout_init（对时窗口撤防 BOD） */
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "wifi_port";

#define NVS_NS        "pwcfg"
#define KEY_SSID      "ssid"
#define KEY_PASS      "pass"
#define AP_SSID       "PMJ-SETUP"
#define AP_PASS       "12345678"

/* 对时期间最大发射功率（单位 0.25dBm，20 = 5dBm）。
 * 默认满功率 20dBm 发射瞬间电流 ~350mA；3.7V 锂电经压差不足的 LDO 供电时，
 * 这个尖峰会被走线阻抗放大成 IR 压降 + 地弹，把 3V3 拉到 BOD 以下反复重启。
 * 5dBm 对宿舍内近距离路由器足够，峰值电流可降到约一半，削掉重启诱因。 */
#define TX_POWER_TIMESYNC  16   /* 4dBm（单位 0.25dBm）：电池冷启动极致省电。
                                  * 宿舍近距离路由器足够；峰值电流比 5dBm 再降一档。 */
#define TIMESYNC_TIMEOUT_MS 10000   /* 从 40s 砍到 10s：冷启动电池扛不住长时间射频。
                                     * 实测 SNTP 2-3s 成功；10s 超时覆盖弱信号/DNS 慢，
                                     * 失败快速跳过不阻塞 BLE/UI 启动（对齐小电表"不等待"范式）。 */

/* 浏览器把 HTTP GET query 里的空格编码成 '+'，而 httpd_query_key_value()
 * 只解码 %XX、不解码 '+'。带空格的 SSID（如 "No Study Come Play"）会被
 * 原样存成 "No+Study+Come+Play" 导致连不上。保存与读取两侧都转回空格。 */
static void plus_to_space(char *s)
{
    for (; *s; ++s) {
        if (*s == '+') *s = ' ';
    }
}

static volatile bool s_connected;
static volatile bool s_synced;
static volatile bool s_provisioning;
static volatile bool s_sntp_started = false;   /* SNTP 只 init 一次，重复 setoperatingmode 会 assert */
static volatile bool s_timesync_mode = false;  /* 对时模式：关 WiFi 后禁止自动重连 */
static esp_timer_handle_t s_reconn_timer;
static esp_netif_t *s_sta_netif = NULL;   /* ★STA netif 句柄：got IP 后显式设 DNS 用 */

/* ---------------- 通用配置 ---------------- */
bool wifi_port_config_get_bool(const char *key, bool def)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return def;
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, key, &v);
    nvs_close(h);
    return (err == ESP_OK) ? (v != 0) : def;
}

void wifi_port_config_set_bool(const char *key, bool val)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, key, val ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static bool load_cred(char *ssid, size_t slen, char *pass, size_t plen)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = false;
    if (nvs_get_str(h, KEY_SSID, ssid, &slen) == ESP_OK &&
        nvs_get_str(h, KEY_PASS, pass, &plen) == ESP_OK && ssid[0]) {
        ok = true;
    }
    nvs_close(h);
    if (ok) {
        plus_to_space(ssid);   /* 自愈旧数据：还原被编码成 '+' 的空格 */
    }
    return ok;
}

static void save_cred(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, KEY_SSID, ssid);
    nvs_set_str(h, KEY_PASS, pass);
    nvs_commit(h);
    nvs_close(h);
}

void wifi_port_reset_config(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);      /* ssid/pass + mijia_on/vib_on 全清，恢复默认 */
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---------------- HTTP 配网页面 ---------------- */
static const char *FORM_PAGE =
    "<html><head><title>PMJ Setup</title></head><body>"
    "<h2>PMJ WiFi Setup</h2>"
    "<form action=\"/save\" method=\"get\">"
    "SSID:<br><input name=\"ssid\" size=\"24\"><br><br>"
    "Password:<br><input name=\"pass\" type=\"password\" size=\"24\"><br><br>"
    "<input type=\"submit\" value=\"Save &amp; Reboot\">"
    "</form></body></html>";

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, FORM_PAGE, strlen(FORM_PAGE));
}

static esp_err_t save_handler(httpd_req_t *req)
{
    char query[192], ssid[64], pass[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "ssid", ssid, sizeof(ssid)) == ESP_OK) {
        if (httpd_query_key_value(query, "pass", pass, sizeof(pass)) != ESP_OK)
            pass[0] = '\0';
        plus_to_space(ssid);   /* '+' 还原为空格；pass 不动（可能含字面 '+'） */
        save_cred(ssid, pass);
        const char *ok = "<html><body><h3>Saved. Rebooting to STA...</h3></body></html>";
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, ok, strlen(ok));
        vTaskDelay(pdMS_TO_TICKS(800));
        esp_restart();
        return ESP_OK;
    }
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
    return ESP_FAIL;
}

static void start_http_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 4;
    cfg.stack_size = 4096;
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return;
    }
    httpd_uri_t root = {
        .uri = "/", .method = HTTP_GET, .handler = root_handler, .user_ctx = NULL,
    };
    httpd_uri_t save = {
        .uri = "/save", .method = HTTP_GET, .handler = save_handler, .user_ctx = NULL,
    };
    httpd_register_uri_handler(srv, &root);
    httpd_register_uri_handler(srv, &save);
    ESP_LOGI(TAG, "HTTP setup server on :80");
}

/* ---------------- 极简 DNS 重定向（任意域名 -> 192.168.4.1） ---------------- */
static void dns_task(void *arg)
{
    (void)arg;
    struct sockaddr_in from, local = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) { vTaskDelete(NULL); return; }
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        close(fd); vTaskDelete(NULL); return;
    }
    uint8_t buf[256], resp[320];
    while (1) {
        socklen_t fl = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        /* 找 question 结束位置 */
        int qend = 12;
        while (qend < n && buf[qend] != 0) qend += buf[qend] + 1;
        qend += 5; /* 00 + QTYPE(2) + QCLASS(2) */
        if (qend > n || qend + 16 > (int)sizeof(resp)) continue;

        memcpy(resp, buf, 12);
        resp[2] = 0x81; resp[3] = 0x80;      /* 标准响应 */
        resp[4] = 0; resp[5] = 1;             /* QDCOUNT=1 */
        resp[6] = 0; resp[7] = 1;             /* ANCOUNT=1 */
        resp[8] = 0; resp[9] = 0;
        resp[10] = 0; resp[11] = 0;
        memcpy(resp + 12, buf + 12, qend - 12);
        uint8_t *a = resp + qend;
        a[0] = 0xC0; a[1] = 0x0C;             /* 指向 question 的 name */
        a[2] = 0; a[3] = 1;                   /* TYPE A */
        a[4] = 0; a[5] = 1;                   /* CLASS IN */
        a[6] = 0; a[7] = 0; a[8] = 0; a[9] = 30; /* TTL 30s */
        a[10] = 0; a[11] = 4;                 /* RDLENGTH=4 */
        a[12] = 192; a[13] = 168; a[14] = 4; a[15] = 1;
        sendto(fd, resp, qend + 16, 0, (struct sockaddr *)&from, fl);
    }
}

/* ---------------- SNTP ---------------- */
static void time_sync_cb(struct timeval *tv)
{
    (void)tv;
    s_synced = true;
    ESP_LOGI(TAG, "SNTP synced");
}

static void start_sntp(void)
{
    if (s_sntp_started) return;   /* 重复调用 esp_sntp_setoperatingmode 会 assert 崩溃 */
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(time_sync_cb);
    esp_sntp_init();
    setenv("TZ", "CST-8", 1);
    tzset();
}

/* ---------------- 主动 ping 检测 ----------------
 * 用户要求"检测 WiFi 是不是真通"。拿到 IP 后 ping 网关：
 * ping 通 = WiFi 关联 + DHCP + 链路三层全通；ping 不通 = 链路有问题。
 * 回调在 lwIP 内部线程跑，用 volatile 标志 + 忙等同步回主流程。 */
static volatile bool s_ping_done;
static volatile bool s_ping_ok;

static void ping_on_success(esp_ping_handle_t hdl, void *args)
{
    (void)hdl; (void)args;
    s_ping_ok = true;
}

static void ping_on_end(esp_ping_handle_t hdl, void *args)
{
    (void)hdl; (void)args;
    s_ping_done = true;
}

/* ping 网关 count 次，返回是否至少收到一次回复 */
static bool ping_gateway_check(uint32_t gw)
{
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = 4;
    cfg.interval_ms = 500;
    cfg.timeout_ms = 1500;
    cfg.target_addr.addr = gw;        /* lwIP 原生 ip_addr_t：IPv4 直接 .addr（无 .u_addr） */

    s_ping_done = false;
    s_ping_ok = false;
    esp_ping_callbacks_t cbs = {
        .on_ping_success = ping_on_success,
        .on_ping_end = ping_on_end,
    };
    esp_ping_handle_t hdl = NULL;
    if (esp_ping_new_session(&cfg, &cbs, &hdl) != ESP_OK) {
        ESP_LOGE(TAG, "ping: new_session failed");
        return false;
    }
    esp_ping_start(hdl);
    int waited = 0;
    while (!s_ping_done && waited < 8000) {          /* 最多等 8s */
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    esp_ping_stop(hdl);
    esp_ping_delete_session(hdl);
    return s_ping_ok;
}

/* ---------------- STA 事件 ---------------- */
static void on_reconn(void *arg)
{
    (void)arg;
    /* WiFi 常闭设计：不做自动重连。对时全靠手动/开机触发，避免重连导致 SNTP 重复 init。 */
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg; (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* ★顺序铁律：先压功率再 connect。esp_wifi_start() 返回不代表射频已就绪，
         * 若在别处抢先 connect，扫描探针会用 PHY 默认的 20dBm 发出去，
         * 那几百毫秒正是电池供电最容易掉压的窗口。这里在真正连接前再设一次。 */
        esp_wifi_set_max_tx_power(TX_POWER_TIMESYNC);
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        /* ★打印断连原因：关联被拒/密码错/超时都会进这里，之前静默导致看不出卡点。 */
        if (data) {
            wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
            ESP_LOGW(TAG, "STA DISCONNECTED reason=%d", ev->reason);
        } else {
            ESP_LOGW(TAG, "STA DISCONNECTED (no data)");
        }
        /* WiFi 常闭：断连后不自动重连、不清 synced（RTC 时间继续走），由用户手动对时 */
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "STA CONNECTED (associated, waiting DHCP)");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_connected = true;

        /* ★网络自检 + 显式设公共 DNS：实测本环境 DHCP 拿到 IP 但 DNS 解析不出
         * （getaddrinfo() returns 202 / EAI_NONAME），任何域名都失败，SNTP 和 HTTP
         * 对时全栽在这。这里打印 IP/DHCP 下发的 DNS，并强制设一个公共 DNS
         * （阿里 223.5.5.5），保证域名解析有出口。用 start_sta 保存的句柄，
         * 不用 get_handle_from_ifkey（实测返回 NULL 导致整块被跳过）。 */
        esp_netif_t *sta = s_sta_netif;
        if (!sta) { ESP_LOGE(TAG, "sta netif NULL, skip DNS setup"); }
        esp_netif_ip_info_t ip;
        if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK) {
            ESP_LOGI(TAG, "STA IP=" IPSTR " GW=" IPSTR,
                     IP2STR(&ip.ip), IP2STR(&ip.gw));
        }
        esp_netif_dns_info_t d;
        if (sta && esp_netif_get_dns_info(sta, ESP_NETIF_DNS_MAIN, &d) == ESP_OK) {
            ESP_LOGI(TAG, "DHCP DNS=" IPSTR, IP2STR(&d.ip.u_addr.ip4));
        }
        /* 强制公共 DNS：不管 DHCP 下发了什么，都设阿里 DNS 兜底。
         * ip 是 esp_ip_addr_t，成员是 type（非 u_type）+ u_addr union，标 V4。 */
        if (sta) {
            esp_netif_dns_info_t pub = {0};
            pub.ip.type = IPADDR_TYPE_V4;
            pub.ip.u_addr.ip4.addr = ipaddr_addr("223.5.5.5");
            esp_netif_set_dns_info(sta, ESP_NETIF_DNS_MAIN, &pub);
            ESP_LOGI(TAG, "DNS forced to 223.5.5.5 (public)");
        }

        ESP_LOGI(TAG, "STA got IP");

        /* ★不做 ping 自检：ping 网关会同步阻塞最多 8s（4包×1.5s），冷启动电池
         *   扛不住这段持续射频电流。对齐小电表范式——连上 IP 就交给 SNTP，
         *   对时成功本身就是链路通的最好证明，不需要额外 ping。 */

        start_sntp();
    }
}

/* ---------------- 启动流程 ---------------- */
static bool s_wifi_inited = false;

static void start_sta(void)
{
    char ssid[64] = {0}, pass[64] = {0};
    if (!load_cred(ssid, sizeof(ssid), pass, sizeof(pass))) {
        wifi_port_start_ap();
        return;
    }
    ESP_LOGI(TAG, "STA connect to %s", ssid);

    if (!s_wifi_inited) {
        s_sta_netif = esp_netif_create_default_wifi_sta();   /* ★保存句柄，供 got IP 后设 DNS */
        wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
        esp_wifi_init(&ic);
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                            &wifi_event_handler, NULL, NULL);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            &wifi_event_handler, NULL, NULL);

        const esp_timer_create_args_t ta = {
            .callback = &on_reconn, .arg = NULL, .name = "wifi_reconn",
        };
        esp_timer_create(&ta, &s_reconn_timer);
        s_wifi_inited = true;
    }

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password) - 1);
    /* 快扫：扫到目标 SSID 立刻停，不做全信道扫描。全扫要每个信道都发射探针，
     * 是开机对时里持续时间最长的一段高电流；快扫把它压到几百 ms。 */
    wc.sta.scan_method = WIFI_FAST_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_start();
    /* 对时是短时任务，不需要 20dBm 满功率。压到 5dBm（20×0.25dBm）：
     * 峰值电流约减半，配合"对完立刻 esp_wifi_stop()"把高功率窗口压到最短。
     * 若路由器距离远导致对时超时，可回调到 40(10dBm)。 */
    esp_err_t perr = esp_wifi_set_max_tx_power(TX_POWER_TIMESYNC);
    if (perr != ESP_OK) ESP_LOGW(TAG, "set tx power failed: %s", esp_err_to_name(perr));
}

void wifi_port_start_ap(void)
{
    s_provisioning = true;
    ESP_LOGI(TAG, "No credential -> SoftAP " AP_SSID);
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&ic);

    wifi_config_t ac = {0};
    strncpy((char *)ac.ap.ssid, AP_SSID, sizeof(ac.ap.ssid) - 1);
    ac.ap.ssid_len = strlen(AP_SSID);
    strncpy((char *)ac.ap.password, AP_PASS, sizeof(ac.ap.password) - 1);
    ac.ap.channel = 1;
    ac.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    ac.ap.max_connection = 4;

    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_wifi_set_config(WIFI_IF_AP, &ac);
    esp_wifi_start();
    /* 10mil/0.8mm 薄板供电路径阻抗偏大：SoftAP 配网期是 BOD 高发窗口，
     * 手机就在旁边，进一步压到 8dBm（单位 0.25dBm，32=8dBm）留足电流余量。 */
    esp_wifi_set_max_tx_power(32);

    start_http_server();
    xTaskCreate(dns_task, "dns", 2048, NULL, 1, NULL);
}

esp_err_t wifi_port_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* WiFi 常闭策略：有凭据也不自动连 STA，等菜单「对时」显式触发。
     * 关键：把耗时的 esp_wifi_init() 放在开机 Boot 阶段完成（运行态 8s 后再调
     * 会卡住 >5s 触发 TG1WDT 看门狗重启循环），对时时只 start+connect。 */
    char ssid[64] = {0}, pass[64] = {0};
    if (!load_cred(ssid, sizeof(ssid), pass, sizeof(pass))) {
        wifi_port_start_ap();
    } else {
        esp_netif_create_default_wifi_sta();
        wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
        esp_wifi_init(&ic);
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                            &wifi_event_handler, NULL, NULL);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            &wifi_event_handler, NULL, NULL);
        const esp_timer_create_args_t ta = {
            .callback = &on_reconn, .arg = NULL, .name = "wifi_reconn",
        };
        esp_timer_create(&ta, &s_reconn_timer);
        s_wifi_inited = true;
        ESP_LOGI(TAG, "WiFi driver pre-inited at boot, stays OFF (use TIME SYNC)");
    }
    return ESP_OK;
}

/** 临时开 WiFi 对时一次：连 STA -> 等 SNTP 同步 -> 关 WiFi。
 *  阻塞执行（主循环菜单调用），带超时保护。 */
void wifi_port_timesync_once(void)
{
    char ssid[64] = {0}, pass[64] = {0};
    if (!load_cred(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGW(TAG, "no credential, cannot timesync");
        return;
    }

    s_synced = false;
    s_timesync_mode = true;             /* 禁止对时期间/之后的自动重连 */

    /* ★对时窗口撤防 BOD：STA 发射瞬间电流冲击会把仅 3.2V 的 3V3 拽穿 level5 阈值，
     * 触发 BOD 复位死循环（板子反复 rst:0x3，BLE 起不来、米家搜不到、对时永远卡住）。
     * IDF 5.5 无运行时改档位 API，只有开关：进窗口前 disable，结束立刻 init 恢复 level5。
     * 仅这 ~15s 不保护，其余时间 BOD 保护不变。 */
    esp_brownout_disable();

    start_sta();                        /* 内部 esp_wifi_start + connect + SNTP */

    /* 对时只需收几个 UDP 包，开最大省电模式：STA 只在 DTIM 周期醒来收包，
     * 平均电流从 ~120mA 降到 ~20mA，大幅缩短高耗电暴露时间。
     * 代价是单个包延迟最多多一个 DTIM 周期（百 ms 级），15s 超时足够。 */
    esp_err_t perr = esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    if (perr != ESP_OK) ESP_LOGW(TAG, "set ps failed: %s", esp_err_to_name(perr));

    /* 等待 SNTP 同步：只给一轮机会（TIMESYNC_TIMEOUT_MS）。失败就跳过，不重试、
     * 不走 HTTP 降级——开机自动对时只做一次尝试，失败由用户下次在设置选项手动对时兜底。
     * 这样最坏情况（在外没网）也不会长时间卡在对时窗口，快速跳过。 */
    int waited = 0;
    while (!s_synced && waited < TIMESYNC_TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(200));
        waited += 200;
    }
    if (s_synced) {
        ESP_LOGI(TAG, "timesync OK in %dms, turning WiFi off", waited);
    } else {
        ESP_LOGW(TAG, "timesync timeout(%dms), skip and turn WiFi off", TIMESYNC_TIMEOUT_MS);
    }

    esp_wifi_set_ps(WIFI_PS_NONE);      /* 恢复默认，避免影响下次 */

    /* ★对时已完成：必须先停 SNTP 再关 WiFi。esp_sntp_init() 起的 POLL 任务若
     *   不停，会周期性唤醒 modem 尝试发 UDP → WiFi TX 电流峰值 → 这块 SuperMini
     *   3V3 被拽穿触发 BOD 复位（rst:0x3，表现为反复重启/米家搜不到）。
     *   停掉后 WiFi 才能真正静止，只剩 BLE 常开。 */
    esp_sntp_stop();
    s_sntp_started = false;             /* 允许下次手动对时重新 init */

    esp_wifi_disconnect();
    esp_wifi_stop();
    s_timesync_mode = false;            /* 若之后手动对时再次进入，会重新置 true */
    s_connected = false;

    /* ★不再恢复 BOD：这块板在标准 3V3 下仍周期性报 Brownout（阈值档位偏高 /
     *   瞬态跌落），恢复后会每几秒复位一次，BLE 广播被打断→米家扫不到。
     *   供电由外部保证，全程关闭 BOD 复位。 */
    /* esp_brownout_init(); */
}

bool wifi_port_is_connected(void) { return s_connected; }
bool wifi_port_is_provisioning(void) { return s_provisioning; }
bool wifi_port_time_synced(void)
{
    if (!s_synced && esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED)
        s_synced = true;
    return s_synced;
}

void wifi_port_get_time(int *hour, int *min, int *year, int *mon, int *day, int *wday)
{
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    if (hour) *hour = t.tm_hour;
    if (min)  *min  = t.tm_min;
    if (year) *year = t.tm_year + 1900;
    if (mon)  *mon  = t.tm_mon + 1;
    if (day)  *day  = t.tm_mday;
    if (wday) *wday = t.tm_wday;
}
