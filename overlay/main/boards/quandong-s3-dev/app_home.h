#ifndef APP_HOME_H
#define APP_HOME_H

// 主界面（复古街机风）：鱼缸 / 土豆 二选一
// 全屏 320x240，放在 lv_layer_top() 最上层。
//
// 用法（必须在持有 LVGL 锁的情况下调用）：
//   HomeInit(OnPick);            // 建界面，默认隐藏，等定时器显示
//   HomeSetVisible(true/false);  // 由 300ms 状态定时器决定
//   HomeSetStatus("WIFI", "BAT 82%", "06/18 14:30");   // 可选

typedef void (*HomePickCb)(int app);   // 0 = 鱼缸, 1 = 小智

void HomeInit(HomePickCb cb);
void HomeSetVisible(bool on);
bool HomeVisible();
void HomeSetStatus(const char* wifi, const char* bat, const char* when);

// WiFi 已初始化（能安全调用 esp_wifi_sta_get_ap_info）后置 true
// 未置位前状态栏信号格保持暗色，绝不调用 WiFi API（早期调用会挂死）
void HomeSetWifiReady(bool ready);
bool HomeInited();

#endif  // APP_HOME_H
