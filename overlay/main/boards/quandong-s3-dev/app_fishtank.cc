// 霓虹点阵鱼缸 —— 小智待机画面（v4：照资料重画）
//
// 画法全部来自用户给的参考实现（TFT_eSPI 版），核心思想：
//   * 纯黑背景，不使用任何实线，只用"圆点"拼形状
//   * 蓝色细长鱼 = 一串 fillCircle 拼出 ASCII 艺术 <O)))>< 的造型，尾巴正弦摆动
//   * 橙色圆胖鱼 = 多个橙色圆点随机簇拥成一团，眼睛是黄色圆点
//   * 气泡 = 彩色空心圆（drawCircle），向上飘 + 正弦左右摇摆
//   * 海草 = 间隔的荧光绿小圆点（每 6px 一个）排成正弦波浪
//
// 本文件是 LVGL 移植版：
//   * 没有 TFT_eSPI，用一块 320x240 RGB565 缓冲（PSRAM）+ lv_image 显示，
//     lv_timer 50ms 一帧，本身就是双缓冲（先画满再 invalidate），不会闪。
//   * Disc() = fillCircle 的等价物（实心圆点阵 + 1px 光晕，做出霓虹发光感）
//   * Circle() = drawCircle 的等价物（空心圆环，1px）
//
// 只在 idle 且亮屏时渲染，说话/聆听自动隐藏并停止刷新。

#include "app_fishtank.h"

#include <cmath>
#include <cstring>
#include <cstdlib>
#include <cstdint>

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <nvs.h>
#include <lvgl.h>

// 板子默认文本字体（main/CMakeLists.txt 里以 PRIVATE 方式定义，20px 常用汉字，含“豆”）
LV_FONT_DECLARE(BUILTIN_TEXT_FONT);

#define TAG "Fishtank"

static const int FT_W = 320;
static const int FT_H = 240;
static const int FT_FRAME_MS = 50;

// ---------------------------------------------------------------- 颜色（RGB565）

static inline uint16_t C565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (uint16_t)(b >> 3));
}

static const uint16_t COL_BLUE   = C565(0, 255, 255);    // 亮蓝（青）
static const uint16_t COL_ORANGE = C565(255, 100, 0);    // 橙
static const uint16_t COL_YELLOW = C565(255, 255, 0);    // 亮黄
static const uint16_t COL_GREEN  = C565(50, 255, 50);    // 荧光绿
static const uint16_t COL_FOOD   = C565(255, 200, 40);   // 食物颗粒：金黄

static const uint16_t COL_BUBBLE[3] = {
    C565(0, 255, 255),   // 蓝
    C565(255, 255, 0),   // 黄
    C565(255, 140, 0),   // 橙
};

// ---------------------------------------------------------------- 状态

static uint16_t* s_buf = nullptr;
static lv_obj_t* s_img = nullptr;
static lv_obj_t* s_name = nullptr;   // 待机画面右下角的名字标签：豆豆豆
static lv_image_dsc_t s_dsc;
static lv_timer_t* s_timer = nullptr;
static bool s_active = false;
static bool s_inited = false;
static uint32_t s_frame = 0;

struct Fish {
    float x, y;
    float vx, vy;
    float phase;          // 尾巴摆动相位
    uint8_t type;         // 0 = 蓝色细长鱼, 1 = 橙色圆胖鱼
    uint8_t on;           // 圆胖鱼的点数
    int8_t ox[14];        // 圆胖鱼的点偏移（预先算好，避免每帧抖动）
    int8_t oy[14];
    // ===== 抢食状态 =====
    bool chasing;         // 正在冲向食物
    uint32_t chase_at;    // 帧号：到这一帧才开始追（做出分批出发的效果）
    int8_t face;          // 朝向：1=朝右 -1=朝左（避免追垂直目标时来回翻）
};

// 食物颗粒：从屏幕顶部掉落，受重力加速，落底停留几秒后消失
struct Food {
    float x, y;
    float vy;
    bool alive;
    bool landed;
    uint32_t landed_ms;   // 落底时的帧号（50ms/帧）
};

struct Bubble {
    float x, y;
    float speedY;
    float phase;
    uint8_t color;        // 0 蓝 1 黄 2 橙
};

struct Weed {
    int baseX;
    int height;
    float phase;
};

static const int FISH_N = 5;
static const int BUB_N = 14;
static const int WEED_N = 9;
static const int FOOD_N = 15;          // 食物颗粒池（最多 15 个）

static Fish s_fish[FISH_N];
static Bubble s_bub[BUB_N];
static Weed s_weed[WEED_N];
static Food s_food[FOOD_N];

// ===== 投喂状态 =====
static volatile bool s_feed_req = false;     // 有未处理的投喂请求
static volatile unsigned s_feed_seq = 0;     // 投喂序号（板级定时器靠它感知）
static int s_feed_count = 0;                 // 累计投喂次数（NVS 持久化）
static int s_eat_flash = 0;                  // 刚吃到东西时闪一下的余帧

static const char* kNvsNs = "fishtank";      // NVS namespace（<=15 字符）
static const char* kNvsKey = "feed";

// ---------------------------------------------------------------- 基础原语

static inline uint32_t Hash32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static inline uint16_t Shade(uint16_t c, int f) {
    if (f >= 255) return c;
    if (f <= 0) return 0;
    int r = (c >> 11) & 0x1F;
    int g = (c >> 5) & 0x3F;
    int b = c & 0x1F;
    r = r * f / 255; g = g * f / 255; b = b * f / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline void Px(int x, int y, uint16_t c) {
    if ((unsigned)x < (unsigned)FT_W && (unsigned)y < (unsigned)FT_H) {
        s_buf[y * FT_W + x] = c;
    }
}

// fillCircle 等价物：实心圆点阵 + 外圈 1px 光晕（霓虹感）
// g：整体亮度 0..255，用来做远近/呼吸差异
static void Disc(int cx, int cy, int r, uint16_t c, int g) {
    uint16_t core = Shade(c, g);
    uint16_t halo = Shade(c, (g * 40) >> 8);
    int ro = r + 1;
    int r2 = r * r + r;          // 略大于 r²，让圆看起来饱满一点
    int ro2 = ro * ro;
    for (int dy = -ro; dy <= ro; dy++) {
        int y = cy + dy;
        if ((unsigned)y >= (unsigned)FT_H) continue;
        for (int dx = -ro; dx <= ro; dx++) {
            int x = cx + dx;
            if ((unsigned)x >= (unsigned)FT_W) continue;
            int d2 = dx * dx + dy * dy;
            if (d2 <= r2) {
                s_buf[y * FT_W + x] = core;
            } else if (d2 <= ro2) {
                s_buf[y * FT_W + x] = halo;
            }
        }
    }
}

// drawCircle 等价物：空心圆环，1px
static void Circle(int cx, int cy, int r, uint16_t c) {
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        Px(cx + x, cy + y, c); Px(cx - x, cy + y, c);
        Px(cx + x, cy - y, c); Px(cx - x, cy - y, c);
        Px(cx + y, cy + x, c); Px(cx - y, cy + x, c);
        Px(cx + y, cy - x, c); Px(cx - y, cy - x, c);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

static float RandF(float lo, float hi) {
    return lo + (hi - lo) * ((float)(esp_random() % 10000) / 10000.0f);
}

// ---------------------------------------------------------------- 场景初始化

static void SpawnFish() {
    for (int i = 0; i < FISH_N; i++) {
        Fish& f = s_fish[i];
        memset(&f, 0, sizeof(f));
        f.type = (uint8_t)(i % 2);                  // 蓝细长 / 橙圆胖 交替
        f.x = RandF(56.0f, (float)(FT_W - 56));
        f.y = RandF(44.0f, (float)(FT_H - 60));
        float sp = RandF(0.6f, 1.5f) * (f.type ? 0.8f : 1.15f);
        if (esp_random() & 1) sp = -sp;
        f.vx = sp;
        f.vy = RandF(-0.22f, 0.22f);
        f.phase = RandF(0.0f, 6.28f);
        f.face = (sp >= 0.0f) ? 1 : -1;
        f.chasing = false;
        f.chase_at = 0;

        if (f.type == 1) {
            // 橙胖鱼：12 次采样，八成留下 → 随机簇拥成一团
            int n = 0;
            for (int k = 0; k < 12; k++) {
                if ((int)(esp_random() % 10) <= 1) continue;      // 两成丢弃
                f.ox[n] = (int8_t)((int)(esp_random() % 23) - 11);
                f.oy[n] = (int8_t)((int)(esp_random() % 17) - 8);
                n++;
            }
            if (n < 4) {                                          // 兜底
                f.ox[0] = 0;  f.oy[0] = 0;
                f.ox[1] = -5; f.oy[1] = -3;
                f.ox[2] = 5;  f.oy[2] = 3;
                f.ox[3] = -4; f.oy[3] = 4;
                n = 4;
            }
            f.on = (uint8_t)n;
        }
    }
}

static void SpawnBubbles() {
    for (int i = 0; i < BUB_N; i++) {
        Bubble& b = s_bub[i];
        b.x = RandF(10.0f, (float)(FT_W - 10));
        b.y = RandF(0.0f, (float)FT_H);
        b.speedY = RandF(0.5f, 1.5f);
        b.phase = RandF(0.0f, 6.28f);
        b.color = (uint8_t)(esp_random() % 3);
    }
}

static void SpawnWeeds() {
    for (int i = 0; i < WEED_N; i++) {
        Weed& w = s_weed[i];
        w.baseX = 18 + i * (FT_W - 36) / (WEED_N - 1);
        w.height = 50 + (int)(esp_random() % 80);
        w.phase = RandF(0.0f, 6.28f);
    }
}

// ---------------------------------------------------------------- 投喂 / 食物

static void ClearFood() {
    memset(s_food, 0, sizeof(s_food));
}

static void LoadFeedCount() {
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, kNvsKey, &v) == ESP_OK && v > 0 && v < 100000) {
            s_feed_count = (int)v;
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "feed count loaded: %d", s_feed_count);
}

static void SaveFeedCount() {
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, kNvsKey, (int32_t)s_feed_count);
        nvs_commit(h);
        nvs_close(h);
    }
}

// 鱼随投喂次数变大（最多 +22%），做出养成感
static float SizeK() {
    float k = 1.0f + (float)s_feed_count * 0.012f;
    if (k > 1.22f) k = 1.22f;
    return k;
}

// 真正生成食物（只在 LVGL 定时器里调用，已持锁）
static void DoFeed() {
    s_feed_count++;
    SaveFeedCount();

    int want = 5 + (int)(esp_random() % 4);      // 5~8 颗
    int made = 0;
    for (int i = 0; i < FOOD_N && made < want; i++) {
        if (s_food[i].alive) continue;
        Food& fo = s_food[i];
        fo.x = RandF(60.0f, (float)(FT_W - 60));  // 左右各留出鱼身的空间
        fo.y = 8.0f;                             // 屏幕顶部
        fo.vy = 0.2f;
        fo.alive = true;
        fo.landed = false;
        fo.landed_ms = 0;
        made++;
    }

    // 鱼分批出发：0~1.6 秒随机延迟，做出「抢食」的层次感
    for (int i = 0; i < FISH_N; i++) {
        s_fish[i].chasing = false;
        s_fish[i].chase_at = s_frame + (esp_random() % 32);
    }

    ESP_LOGI(TAG, "feed #%d: %d food spawned, sizeK=%.2f", s_feed_count, made, SizeK());
}

// ---------------------------------------------------------------- 绘制：海草

static void DrawWeeds() {
    // 资料里 timeSec 单位是秒；我们 50ms/帧，等价换算
    float t = (float)s_frame * ((float)FT_FRAME_MS / 1000.0f);
    int base = FT_H - 8;
    for (int i = 0; i < WEED_N; i++) {
        const Weed& w = s_weed[i];
        int k = 0;
        for (int y = base; y > base - w.height; y -= 5, k++) {
            float wave = sinf(t * 2.5f + (float)y * 0.05f + w.phase) * 12.0f;
            int x = w.baseX + (int)wave;
            float tt = (float)(base - y) / (float)w.height;
            // 越往上越亮，做出荧光棒的渐亮感
            int g = 165 + (int)(tt * 80.0f);
            // 轻微闪烁（每个点相位不同），幅度小，不破坏形状
            g += (int)(Hash32((uint32_t)(i * 131 + k * 17)) & 15) - 8;
            Disc(x, y, 1, COL_GREEN, g);
        }
    }
}

// ---------------------------------------------------------------- 绘制：鱼

// ---------------------------------------------------------------- 符号笔触（鱼用）

// 鱼的造型字符串：头 <  身体 O  尾 )))  尾鳍 ><
static const char* FISH_ART = "<O))><";

// 单个发光点：1px 芯 + 4 邻域淡光晕
static void GlowPx(int x, int y, uint16_t c, int g) {
    Px(x, y, Shade(c, g));
    uint16_t h = Shade(c, (g * 24) >> 8);
    Px(x + 1, y, h);
    Px(x - 1, y, h);
    Px(x, y + 1, h);
    Px(x, y - 1, h);
}

// 沿线段每隔 pitch 像素打一个发光点
static void SegDots(float x0, float y0, float x1, float y1, int pitch,
                    uint16_t c, int g, float* out, int& n, int cap) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    int steps = (int)lroundf(len / (float)pitch);
    if (steps < 1) steps = 1;
    for (int i = 0; i <= steps && n + 1 < cap; i++) {
        float t = (float)i / (float)steps;
        out[n++] = x0 + dx * t;
        out[n++] = y0 + dy * t;
    }
}

// 沿椭圆弧打点（角度用弧度）
static void ArcDots(float cx, float cy, float rx, float ry, float a0, float a1,
                    int pitch, float* out, int& n, int cap) {
    float len = fabsf(a1 - a0) * 0.5f * (rx + ry);
    int steps = (int)lroundf(len / (float)pitch);
    if (steps < 2) steps = 2;
    for (int i = 0; i <= steps && n + 1 < cap; i++) {
        float a = a0 + (a1 - a0) * (float)i / (float)steps;
        out[n++] = cx + rx * cosf(a);
        out[n++] = cy + ry * sinf(a);
    }
}

// 点距（每个发光点之间 3px）
#define SYM_PITCH 3

// 画一个符号：x,y 是外框左上角，S 是外框边长；mirror 时左右翻转
static void Symbol(char ch, int x, int y, int S, uint16_t c, bool mirror, int g) {
    float pts[64];
    int n = 0;
    float R = (float)(S - 1) * 0.5f;          // 半径
    float cx = R, cy = R;                     // 局部圆心
    float last = (float)(S - 1);

    switch (ch) {
        case 'O':                             // 身体：整圈圆环
            ArcDots(cx, cy, R, R, 0.0f, 6.2831853f, SYM_PITCH, pts, n, 64);
            break;
        case '(':                             // 左弧
            ArcDots(last, cy, R, R, 1.5707963f, 4.7123890f, SYM_PITCH, pts, n, 64);
            break;
        case ')':                             // 右弧
            ArcDots(0.0f, cy, R, R, -1.5707963f, 1.5707963f, SYM_PITCH, pts, n, 64);
            break;
        case '<':                             // 尖角朝左
            SegDots(last, 0.0f, 0.0f, cy, SYM_PITCH, c, g, pts, n, 64);
            SegDots(0.0f, cy, last, last, SYM_PITCH, c, g, pts, n, 64);
            break;
        case '>':                             // 尖角朝右
            SegDots(0.0f, 0.0f, last, cy, SYM_PITCH, c, g, pts, n, 64);
            SegDots(last, cy, 0.0f, last, SYM_PITCH, c, g, pts, n, 64);
            break;
        default:
            return;
    }

    for (int i = 0; i + 1 < n; i += 2) {
        float lx = pts[i];
        float ly = pts[i + 1];
        if (mirror) lx = last - lx;
        GlowPx(x + (int)lroundf(lx), y + (int)lroundf(ly), c, g);
    }
}

// 符号鱼：<O))><
//   * 所有笔画都是「点距 3px」的发光点，尖角/括号外框 15px，身体 O 外框 13px
//   * 尾巴整段一起上下弯，相位只错一点，像鳍片连成的弧
static void DrawSymbolFish(const Fish& f) {
    int dir = (f.face >= 0) ? 1 : -1;
    int n = (int)strlen(FISH_ART);
    uint16_t c = (f.type == 0) ? COL_BLUE : COL_ORANGE;
    bool mirror = (dir > 0);          // 朝右时左右翻转，嘴才朝前
    int cursor = (int)f.x;            // 头部外沿（前进方向那一端）
    int cy = (int)f.y;
    float k = SizeK();                // 喂得越多，鱼越大（最多 +22%）

    for (int i = 0; i < n; i++) {
        char ch = FISH_ART[i];
        int S = (int)lroundf(((ch == 'O') ? 11.0f : 13.0f) * k);   // 尖角/括号比身体大两像素

        // 尾摆：头/身不动，尾巴越往后摆幅越大
        float amp = (i <= 1) ? 0.0f : (float)(i - 1) * 0.7f;
        int wy = (int)lroundf(sinf(f.phase - (float)i * 0.10f) * amp);

        int gx, gy;
        if (dir > 0) gx = cursor - S; else gx = cursor;
        gy = cy - S / 2 + wy;

        Symbol(ch, gx, gy, S, c, mirror, 255);
        if (f.type == 1) {                       // 橙胖鱼整体再描一遍 → 笔画更粗
            Symbol(ch, gx + 1, gy + 1, S, c, mirror, 140);
        }

        // 眼睛：身体靠头那一侧的上半部
        if (ch == 'O') {
            int ex = mirror ? (gx + S - 1 - 4) : (gx + 4);
            GlowPx(ex, gy + 3, COL_YELLOW, 255);
        }

        // 步进：括号尾鳍之间贴紧一点，其余 13px；都随体型缩放
        int adv = (int)lroundf(((ch == ')') ? 8.0f : 13.0f) * k);
        if (i >= n - 2) adv = (int)lroundf(9.0f * k);   // 尾鳍两片（末两个符号）
        cursor += (dir > 0) ? -adv : adv;
    }
}

// ---------------------------------------------------------------- 绘制：气泡

static void DrawBubbles() {
    float t = (float)s_frame * ((float)FT_FRAME_MS / 1000.0f);
    for (int i = 0; i < BUB_N; i++) {
        const Bubble& b = s_bub[i];
        int offsetX = (int)(sinf(t * 2.0f + b.phase) * 4.0f);
        int x = (int)b.x + offsetX;
        int y = (int)b.y;
        Circle(x, y, 3, COL_BUBBLE[b.color]);       // 空心圆 = drawCircle
    }
}

// ---------------------------------------------------------------- 绘制：食物

static void DrawFood() {
    for (int i = 0; i < FOOD_N; i++) {
        const Food& fo = s_food[i];
        if (!fo.alive) continue;
        int x = (int)fo.x;
        int y = (int)fo.y;
        // 轻微闪烁：每帧亮度略变，像水里的细小颗粒在反光
        int g = 190 + (int)(Hash32((uint32_t)(i * 37 + s_frame)) & 65);
        if (fo.landed) g = (g * 3) / 4;              // 沉底后暗一点
        Disc(x, y, 1, COL_FOOD, g);
        if (!fo.landed) {
            GlowPx(x, y - 2, COL_FOOD, 70);          // 下落时上方拖一点光尾
        }
    }
}

// ---------------------------------------------------------------- 动画推进

static void Step() {
    s_frame++;

    // ===== 食物：重力下落 + 触底停留 5 秒 =====
    for (int i = 0; i < FOOD_N; i++) {
        Food& fo = s_food[i];
        if (!fo.alive) continue;
        if (!fo.landed) {
            fo.vy += 0.20f;                          // 重力加速度（50ms/帧）
            if (fo.vy > 3.2f) fo.vy = 3.2f;          // 限速，免得一帧穿过底部
            fo.y += fo.vy;
            if (fo.y > (float)(FT_H - 30)) {         // 触底
                fo.y = (float)(FT_H - 30);
                fo.vy = 0.0f;
                fo.landed = true;
                fo.landed_ms = s_frame;
            }
        } else if (s_frame - fo.landed_ms > 100) {   // 落底 5 秒（100 帧 @50ms）后消失
            fo.alive = false;
        }
    }

    // ===== 鱼：抢食 / 自由漫游 =====
    for (int i = 0; i < FISH_N; i++) {
        Fish& f = s_fish[i];

        // 找最近的食物
        int best = -1;
        float bd2 = 1e30f;
        for (int j = 0; j < FOOD_N; j++) {
            if (!s_food[j].alive) continue;
            float dx = s_food[j].x - f.x;
            float dy = s_food[j].y - f.y;
            float d2 = dx * dx + dy * dy;
            if (d2 < bd2) { bd2 = d2; best = j; }
        }

        // 到点才开始追（喂食时给每条鱼随机延迟，做出分批抢食）
        if (best >= 0 && !f.chasing && s_frame >= f.chase_at) {
            f.chasing = true;
        }

        if (f.chasing) {
            if (best < 0) {
                f.chasing = false;                   // 食物都被吃光，回到漫游
            } else {
                float dx = s_food[best].x - f.x;
                float dy = s_food[best].y - f.y;
                float d = sqrtf(dx * dx + dy * dy);
                if (d < 10.0f) {
                    s_food[best].alive = false;      // 吃到
                    s_eat_flash = 8;
                    f.chasing = false;
                    f.vx = (dx >= 0.0f ? 1.0f : -1.0f) * RandF(0.6f, 1.2f);
                    f.vy = RandF(-0.2f, 0.2f);
                    f.chase_at = s_frame + 40;       // 吃完至少 2 秒后再追下一颗
                } else {
                    // 速度 = 距离 * 0.05，限制在 [1.1, 4.0] px/帧
                    float sp = d * 0.05f;
                    if (sp < 1.1f) sp = 1.1f;
                    if (sp > 4.0f) sp = 4.0f;
                    f.vx = dx / d * sp;
                    f.vy = dy / d * sp;
                }
            }
        }

        // 朝向只在横向速度足够大时才更新，避免追垂直目标时左右乱翻
        if (fabsf(f.vx) > 0.25f) f.face = (f.vx > 0.0f) ? 1 : -1;

        f.x += f.vx;
        f.y += f.vy;
        f.phase += (f.type == 0) ? 0.62f : 0.45f;   // 资料里尾巴 sin(t*15) 很快

        // 边界：抢食时允许再往下/往外一点，否则够不到落底的食物
        float xmin = f.chasing ? 40.0f : 52.0f;
        float xmax = f.chasing ? (float)(FT_W - 40) : (float)(FT_W - 52);
        float ymin = 24.0f;
        float ymax = f.chasing ? (float)(FT_H - 16) : (float)(FT_H - 46);

        if (f.x < xmin) { f.x = xmin; if (!f.chasing) f.vx = -f.vx; }
        if (f.x > xmax) { f.x = xmax; if (!f.chasing) f.vx = -f.vx; }
        if (f.y < ymin) { f.y = ymin; if (!f.chasing) f.vy = -f.vy; }
        if (f.y > ymax) { f.y = ymax; if (!f.chasing) f.vy = -f.vy; }

        if (!f.chasing && (esp_random() % 240) == 0) f.vy = RandF(-0.26f, 0.26f);
    }

    if (s_eat_flash > 0) s_eat_flash--;

    for (int i = 0; i < BUB_N; i++) {
        Bubble& b = s_bub[i];
        b.y -= b.speedY;
        if (b.y < -10.0f) {                          // 飘出顶部：回底部重生
            b.y = (float)FT_H + RandF(10.0f, 30.0f);
            b.x = RandF(10.0f, (float)(FT_W - 10));
            b.speedY = RandF(0.5f, 1.5f);
            b.color = (uint8_t)(esp_random() % 3);
        }
    }
}

static void RenderFrame() {
    memset(s_buf, 0, (size_t)FT_W * FT_H * 2);   // 纯黑背景
    DrawWeeds();
    DrawBubbles();
    DrawFood();                                  // 食物画在鱼底下（鱼抢食时压在上面）
    for (int i = 0; i < FISH_N; i++) {
        DrawSymbolFish(s_fish[i]);
    }
    if (s_img != nullptr) lv_obj_invalidate(s_img);
}

static void TimerCb(lv_timer_t* /*t*/) {
    if (!s_active || s_buf == nullptr) return;
    if (s_feed_req) {          // 有投喂请求：在这里生成食物（已持 LVGL 锁）
        s_feed_req = false;
        DoFeed();
    }
    Step();
    RenderFrame();
}

// ---------------------------------------------------------------- 对外接口

void FishtankInit() {
    if (s_inited) return;
    s_inited = true;

    size_t bytes = (size_t)FT_W * FT_H * 2;
    s_buf = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_buf == nullptr) {
        ESP_LOGW(TAG, "PSRAM alloc %u failed, try internal", (unsigned)bytes);
        s_buf = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    if (s_buf == nullptr) {
        ESP_LOGE(TAG, "framebuffer alloc failed (%u bytes)", (unsigned)bytes);
        return;
    }
    memset(s_buf, 0, bytes);

    memset(&s_dsc, 0, sizeof(s_dsc));
    s_dsc.data_size = (uint32_t)bytes;
    s_dsc.data = (const uint8_t*)s_buf;
    s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_dsc.header.w = FT_W;
    s_dsc.header.h = FT_H;
    s_dsc.header.stride = FT_W * 2;

    // 放在最上层：待机时整屏显示（screensaver 语义），一说话立刻隐藏，聊天 UI 原样回来。
    // 不能放 lv_layer_bottom()——小智的 container_/content_ 都是不透明黑底，会把它完全盖住。
    lv_obj_t* parent = lv_layer_top();
    s_img = lv_image_create(parent);
    lv_image_set_src(s_img, &s_dsc);
    lv_obj_set_size(s_img, FT_W, FT_H);
    lv_obj_align(s_img, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_clear_flag(s_img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_img, LV_OBJ_FLAG_HIDDEN);          // 默认不显示，等 idle

    // 名字标签：唤醒词仍是「你好小智」，但它在屏上叫「豆豆豆」
    s_name = lv_label_create(parent);
    lv_label_set_text(s_name, "豆豆豆");
    lv_obj_set_style_text_font(s_name, &BUILTIN_TEXT_FONT, 0);
    lv_obj_set_style_text_color(s_name, lv_color_hex(0x66E0A3), 0);   // 荧光绿，和鱼缸同色系
    lv_obj_set_style_text_opa(s_name, LV_OPA_70, 0);
    lv_obj_align(s_name, LV_ALIGN_BOTTOM_RIGHT, -8, -4);
    lv_obj_clear_flag(s_name, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_name, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_name, LV_OBJ_FLAG_HIDDEN);

    SpawnFish();
    SpawnBubbles();
    SpawnWeeds();
    ClearFood();
    LoadFeedCount();
    RenderFrame();                                        // 先画一帧，显示时不闪

    s_timer = lv_timer_create(TimerCb, FT_FRAME_MS, nullptr);
    ESP_LOGI(TAG, "init ok v12-feed (gravity+chase+cooldown) (<O))>< pitch3 13/11 + ring bubbles + thin weeds + food), "
                  "fb=%p (%u bytes), fish=%d bub=%d weed=%d food=%d, %dms/frame, feedCount=%d",
             s_buf, (unsigned)bytes, FISH_N, BUB_N, WEED_N, FOOD_N, FT_FRAME_MS, s_feed_count);
}

// ---------------------------------------------------------------- 投喂对外接口

void FishtankFeed() {
    // 第二层防抖（第一层在 BLE 扫描回调里）：
    // 无论谁调用（BLE / MCP 语音 / 以后可能的 UDP），5 秒内只接受一次。
    static int64_t last_us = 0;
    int64_t now = esp_timer_get_time();
    if (last_us != 0 && (now - last_us) < 5 * 1000 * 1000LL) {
        ESP_LOGW(TAG, "feed ignored (cooldown %lld ms)", (now - last_us) / 1000LL);
        return;
    }
    last_us = now;

    s_feed_req = true;
    s_feed_seq++;
    ESP_LOGI(TAG, "feed requested, seq=%u, free_internal=%u free_psram=%u",
             s_feed_seq,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

int FishtankFeedCount() {
    return s_feed_count;
}

unsigned FishtankFeedSeq() {
    return s_feed_seq;
}

void FishtankSetActive(bool on) {
    if (!s_inited || s_img == nullptr) return;
    if (on == s_active) return;
    s_active = on;
    if (on) {
        lv_obj_clear_flag(s_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_img);       // 保证压在状态栏/按钮之上
        lv_obj_invalidate(s_img);
        if (s_name != nullptr) {
            lv_obj_clear_flag(s_name, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_name);  // 名字标签要压在图上面
        }
    } else {
        lv_obj_add_flag(s_img, LV_OBJ_FLAG_HIDDEN);
        if (s_name != nullptr) lv_obj_add_flag(s_name, LV_OBJ_FLAG_HIDDEN);
    }
    ESP_LOGI(TAG, "%s", on ? "show" : "hide");
}

bool FishtankActive() {
    return s_active;
}
