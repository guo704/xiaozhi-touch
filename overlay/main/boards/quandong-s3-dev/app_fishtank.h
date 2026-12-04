#ifndef APP_FISHTANK_H
#define APP_FISHTANK_H

// 复古线框鱼缸（待机画面）
// 纯自绘 RGB565 光栅，写进一块 PSRAM 缓冲，再用 lv_image 显示。
// 不用 LVGL 的抗锯齿线条，保持 8-bit 像素风。
//
// 用法（必须在持有 LVGL 锁的情况下调用 Init）：
//   FishtankInit();                          // 创建缓冲 + 计时器
//   FishtankSetActive(idle && !screen_off);  // 待机显示，说话/聆听自动隐藏

void FishtankInit();
void FishtankSetActive(bool on);
bool FishtankActive();

// ===== 投喂 =====
// 请求一次投喂。线程安全：任何任务上下文（BLE 扫描回调 / MCP 工具）都可调用，
// 内部只置标志位，真正的食物生成在 LVGL 定时器（持锁）里完成。
void FishtankFeed();

// 累计投喂次数（存 NVS，掉电不丢）。鱼会随次数变大。
int FishtankFeedCount();

// 投喂序号：每次 FishtankFeed() 自增。板级 300ms 定时器靠它发现「刚投喂过」，
// 从而切到鱼缸画面 + 播音效（避免在 BLE 回调里直接碰 LVGL / 音频）。
unsigned FishtankFeedSeq();

#endif  // APP_FISHTANK_H
