// BLE 投喂触发器（NimBLE central / GATT client）
//
// micro:bit（MakeCode）用的是 bluetooth.uart_write_string("FISHFEED:1")：
//   * 它对应 BLE UART 服务（Nordic UART Service 兼容）的 TX 特征「通知」
//   * 只有被 central 连接、并且订阅了 CCCD 之后，数据才真正发出去
//     —— 没有任何连接时，uart_write_string 的字节会被协议栈直接丢弃
// 所以这里必须做 central：扫描 → 找到 micro:bit → 连接 → 发现 6E400003
//   → 写 CCCD 订阅 → 收通知 → 命中 "FISHFEED:1" 就投喂。
//
// 关键约束：
//   * 回调里只调 FishtankFeed()（它内部只置标志位），绝不碰 LVGL / 音频
//   * 5 秒冷却：micro:bit 100ms 发一次，不冷却会刷爆
//   * 断线自动重扫重连，全自动，不需要人工干预

#include "ble_feed.h"

#include <cstring>
#include <cstdio>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs_adv.h"
#include "host/util/util.h"
#include "os/os_mbuf.h"

#include "app_fishtank.h"

#define TAG "BleFeed"

// ---------------------------------------------------------------- 协议常量

// micro:bit DAL 的 UARTService（与 Nordic UART Service 同 UUID）
//   Service : 6E400001-B5A3-F393-E0A9-E50E24DCCA9E
//   TX(通知): 6E400003-B5A3-F393-E0A9-E50E24DCCA9E   ← 订阅这个
//   RX(写入): 6E400002-B5A3-F393-E0A9-E50E24DCCA9E
// BLE_UUID128_INIT 按小端（最低字节在前）排列
static const ble_uuid128_t kUuidTx = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

// 广播名字里要匹配的关键字（micro:bit 默认名 "BBC micro:bit [xxxxx]"）
static const char* kNameTag = "micro:bit";
static const int   kNameTagLen = 9;

// 通知内容里要匹配的关键字（micro:bit 倾斜时发的是 ":1"）
static const char* kFeedTag = "FISHFEED:1";
static const int   kFeedTagLen = 10;

// 扫描时 RSSI 门限：太远的直接丢（粗筛，防止扫到楼下邻居的板子）
static const int   kRssiMin = -95;

// ---------------------------------------------------------------- 距离门限
//
// 实测（v25 观测定标，Pi 侧串口抓的 RSSI）：
//   贴着鱼缸板按：峰值 -52 ~ -55，平均 -57 ~ -65
//   退到 1 米按：  峰值 -70 ~ -87，平均 -79 ~ -91
//   待机（不按）： -50 ~ -99 乱跳，平均 -68~-72  ← 单次采样完全不能判距离
//
// 所以判据用「一次按压窗口内的峰值」，不用平均值、也不用第一条样本：
//   峰值 >= kFeedRssiPeak(-60) 且 样本数 >= 2  → 认作「贴在板子上」，投喂
// 窗口长度 1.2 秒（micro:bit 按住时约 200ms 一条，正常能收到 5~6 条）。
// 距离判定的分工（v27 起）：
//   「近不近」由 C3 自己判断（它扫 S3 的 FISHTANK 信标拿 RSSI，近才点亮 4 号灯并允许按键），
//   所以这里的门限只做兜底粗筛，别把 C3 已经放行的请求误拒。
static const int   kFeedRssiPeak   = -70;
static const int64_t kFeedWindowUs = 1200000LL;
static const int   kFeedWinMinSamples = 2;

// 两次投喂的最小间隔
static const int64_t kCooldownUs = 5 * 1000 * 1000LL;

// 连接失败后多久重扫
static const int64_t kRescanDelayUs = 500 * 1000LL;

// ---------------------------------------------------------------- 状态

static volatile bool s_ready = false;       // 扫描或已连接
static volatile bool s_scanning = false;
static volatile bool s_connecting = false;
static volatile bool s_connected = false;

static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_val = 0;

static int s_hits = 0;
static int64_t s_last_feed_us = 0;
static uint8_t s_own_addr_type = 0;

static esp_timer_handle_t s_rescan_timer = nullptr;
static esp_timer_handle_t s_feed_win_timer = nullptr;

// 按压窗口状态（只在 NimBLE host 任务 + esp_timer 任务里碰，加 volatile 足够）
static volatile bool s_win_open = false;
static volatile int  s_win_peak = -127;
static volatile int  s_win_n = 0;

static void StartScan();

// ---------------------------------------------------------------- 工具

// 广播里是否带 micro:bit 名字
static bool AdvHasMicrobit(const uint8_t* data, uint8_t len) {
    struct ble_hs_adv_fields f;
    memset(&f, 0, sizeof(f));
    if (ble_hs_adv_parse_fields(&f, data, len) != 0) {
        return false;
    }
    if (f.name == nullptr || f.name_len < (uint8_t)kNameTagLen) {
        return false;
    }
    for (int i = 0; i + kNameTagLen <= (int)f.name_len; i++) {
        if (memcmp(f.name + i, kNameTag, (size_t)kNameTagLen) == 0) {
            return true;
        }
    }
    return false;
}

// 广播原始字节里是否含指定字符串
static bool AdvContainsStr(const uint8_t* buf, int len, const char* s, int slen) {
    if (slen <= 0 || len < slen) {
        return false;
    }
    for (int i = 0; i + slen <= len; i++) {
        if (memcmp(buf + i, s, (size_t)slen) == 0) {
            return true;
        }
    }
    return false;
}

// 通知内容里是否含 "FISHFEED:1"
static bool PayloadIsFeed(const uint8_t* buf, int len) {
    if (len < kFeedTagLen) {
        return false;
    }
    for (int i = 0; i + kFeedTagLen <= len; i++) {
        if (memcmp(buf + i, kFeedTag, (size_t)kFeedTagLen) == 0) {
            return true;
        }
    }
    return false;
}

static void DoFeed() {
    int64_t now = esp_timer_get_time();
    if (s_last_feed_us != 0 && (now - s_last_feed_us) < kCooldownUs) {
        return;
    }
    s_last_feed_us = now;
    s_hits++;
    ESP_LOGW(TAG, "FISHFEED hit #%d -> feed", s_hits);
    FishtankFeed();
}

// ---------------------------------------------------------------- 距离判定

// 窗口结束：按「峰值」决定要不要真投喂
static void FeedWindowCb(void* arg) {
    (void)arg;
    s_win_open = false;
    int peak = s_win_peak;
    int n = s_win_n;

    bool ok = (n >= kFeedWinMinSamples) && (peak >= kFeedRssiPeak);
    ESP_LOGW(TAG, "FEEDWIN n=%d peak=%d gate=%d -> %s",
             n, peak, kFeedRssiPeak, ok ? "FEED" : "REJECT(too far)");
    if (ok) {
        DoFeed();
    }
}

// 收到一条 FISHFEED:1 广播：开窗 / 累积峰值
static void OnFeedAdv(int rssi) {
    if (!s_win_open) {
        s_win_open = true;
        s_win_peak = rssi;
        s_win_n = 1;
        if (s_feed_win_timer != nullptr) {
            esp_timer_stop(s_feed_win_timer);
            esp_timer_start_once(s_feed_win_timer, kFeedWindowUs);
        } else {
            // 定时器还没建（理论上不会发生）：退化成即时判定
            if (rssi >= kFeedRssiPeak) {
                DoFeed();
            }
        }
        return;
    }
    if (rssi > s_win_peak) {
        s_win_peak = rssi;
    }
    s_win_n++;
}

// ---------------------------------------------------------------- GATT

static int OnChrDisc(uint16_t conn, const struct ble_gatt_error* err,
                     const struct ble_gatt_chr* chr, void* arg) {
    (void)arg;
    if (err == nullptr) {
        return 0;
    }
    if (err->status == 0 && chr != nullptr) {
        if (ble_uuid_cmp(&chr->uuid.u, &kUuidTx.u) == 0) {
            s_tx_val = chr->val_handle;
            ESP_LOGI(TAG, "TX char found, val_handle=%u", (unsigned)s_tx_val);
        }
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        if (s_tx_val != 0) {
            uint8_t cccd[2] = {0x01, 0x00};   // notify = 1
            int rc = ble_gattc_write_flat(conn, (uint16_t)(s_tx_val + 1),
                                          cccd, 2, nullptr, nullptr);
            ESP_LOGI(TAG, "subscribe CCCD handle=%u rc=%d",
                     (unsigned)(s_tx_val + 1), rc);
        } else {
            ESP_LOGW(TAG, "TX char NOT found -> disconnect (not a MakeCode BLE program?)");
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    return 0;
}

// ---------------------------------------------------------------- GAP

static void RescanTimerCb(void* arg) {
    (void)arg;
    StartScan();
}

static void ScheduleRescan() {
    if (s_rescan_timer != nullptr) {
        esp_timer_stop(s_rescan_timer);
        esp_timer_start_once(s_rescan_timer, kRescanDelayUs);
    } else {
        StartScan();
    }
}

static int OnGap(struct ble_gap_event* ev, void* arg) {
    (void)arg;

    switch (ev->type) {

    case BLE_GAP_EVENT_DISC: {
        if (s_connecting || s_connected) {
            return 0;
        }
        struct ble_gap_disc_desc* d = &ev->disc;

        // --- 诊断：打印扫到的广播（限 250 条，便于判断 BLE 扫描是否工作）
        static int s_disc_log = 0;
        if (s_disc_log < 250) {
            struct ble_hs_adv_fields df;
            memset(&df, 0, sizeof(df));
            if (ble_hs_adv_parse_fields(&df, d->data, d->length_data) == 0) {
                char nm[40];
                int nl = 0;
                if (df.name != nullptr && df.name_len > 0) {
                    nl = df.name_len > 31 ? 31 : df.name_len;
                    memcpy(nm, df.name, (size_t)nl);
                }
                nm[nl] = 0;
                if (nl > 0 && d->rssi > -70) {
                    ESP_LOGD(TAG, "disc #%d name='%s' rssi=%d evt=%d",
                             s_disc_log, nm, (int)d->rssi, (int)d->event_type);
                    s_disc_log++;
                }
            }
        }

        // RSSI 观测：含 FISHFEED 的广播（含待机 FISHFEED:0）每 2 秒打一条，
        // 用来实测「距离 ↔ RSSI」曲线，决定要不要加距离门限
        if (AdvContainsStr(d->data, (int)d->length_data, "FISHFEED", 8)) {
            static int64_t s_last_rssi_us = 0;
            int64_t now_us = esp_timer_get_time();
            if (s_last_rssi_us == 0 || now_us - s_last_rssi_us >= 2000000) {
                s_last_rssi_us = now_us;
                ESP_LOGW(TAG, "FISHFEED adv rssi=%d tag=%d",
                         (int)d->rssi,
                         PayloadIsFeed(d->data, (int)d->length_data) ? 1 : 0);
            }
        }

        if (d->rssi < kRssiMin) {
            return 0;
        }
        // observer 模式：不建立连接，直接在广播原始字节里搜 "FISHFEED:1"
        // 命中后先攒 1.2 秒的样本取峰值，再决定是否投喂（距离门限）
        if (PayloadIsFeed(d->data, (int)d->length_data)) {
            OnFeedAdv((int)d->rssi);
        } else if (AdvHasMicrobit(d->data, d->length_data)) {
            ESP_LOGI(TAG, "micro:bit adv seen (no tag) rssi=%d", (int)d->rssi);
        }
        return 0;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE:
        s_scanning = false;
        if (!s_connecting && !s_connected) {
            ScheduleRescan();
        }
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        s_connecting = false;
        if (ev->connect.status != 0) {
            ESP_LOGE(TAG, "connect failed status=%d", ev->connect.status);
            ScheduleRescan();
            return 0;
        }
        s_conn = ev->connect.conn_handle;
        s_connected = true;
        s_tx_val = 0;
        s_ready = true;
        ESP_LOGI(TAG, "connected, handle=%u, discovering characteristics",
                 (unsigned)s_conn);
        ble_gattc_disc_all_chrs(s_conn, 1, 0xffff, OnChrDisc, nullptr);
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "disconnected reason=%d", ev->disconnect.reason);
        s_connected = false;
        s_connecting = false;
        s_scanning = false;
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_tx_val = 0;
        ScheduleRescan();
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (len == 0) {
            return 0;
        }
        if (len > 64) {
            len = 64;
        }
        uint8_t buf[64];
        if (os_mbuf_copydata(ev->notify_rx.om, 0, len, buf) != 0) {
            return 0;
        }
        if (PayloadIsFeed(buf, (int)len)) {
            DoFeed();
        }
        return 0;
    }

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu cid=%d mtu=%d", ev->mtu.channel_id, ev->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void StartScan() {
    if (s_connected || s_connecting || s_scanning) {
        return;
    }
    struct ble_gap_disc_params p;
    memset(&p, 0, sizeof(p));
    p.passive = 0;              // 主动扫描：需要 scan response 里的名字
    p.itvl = 0x60;              // 60ms interval
    p.window = 0x60;            // 60ms window = 100% 占空，WiFi 共存下也能扫到
    p.filter_duplicates = 0;
    p.filter_policy = 0;

    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &p, OnGap, nullptr);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc failed rc=%d", rc);
        return;
    }
    s_scanning = true;
    s_ready = true;
    ESP_LOGI(TAG, "scanning adv for \"%s\" (rssi>=%d)", kFeedTag, kRssiMin);
}

// ---------------------------------------------------------------- host

// ---------------------------------------------------------------- 信标广播
//
// C3（喂食按钮）要判断「有没有贴近鱼缸板」，它在扫这个名字的信标拿 RSSI：
//   收到 FISHTANK 且 rssi >= -60 → 点亮 4 号灯 = 可喂食，按键才允许发 FISHFEED:1
// 这里必须用「不可连接」的纯广播（NimBLE 允许同时做 central 扫描 + peripheral 广播）。
static void StartBeacon() {
    struct ble_hs_adv_fields f;
    memset(&f, 0, sizeof(f));
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_DISC_LTD;
    static const char kBeaconName[] = "FISHTANK";
    f.name = (const uint8_t*)kBeaconName;
    f.name_len = sizeof(kBeaconName) - 1;
    f.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&f);
    if (rc != 0) {
        ESP_LOGE(TAG, "beacon adv_set_fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params p;
    memset(&p, 0, sizeof(p));
    p.conn_mode = BLE_GAP_CONN_MODE_NON;      // 不可连接
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    p.itvl_min = 160;                          // 160 * 0.625ms = 100ms
    p.itvl_max = 160;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, nullptr, nullptr);
    ESP_LOGW(TAG, "beacon 'FISHTANK' adv start rc=%d (100ms, non-conn)", rc);
}

static void OnSync() {
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr rc=%d", rc);
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "host synced, own_addr_type=%d", s_own_addr_type);
    StartScan();
    StartBeacon();          // 给 C3 测距离用（C3 扫这个信标的 RSSI 决定 4 号灯亮不亮）
}

static void OnReset(int reason) {
    ESP_LOGW(TAG, "host reset, reason=%d", reason);
    s_ready = false;
    s_scanning = s_connecting = s_connected = false;
}

static void HostTask(void* param) {
    (void)param;
    nimble_port_run();              // 直到 nimble_port_stop()
    nimble_port_freertos_deinit();
}

void BleFeedInit() {
    ESP_LOGI(TAG, "init: free_internal=%u free_psram=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    esp_timer_create_args_t targs;
    memset(&targs, 0, sizeof(targs));
    targs.callback = RescanTimerCb;
    targs.name = "ble_rescan";
    esp_timer_create(&targs, &s_rescan_timer);

    memset(&targs, 0, sizeof(targs));
    targs.callback = FeedWindowCb;
    targs.name = "ble_feedwin";
    esp_timer_create(&targs, &s_feed_win_timer);

    esp_err_t err = nimble_port_init();
    ESP_LOGI(TAG, "init: nimble_port_init returned %d", (int)err);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %d (%s)", err, esp_err_to_name(err));
        return;
    }
    ble_hs_cfg.sync_cb = OnSync;
    ble_hs_cfg.reset_cb = OnReset;
    ble_hs_cfg.store_status_cb = nullptr;

    nimble_port_freertos_init(HostTask);
    ESP_LOGI(TAG, "nimble host task started, free_internal=%u",
             (unsigned)esp_get_free_heap_size());
}

bool BleFeedReady() {
    return s_ready;
}

int BleFeedHits() {
    return s_hits;
}
