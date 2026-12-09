#ifndef BLE_FEED_H
#define BLE_FEED_H

// BLE 投喂触发器
//
// micro:bit 倾斜时广播 "FISHFEED"（MakeCode 里一般是用
// bluetooth.setDeviceName("FISHFEED:1") 或 advertiseUrl 发出来的）。
// 这里开一个 NimBLE 的 observer（只扫描，不连接、不广播），
// 扫到含 "FISHFEED" 的广播且 RSSI 达标就调 FishtankFeed()。
//
// 注意：必须在 WiFi 起来之后再调用（BT 与 WiFi 共用射频，靠 coex 调度）。
void BleFeedInit();

// 扫描是否已真正跑起来（host sync 完成 + ble_gap_disc 返回 0）
bool BleFeedReady();

// 累计命中次数（调试用）
int BleFeedHits();

#endif  // BLE_FEED_H
