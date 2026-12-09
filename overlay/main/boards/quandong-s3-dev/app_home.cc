// 主界面（复古街机风，320x240）
//
// 布局（按「屏幕四边约 20px 触摸不到」设计，可点目标都距边 >=24px）：
//   y  0..25   状态栏 #1D2B53：左 WIFI / 中 BAT 82% / 右 06/18 14:30
//   y  26..27  亮绿 2px 分割线 #00FF00
//   y  32..    大标题 "PRESS START"（白色 + 黑阴影）
//   y  60..199 中央白框 280x140，圆角 8，边框 #F4D03F，填充 #FDF0D5
//   框内两张 100x100 像素图：左 鱼缸 右 土豆，上下浮动 ±5px
//
// 点鱼缸 -> app=0（切现有鱼缸界面）；点土豆 -> app=1（切小智对话）。
// 只改视觉，鱼缸/小智的功能逻辑一行都没动。
// v7b: 去掉上下浮动动画

#include "app_home.h"

#include "ui/ui_images.h"
#include "board.h"

#include <ctime>
#include <cstdlib>
#include <cstdio>
#include <esp_log.h>
#include <esp_wifi.h>
#include <lvgl.h>

#define TAG "Home"

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(font_puhui_basic_14_1);   // 状态栏专用小字（比正文小两号）

static const int HM_W = 320;
static const int HM_H = 240;

static const int STATUS_H = 26;
static const int PANEL_X = 20;
static const int PANEL_Y = 60;
static const int PANEL_W = 280;
static const int PANEL_H = 140;

// 图片是白框的子对象，坐标相对「内容区」（已扣掉 3px 边框）
// 内容区 274x134；两张图各按原始尺寸垂直居中，左右边距 21~22px
static const int ICON_X_FISH = 21;    // 屏 x = 23 + 21 = 44，图 110x86
static const int ICON_Y_FISH = 24;    // 屏 y = 63 + 24 = 87
static const int ICON_X_POT = 152;    // 屏 x = 23 + 152 = 175，图 100x100
static const int ICON_Y_POT = 17;     // 屏 y = 63 + 17 = 80

static lv_obj_t* s_root = nullptr;
static lv_obj_t* s_img_fish = nullptr;
static lv_obj_t* s_img_pot = nullptr;
static lv_obj_t* s_wifi_bars[4] = {nullptr, nullptr, nullptr, nullptr};
static lv_obj_t* s_bat_fill = nullptr;
static lv_obj_t* s_lbl_bat = nullptr;
static lv_obj_t* s_lbl_time = nullptr;
static lv_timer_t* s_status_timer = nullptr;
static HomePickCb s_cb = nullptr;
static bool s_visible = false;
static bool s_wifi_ready = false;   // WiFi 初始化完成前绝不调用 esp_wifi_sta_get_ap_info

// ---------------------------------------------------------------- 小工具

static inline lv_color_t Hex(uint32_t c) {
    return lv_color_hex(c);
}

static lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, int radius, uint32_t color) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, Hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static lv_obj_t* Text(lv_obj_t* parent, const char* s, uint32_t color, int opa) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, &BUILTIN_TEXT_FONT, 0);
    lv_obj_set_style_text_color(l, Hex(color), 0);
    lv_obj_set_style_text_opa(l, opa, 0);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    return l;
}

// 状态栏小字：14px（正文 20px，小两号）
static lv_obj_t* Text14(lv_obj_t* parent, const char* s, uint32_t color, int opa) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, &font_puhui_basic_14_1, 0);
    lv_obj_set_style_text_color(l, Hex(color), 0);
    lv_obj_set_style_text_opa(l, opa, 0);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    return l;
}

// ---------------------------------------------------------------- 状态栏

// 刷新时间 / 电量 / WiFi 信号格（只在可见时由定时器调用）
static void RefreshStatus() {
    // ---- 时间（OTA 下发的 server_time 已含时区偏移，直接当本地时间用）----
    if (s_lbl_time != nullptr) {
        time_t now = 0;
        time(&now);
        struct tm t;
        setenv("TZ", "GMT+0", 1);
        tzset();
        localtime_r(&now, &t);
        if (t.tm_year + 1900 < 2024) {
            lv_label_set_text(s_lbl_time, "--/-- --:--");
        } else {
            char buf[24];
            snprintf(buf, sizeof(buf), "%02d/%02d %02d:%02d",
                     t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
            lv_label_set_text(s_lbl_time, buf);
        }
    }

    // ---- 电量（BAT_ADC = GPIO9，板上 200K/200K 分压；读不到就当 USB 供电 100%）----
    int level = 100;
    bool charging = false, discharging = false;
    if (!Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        level = 100;
    }
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    if (s_bat_fill != nullptr) {
        int w = 18 * level / 100;
        if (level > 0 && w < 2) w = 2;
        lv_obj_set_width(s_bat_fill, w);
        uint32_t col = (level <= 20) ? 0xFF3B30 : ((level <= 50) ? 0xFFD60A : 0x00E5A0);
        lv_obj_set_style_bg_color(s_bat_fill, Hex(col), 0);
    }
    if (s_lbl_bat != nullptr) {
        char b[8];
        snprintf(b, sizeof(b), "%d%%", level);
        lv_label_set_text(s_lbl_bat, b);
    }

    // ---- WiFi 信号格 ----
    // 注意：esp_wifi_sta_get_ap_info() 在 WiFi 尚未 init 时调用会把主任务挂死
    //（无 panic、无日志，启动卡死在 HomeInit —— 已实测），必须先确认 wifi_ready
    int bars = 0;
    if (s_wifi_ready) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            int r = ap.rssi;
            bars = (r >= -55) ? 4 : (r >= -65) ? 3 : (r >= -75) ? 2 : (r >= -85) ? 1 : 0;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (s_wifi_bars[i] != nullptr) {
            lv_obj_set_style_bg_opa(s_wifi_bars[i], (i < bars) ? LV_OPA_COVER : LV_OPA_30, 0);
        }
    }
}

static void StatusTimerCb(lv_timer_t* t) {
    (void)t;
    if (s_visible) RefreshStatus();
}

// 建状态栏：左 WiFi 4 格像素图标 / 中 像素电池 + 百分比 / 右 日期时间
static void BuildStatusBar(lv_obj_t* s_root) {
    lv_obj_t* bar = Box(s_root, 0, 0, HM_W, STATUS_H, 0, 0x1D2B53);

    // --- 左：WiFi 4 格（高 4/7/10/13，底对齐 y=19）---
    for (int i = 0; i < 4; i++) {
        int h = 4 + i * 3;
        s_wifi_bars[i] = Box(bar, 10 + i * 7, 19 - h, 4, h, 1, 0xFFFFFF);
        lv_obj_set_style_bg_opa(s_wifi_bars[i], LV_OPA_30, 0);
    }

    // --- 中：像素电池图标 + 数字（整组居中）---
    // 注意：容器必须留够宽度，14px 字体下 "100%" 约 35px，之前 58 宽只给到 30px，
    //      百分号被裁掉（用户反馈，v17 加宽到 76）
    lv_obj_t* batc = lv_obj_create(bar);
    lv_obj_remove_style_all(batc);
    lv_obj_set_size(batc, 76, 18);
    lv_obj_align(batc, LV_ALIGN_CENTER, -2, 0);
    lv_obj_clear_flag(batc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(batc, LV_OBJ_FLAG_CLICKABLE);

    Box(batc, 0, 3, 22, 12, 2, 0xFFFFFF);        // 外壳
    Box(batc, 2, 5, 18, 8, 0, 0x1D2B53);         // 挖空（同栏底色）
    s_bat_fill = Box(batc, 2, 5, 18, 8, 0, 0x00E5A0);  // 电量条
    Box(batc, 22, 6, 2, 6, 0, 0xFFFFFF);         // 正极帽

    s_lbl_bat = Text14(batc, "100%", 0xFFFFFF, LV_OPA_COVER);
    lv_obj_set_pos(s_lbl_bat, 28, 1);

    // --- 右：日期 + 时间 ---
    s_lbl_time = Text14(bar, "--/-- --:--", 0xFFFFFF, LV_OPA_COVER);
    lv_obj_align(s_lbl_time, LV_ALIGN_RIGHT_MID, -10, 0);

    // 启动期不在这里刷新（那时 WiFi 还没 init），交给 20 秒后的定时器首刷
    if (s_status_timer == nullptr) {
        s_status_timer = lv_timer_create(StatusTimerCb, 20000, nullptr);
    }
}

// ---------------------------------------------------------------- 图标

static void IconCb(lv_event_t* e) {
    int app = (int)(lv_intptr_t)lv_event_get_user_data(e);
    ESP_LOGI(TAG, "icon clicked: app=%d", app);
    if (s_cb != nullptr) s_cb(app);
}

static lv_obj_t* MakeIcon(lv_obj_t* parent, int x, int y, const lv_image_dsc_t* src, int app) {
    lv_obj_t* img = lv_image_create(parent);
    lv_image_set_src(img, src);
    lv_obj_set_pos(img, x, y);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(img, &IconCb, LV_EVENT_CLICKED, (void*)(lv_intptr_t)app);
    return img;
}

// ---------------------------------------------------------------- 接口

void HomeInit(HomePickCb cb) {
    s_cb = cb;
    if (s_root != nullptr) return;

    s_root = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, HM_W, HM_H);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_style_bg_color(s_root, Hex(0x2B4B5A), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    // ---- 状态栏（像素图标 WiFi / 电池 + 数字 / 日期时间）----
    BuildStatusBar(s_root);

    // ---- 亮绿分割线 ----
    Box(s_root, 0, STATUS_H, HM_W, 2, 0, 0x00FF00);

    // ---- 大标题 ----
    // 注意：不要用 lv_obj_set_style_shadow_*，LVGL 的 shadow 画的是「对象的矩形框」，
    // 加在 label 上会变成标题四周一圈黑色矩形线（用户反馈"PRESS START 周围有黑线"，v17 去掉）。
    // 想要字影就用第二个暗色 label 错位叠上来。
    lv_obj_t* title_sh = Text(s_root, "PRESS START", 0x101010, LV_OPA_70);
    lv_obj_set_style_text_letter_space(title_sh, 2, 0);
    lv_obj_align(title_sh, LV_ALIGN_TOP_MID, 2, 34);

    lv_obj_t* title = Text(s_root, "PRESS START", 0xFFFFFF, LV_OPA_COVER);
    lv_obj_set_style_text_letter_space(title, 2, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 32);

    // ---- 中央白框 ----
    lv_obj_t* panel = lv_obj_create(s_root);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, PANEL_W, PANEL_H);
    lv_obj_set_pos(panel, PANEL_X, PANEL_Y);
    lv_obj_set_style_radius(panel, 8, 0);
    lv_obj_set_style_bg_color(panel, Hex(0xFCF8ED), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, 3, 0);
    lv_obj_set_style_border_color(panel, Hex(0xF4D03F), 0);
    lv_obj_set_style_border_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_CLICKABLE);

    // ---- 两张图片（各按原始尺寸，彩色原图，不做 recolor） ----
    s_img_fish = MakeIcon(panel, ICON_X_FISH, ICON_Y_FISH, &img_fish_tank, 0);
    s_img_pot = MakeIcon(panel, ICON_X_POT, ICON_Y_POT, &img_potato, 1);

    // ---- 底部提示 ----
    lv_obj_t* hint = Text(s_root, "TAP TO START", 0xBFE3D0, LV_OPA_80);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);

    // ---- v18：去掉了 v17 的临时诊断红框 ----
    // 白线最终判定为「面板最边缘那一两列」的物理边界，不是 UI 画出来的。
    // 这里再补一层「右侧 1px 深色遮罩」把最外沿压暗，弱化白色闪烁感。
    Box(s_root, HM_W - 1, 0, 1, HM_H, 0, 0x101418);

    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);   // 等状态定时器决定
    ESP_LOGI(TAG, "init ok v18: no-diag, edge-mask, %dx%d", HM_W, HM_H);
}

void HomeSetVisible(bool on) {
    if (s_root == nullptr || on == s_visible) return;
    s_visible = on;
    if (on) {
        RefreshStatus();                            // 每次显示都刷一次时间/电量/信号
        lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_root);
    } else {
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    }
    ESP_LOGI(TAG, "%s", on ? "show" : "hide");
}

bool HomeVisible() {
    return s_visible;
}

bool HomeInited() {
    return s_root != nullptr;
}

void HomeSetWifiReady(bool ready) {
    s_wifi_ready = ready;
}

// 旧接口：状态栏现在自己按 20 秒定时刷新，这里的参数只用于覆盖时间文本，保留兼容
void HomeSetStatus(const char* wifi, const char* bat, const char* when) {
    (void)wifi;
    (void)bat;
    if (s_lbl_time != nullptr && when != nullptr) lv_label_set_text(s_lbl_time, when);
}
