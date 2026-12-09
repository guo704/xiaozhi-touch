// Pico 修改版：在原 LCDWiki quandong-s3-dev 板子上加入 FT6336G 电容触摸
// 屏幕上只放一个按钮：打断小智说话 / 停止聆听 -> 回到待命(idle)。
// 开始说话走语音唤醒词「你好小智」或 BOOT 键，不再用屏幕按钮。
// 触摸映射已实测定死（不需要标定）：屏幕x = 319 - 原始y，屏幕y = 原始x
// BOOT 键改为电源键：短按=屏幕亮/灭，长按 3 秒=关机（深度睡眠），关机后按一下=开机
// 触摸引脚来自 LCDWiki 官方 wiki（E32C28P/E32N28P 引脚表）：
//   TP SDA=IO16  TP SCL=IO15   TP RST=IO18   TP INT=IO17
//   注意：TP 的 I2C 与音频 ES8311 共用同一路总线（IO15/IO16），所以直接复用 codec_i2c_bus_

#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
#include "display/lcd_display.h"
#include "esp_lcd_ili9341.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "esp_http_client.h"
#include "assets/lang_config.h"   // Pico: Lang::Sounds::OGG_POPUP（投喂音效）
#include "app_fishtank.h"   // Pico: 待机画面（复古线框鱼缸）
#include "app_home.h"       // Pico: 主界面（App 抽屉：鱼缸 / 小智）
#include "ble_feed.h"       // Pico: BLE 投喂触发（NimBLE 扫描 micro:bit 广播）

#include <cstdio>
#include <cstring>
#include <cctype>
#include <vector>
#include <string>
#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <driver/rtc_io.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <freertos/queue.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <wifi_station.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <cmath>

// ===== Pico: 网络音乐服务（树莓派 music/server.py）=====
// 注意：树莓派 IP 变了要改这里重新编译（默认 192.168.0.170:8088）
#ifndef MUSIC_SERVER_HOST
#define MUSIC_SERVER_HOST "192.168.0.170"
#endif
#ifndef MUSIC_SERVER_PORT
#define MUSIC_SERVER_PORT 8088
#endif

#define TAG "QuandongS3DevBoard"

// 板子默认文本字体（main/CMakeLists.txt 里以 PRIVATE 方式定义）
LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
// 图标字体（xiaozhi-fonts 组件 glob 编译，引用不增加体积）
// 已核对 cmap：font_awesome_14/16/20/30_4 都含 U+F060 (fa-arrow-left)
LV_FONT_DECLARE(font_awesome_20_4);

// 图标码位改正（仅供参考，按钮现在改为绘制图形，不再用字体）：
// U+F130 麦克风 / U+F04D 停止。注意 fa-light 字体里没有 U+F053。
#define TOUCH_ICON_TALK "\xEF\x84\xB0"
#define TOUCH_ICON_STOP "\xEF\x81\x8D"

// 逻辑屏幕尺寸（横屏）
#define SCR_W 320
#define SCR_H 240

// Init ili9341 by custom cmd
static const ili9341_lcd_init_cmd_t vendor_specific_init[] = {
    {0xCF, (uint8_t []){0x00, 0xC1, 0x30}, 3, 0},
    {0xED, (uint8_t []){0x64, 0x03,0x12,0x81}, 4, 0},
    {0xE8, (uint8_t []){0x85,0x00,0x78}, 3, 0},
    {0xCB, (uint8_t []){0x39,0x2C,0x00,0x34,0x02}, 5, 0},
    {0xF7, (uint8_t []){0x20}, 1, 0},
    {0xEA, (uint8_t []){0x00,0x00}, 2, 0},
    {0xC0, (uint8_t []){0x13}, 1, 0},
    {0xC1, (uint8_t []){0x13}, 1, 0},
    {0xC5, (uint8_t []){0x22,0x35}, 2, 0},
    {0xC7, (uint8_t []){0xBD}, 1, 0},
    {0, (uint8_t []){0}, 0x11, 0},
    {0x36, (uint8_t []){0x08}, 1, 0},
    {0xB6, (uint8_t []){0x0A,0xA2}, 2, 0},
    {0x3A, (uint8_t []){0x55}, 1, 0},
    {0xF6, (uint8_t []){0x01,0x30}, 2, 0},
    {0xB1, (uint8_t []){0x00,0x1B}, 2, 0},
    {0xF2, (uint8_t []){0x00}, 1, 0},
    {0x26, (uint8_t []){0x01}, 1, 0},
    {0xE0, (uint8_t []){0x0F, 0x35, 0x31, 0x0B, 0x0E, 0x06, 0x49, 0xA7, 0x33, 0x07, 0x0F, 0x03, 0x0C, 0x0A, 0x00}, 15, 0},
    {0xE1, (uint8_t []){0x00, 0x0A, 0x0F, 0x04, 0x11, 0x08, 0x36, 0x58, 0x4D, 0x07, 0x10, 0x0C, 0x32, 0x34, 0x0F}, 15, 0},

    {0, (uint8_t []){0}, 0x11, 0},
    {0, (uint8_t []){0}, 0x29, 0},
};

class QuandongS3DevBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t codec_i2c_bus_;
    Button boot_button_;
    LcdDisplay* display_;

    // ===== Pico 新增：触摸 =====
    esp_lcd_touch_handle_t tp_ = nullptr;
    lv_obj_t* btn_stop_ = nullptr;        // 唯一的屏幕按钮：打断 / 待命
    lv_obj_t* icon_square_ = nullptr;     // 按钮上的白色停止方块（画出来的，不依赖字体）
    esp_timer_handle_t ui_timer_ = nullptr;
    // ===== Pico 诊断：触摸坐标可视化 =====
    lv_indev_t* touch_indev_ = nullptr;
    uint16_t dbg_raw_x_ = 0;
    uint16_t dbg_raw_y_ = 0;
    bool tp_prev_pressed_ = false;
    bool want_idle_ = false;      // 按过按钮：一直推进到 idle 为止
    bool seen_idle_ = false;      // 曾经真正进入过 idle（区分「被唤醒」与「开机自启流程」）
    bool screen_off_ = false;     // BOOT 短按：屏幕软关（只关背光）
    int  stop_ui_active_ = -1;    // 红键高亮态缓存（-1=未初始化），只在变化时才改样式，避免每 300ms 重绘
    int  stop_ui_vis_ = -1;       // 红键可见性缓存（1=显示 0=隐藏）
    bool stop_ui_fg_ = false;     // 红键是否已提到最前（鱼缸/放歌时需要压在鱼缸层上面）
    int  home_btn_vis_ = -1;      // 「主页」按钮可见性缓存
    bool home_btn_fg_ = false;    // 「主页」按钮是否已提到最前

    // ===== Pico 新增：主界面（App 抽屉） =====
    enum AppMode { kAppHome = 0, kAppFishtank = 1, kAppChat = 2 };
    volatile int app_mode_ = kAppHome;
    lv_obj_t* btn_home_ = nullptr;       // 右上角「主页」返回按钮

    // ===== Pico 新增：网络音乐播放 =====
    TaskHandle_t music_task_ = nullptr;
    volatile bool music_stop_ = false;
    std::string music_name_;
    static const int MUSIC_CHUNK_SAMPLES = 1440;   // 60ms @ 24000Hz

    // ===== Pico 新增：BLE 投喂 =====
    bool ble_started_ = false;          // NimBLE 是否已启动（等 WiFi 就绪）
    unsigned last_feed_seq_ = 0;        // 上次看到的投喂序号
    int64_t feed_show_until_us_ = 0;    // 投喂后强制显示鱼缸到什么时候（0=不在投喂展示中）
    int mode_before_feed_ = kAppChat;   // 投喂前的模式，展示结束要回去


    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SPI_SCK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        // Pico: BOOT 键 = 电源键
        //   短按 -> 屏幕亮/灭（开机状态下）；启动未联网时 -> 进配网
        //   长按 3 秒 -> 关机（深度睡眠，按一下 BOOT 唤醒开机）
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            ToggleScreen();
        });
        boot_button_.OnLongPress([this]() {
            PowerOff();
        });
    }

    // ===== Pico 新增：电源键 =====
    void ToggleScreen() {
        screen_off_ = !screen_off_;
        GetBacklight()->SetBrightness(screen_off_ ? 0 : 100);
        ESP_LOGI(TAG, "screen %s", screen_off_ ? "OFF" : "ON");
    }

    // Pico: 投喂音效（PlaySound 同步解码，必须独立任务，不能占用 UI 定时器）
    static void FeedSoundTask(void* arg) {
        (void)arg;
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        vTaskDelete(nullptr);
    }

    // Pico: NimBLE 启动（独立任务，避免阻塞 LVGL 定时器）
    static void BleStartTask(void* arg) {
        (void)arg;
        ESP_LOGI(TAG, "ble task start, free_internal=%u",
                 (unsigned)esp_get_free_heap_size());
        BleFeedInit();
        ESP_LOGI(TAG, "ble task done, ready=%d", (int)BleFeedReady());
        vTaskDelete(nullptr);
    }

    // Pico v33: 原实现 xTaskCreate(4096 words = 16KB 内部栈) 必然失败
    //（WiFi/NimBLE/音乐占满内部 SRAM，free ~18KB 且碎片化，连 4KB 连续块都难拿）。
    // 关机是终点，直接在按钮回调里跑即可，官方板子也是这么做的。
    void PowerOff() {
        ESP_LOGI(TAG, "power off requested (inline)");
        DoPowerOff();
    }

    void DoPowerOff() {
        ESP_LOGI(TAG, "POWER OFF: deep sleep, wake by BOOT/GPIO%d low", (int)BOOT_BUTTON_GPIO);
        // 1) 屏幕提示一下（临时创建标签，退出前不需要清理）
        {
            DisplayLockGuard lock(static_cast<Display*>(display_));
            lv_obj_t* bye = lv_label_create(lv_layer_sys());
            lv_label_set_text(bye, "关机中…");
            lv_obj_set_style_text_color(bye, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_font(bye, display_->GetTextFont(), 0);
            lv_obj_center(bye);
        }
        // 2) 关功放输出、灭灯、灭背光
        auto* codec = GetAudioCodec();
        if (codec != nullptr) {
            codec->EnableOutput(false);
        }
        if (!screen_off_) {
            GetBacklight()->SetBrightness(0);
        }
        if (GetLed() != nullptr) {
            static_cast<SingleLed*>(GetLed())->TurnOff();
        }
        vTaskDelay(pdMS_TO_TICKS(600));

        // 3) 等按键松开（否则刚睡下就被自己按住的那一下唤醒）
        for (int i = 0; i < 120 && gpio_get_level(BOOT_BUTTON_GPIO) == 0; ++i) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        // 4) 唤醒源 = BOOT 键按下（低电平）
        gpio_config_t io_conf = {};
        io_conf.pin_bit_mask = (1ULL << BOOT_BUTTON_GPIO);
        io_conf.mode = GPIO_MODE_INPUT;
        io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io_conf);
        rtc_gpio_pullup_en(BOOT_BUTTON_GPIO);
        esp_sleep_enable_ext1_wakeup(1ULL << BOOT_BUTTON_GPIO, ESP_EXT1_WAKEUP_ALL_LOW);
        esp_deep_sleep_start();   // 不会返回
    }

    // ================= Pico: 网络音乐播放 =================

    static std::string UrlEncode(const std::string& s) {
        static const char* hex = "0123456789ABCDEF";
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            unsigned char c = (unsigned char)s[i];
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
                out.push_back((char)c);
            } else {
                out.push_back('%');
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 0x0F]);
            }
        }
        return out;
    }

    static int HttpReadExact(esp_http_client_handle_t c, char* out, int len) {
        int got = 0;
        while (got < len) {
            int n = esp_http_client_read(c, out + got, len - got);
            if (n <= 0) break;
            got += n;
        }
        return got;
    }

    // ===== Pico: 本地意图拦截 —— 点歌不再依赖云端 LLM 愿不愿意调用工具 =====
    // 背景（2026-11-29 实测）：云端模型总要先调它自己的 search_music（云端曲库），
    // 搜不到就直接回「找不到这首歌」，压根不会把请求交给设备侧 self.music.play_song。
    // 改后台提示词无效 —— 那就在这里直接对 ASR 文本判意图，命中就本地起播。
    static bool IsNegated(const std::string& t) {
        static const char* negs[] = {"别放", "不要放", "不用放", "别播", "不要播",
                                     "别唱", "不要唱", "停止", "关掉", "安静"};
        for (size_t i = 0; i < sizeof(negs) / sizeof(negs[0]); ++i) {
            if (t.find(negs[i]) != std::string::npos) return true;
        }
        return false;
    }

    static void TrimSongName(std::string& s) {
        static const char* lead[] = {"一首", "一个", "一下", "首", "个", "的"};
        bool changed = true;
        while (changed) {
            changed = false;
            while (!s.empty() && (s[0] == ' ' || s[0] == '\t')) {
                s.erase(0, 1);
                changed = true;
            }
            for (size_t i = 0; i < sizeof(lead) / sizeof(lead[0]); ++i) {
                std::string p = lead[i];
                if (s.size() > p.size() && s.compare(0, p.size(), p) == 0) {
                    s.erase(0, p.size());
                    changed = true;
                    break;
                }
            }
        }
        static const char* tails[] = {"这首歌", "那首歌", "的歌", "好吗", "好不好", "行吗",
                                      "谢谢", "吧", "呀", "啊", "呢", "嘛",
                                      "。", "，", "！", "？", "、", "…", ".", ",", "!", "?", " "};
        changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < sizeof(tails) / sizeof(tails[0]); ++i) {
                std::string t = tails[i];
                if (s.size() > t.size() &&
                    s.compare(s.size() - t.size(), t.size(), t) == 0) {
                    s.erase(s.size() - t.size());
                    changed = true;
                    break;
                }
            }
        }
    }

    // 从「播放王菲的怀念」这类话里抠出歌名；抠不出来就返回 false（交给云端处理）
    static bool ExtractSongName(const std::string& text, std::string& out) {
        if (text.size() < 3) return false;
        if (IsNegated(text)) return false;
        // 动词按长度优先，取命中的最长动词
        static const char* verbs[] = {
            "我想听", "我要听", "给我放", "放一首", "来一首", "点一首", "唱一首", "想听一首",
            "放一下", "想听", "来首", "点首", "唱首", "播放", "放首", "点个", "放个", "放点", "放"
        };
        size_t best_len = 0;
        size_t best_pos = std::string::npos;
        std::string best_verb;
        for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); ++i) {
            std::string v = verbs[i];
            size_t p = text.find(v);
            if (p == std::string::npos) continue;
            if (v.size() > best_len) {
                best_len = v.size();
                best_pos = p;
                best_verb = v;
            }
        }
        if (best_pos == std::string::npos) return false;
        // 动词前面只允许礼貌/语气前缀，否则不算点歌。
        // 反例（2026-11-29 实测踩到）：「你已经播放成功了，现在忘掉它」——
        // "播放"是在描述、不是在命令，当时被误判成歌名"成功了，现在忘掉它"直接起播。
        std::string pre = text.substr(0, best_pos);
        TrimSongName(pre);
        static const char* ok_pre[] = {"", "好", "好的", "行", "帮我", "请", "请你", "麻烦",
                                       "麻烦你", "现在", "那个", "嗯", "呃", "你", "给我",
                                       "能不能", "可以", "你可以", "那就", "再", "再给我",
                                       "咱们", "我们", "我要", "我想", "你先", "赶紧", "快"};
        bool pre_ok = false;
        for (size_t i = 0; i < sizeof(ok_pre) / sizeof(ok_pre[0]); ++i) {
            if (pre == ok_pre[i]) {
                pre_ok = true;
                break;
            }
        }
        if (!pre_ok) return false;
        // 单独的「放」太容易误命中（放心/放松/放学/放下…），加一层排除
        if (best_verb == "放") {
            static const char* not_music[] = {"放心", "放松", "放学", "放下", "放开",
                                              "放弃", "放假", "放映", "放屁", "放假了"};
            for (size_t i = 0; i < sizeof(not_music) / sizeof(not_music[0]); ++i) {
                if (text.find(not_music[i]) != std::string::npos) return false;
            }
        }
        std::string name = text.substr(best_pos + best_len);
        // 去掉句中犹豫词（呃/嗯/额），它们常被 ASR 原样带进歌名
        static const char* fillers[] = {"呃", "嗯", "额"};
        for (size_t i = 0; i < sizeof(fillers) / sizeof(fillers[0]); ++i) {
            std::string f = fillers[i];
            size_t p = name.find(f);
            while (p != std::string::npos) {
                name.erase(p, f.size());
                p = name.find(f);
            }
        }
        // 说一半重新来过：只取第一个逗号之前的部分（「王菲的夜，王菲」-> 「王菲的夜」）
        size_t comma = name.find_first_of("，,");
        if (comma != std::string::npos && comma >= 6) {
            name = name.substr(0, comma);
        }
        TrimSongName(name);
        if (name.size() < 2) return false;
        // 一长串话不可能是歌名（正常歌名 < 20 汉字）
        if (name.size() > 60) return false;
        if (name == "歌" || name == "歌曲" || name == "音乐" || name == "歌儿" || name == "点歌") {
            return false;
        }
        out = name;
        return true;
    }

    // application.cc 收到语音识别文本(stt)时回调这里
    // 注意：这是在协议接收线程里，不能在这里做耗时动作（StartMusic 可能要等旧任务退出），
    // 所以只判意图，真正的停/播交给一个常驻小任务（队列驱动）。
    //
    // 2026-12-02 修复：原来是每次点歌 xTaskCreate 一个 4096B 栈的临时任务，
    // 实测在点歌那一刻堆已碎/紧张，xTaskCreate 直接 pdFAIL →
    // 日志 "music: local intent task create failed" → 请求落到云端 →
    // 云端回「找不到这首歌」（这就是"以前能放、现在找不到歌"的真因）。
    // 现在改成板子初始化时（堆最宽裕）建一个常驻 worker + 队列，之后只投递歌名。
    struct MusicRequest {
        char name[80];
    };

    QueueHandle_t music_q_ = nullptr;
    // 2026-12-02 修正：worker 的 4KB 栈原来从内部 SRAM 分配，直接把
    // afe 唤醒词检测任务（也是 4096B 内部栈）挤到创建失败 →
    // 日志 "Ringbuffer of AFE(FEED) is full" 刷屏、唤醒词彻底失效。
    // 现在栈放 PSRAM（任务只做队列等待，访问频率极低），TCB 用内部小对象。
    StaticTask_t* music_tcb_ = nullptr;
    StackType_t* music_stack_ = nullptr;
    // 播放任务：PSRAM 静态栈（只分配一次，反复复用）
    static const uint32_t kPlayStack = 20480;
    StaticTask_t* play_tcb_ = nullptr;
    StackType_t* play_stack_ = nullptr;

    static void MusicWorkerTask(void* arg) {
        auto* self = static_cast<QuandongS3DevBoard*>(arg);
        MusicRequest req;
        for (;;) {
            if (xQueueReceive(self->music_q_, &req, portMAX_DELAY) != pdTRUE) continue;
            auto& app = Application::GetInstance();
            // 立刻掐掉云端回复，否则它会同时念一句「找不到这首歌」，跟音乐叠在一起
            app.AbortSpeaking(kAbortReasonNone);
            vTaskDelay(pdMS_TO_TICKS(150));
            // 把状态推回 idle：否则设备停在 listening，麦克风还会往云端推流，
            // 正在放的音乐被当成用户说话（实测云端会回「找不到」，甚至误识别成新指令）
            app.SetDeviceState(kDeviceStateIdle);
            req.name[sizeof(req.name) - 1] = '\0';
            self->StartMusic(std::string(req.name));
        }
    }

    void InitMusicWorker() {
        if (music_q_ != nullptr) return;
        uint32_t free_int_before = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        music_q_ = xQueueCreate(3, sizeof(MusicRequest));
        if (music_q_ == nullptr) {
            ESP_LOGE(TAG, "music: queue create failed (int=%u)",
                     (unsigned)free_int_before);
            return;
        }
        const uint32_t kStack = 4096;
        music_stack_ = (StackType_t*)heap_caps_malloc(kStack, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        music_tcb_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (music_stack_ == nullptr || music_tcb_ == nullptr) {
            ESP_LOGE(TAG, "music: worker buffer alloc failed stack=%p tcb=%p int=%u",
                     music_stack_, music_tcb_, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            vQueueDelete(music_q_);
            music_q_ = nullptr;
            return;
        }
        if (xTaskCreateStatic(MusicWorkerTask, "music_wq", kStack, this, 4,
                              music_stack_, music_tcb_) == nullptr) {
            ESP_LOGE(TAG, "music: worker task create failed (int=%u)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            heap_caps_free(music_stack_);
            heap_caps_free(music_tcb_);
            music_stack_ = nullptr;
            music_tcb_ = nullptr;
            vQueueDelete(music_q_);
            music_q_ = nullptr;
            return;
        }
        ESP_LOGI(TAG, "music worker ready (psram stack) int_free=%u -> %u",
                 (unsigned)free_int_before,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }

    void OnUserText(const std::string& text) override {
        std::string song;
        if (!ExtractSongName(text, song)) return;
        ESP_LOGW(TAG, "music: local intent \"%s\" -> song \"%s\"", text.c_str(), song.c_str());
        if (song.size() > sizeof(MusicRequest::name) - 1) song.resize(sizeof(MusicRequest::name) - 1);
        MusicRequest req;
        memset(req.name, 0, sizeof(req.name));
        memcpy(req.name, song.c_str(), song.size());
        if (music_q_ == nullptr || xQueueSend(music_q_, &req, 0) != pdTRUE) {
            ESP_LOGE(TAG, "music: enqueue failed q=%p heap=%u",
                     music_q_, (unsigned)esp_get_free_heap_size());
        }
    }

    // 注册 MCP 工具：self.music.play_song
    void InitializeMusicTool() {
        McpServer::GetInstance().AddTool(
            "self.music.play_song",
            "播放一首歌。用户说想听某首歌时调用。song_name 为歌名，可带歌手名以提高准确度。",
            PropertyList({Property("song_name", kPropertyTypeString)}),
            [this](const PropertyList& p) -> ReturnValue {
                std::string name = p["song_name"].value<std::string>();
                if (name.empty()) {
                    return std::string("歌名为空，无法播放");
                }
                ESP_LOGW(TAG, "music: cloud tool call -> song \"%s\"", name.c_str());
                StartMusic(name);
                return std::string("正在准备《" + name + "》，请稍候几秒");
            });
        ESP_LOGI(TAG, "music tool registered: self.music.play_song -> %s:%d",
                 MUSIC_SERVER_HOST, MUSIC_SERVER_PORT);
    }

    // Pico: 语音投喂（备用触发路径；主路径是 BLE）
    void InitializeFishtankTool() {
        McpServer::GetInstance().AddTool(
            "self.fishtank.feed",
            "给鱼缸里的鱼投喂鱼食。用户说「喂鱼」「投食」「撒点鱼食」「鱼饿了」时调用。",
            PropertyList(),
            [this](const PropertyList& p) -> ReturnValue {
                (void)p;
                FishtankFeed();
                char buf[96];
                snprintf(buf, sizeof(buf), "已经撒下鱼食，这是第 %d 次投喂", FishtankFeedCount() + 1);
                return std::string(buf);
            });
        ESP_LOGI(TAG, "fishtank tool registered: self.fishtank.feed (count=%d)", FishtankFeedCount());
    }

    void StartMusic(const std::string& name) {
        // 停掉正在播的（DoMusicPlay 循环每 10ms 会检查 music_stop_）
        if (music_task_ != nullptr) {
            music_stop_ = true;
            for (int i = 0; i < 100 && music_task_ != nullptr; ++i) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }
        music_stop_ = false;
        music_name_ = name;
        // 2026-12-02：播放任务也改成 PSRAM 静态栈（20KB，只分配一次复用）。
        // 原来 12288 内部栈在内部 SRAM 只剩 15KB 时经常分不出来，
        // 而且内部栈本来就该留给 afe 唤醒词与 WiFi。
        bool ok = false;
        if (play_stack_ == nullptr) {
            play_stack_ = (StackType_t*)heap_caps_malloc(kPlayStack, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            play_tcb_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (play_stack_ != nullptr && play_tcb_ != nullptr) {
            music_task_ = xTaskCreateStatic(MusicTask, "music_play", kPlayStack, this, 4,
                                            play_stack_, play_tcb_);
            ok = (music_task_ != nullptr);
            if (!ok) {
                ESP_LOGW(TAG, "music: static task create failed, int=%u",
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            }
        } else {
            ESP_LOGW(TAG, "music: psram stack alloc failed (psram=%u int=%u)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
        // 兜底：PSRAM 不可用时退回内部栈，逐级降档
        if (!ok) {
            static const uint32_t kStacks[] = {12288, 10240, 9216};
            for (size_t i = 0; i < sizeof(kStacks) / sizeof(kStacks[0]); ++i) {
                if (xTaskCreate(MusicTask, "music_play", kStacks[i], this, 4, &music_task_) == pdPASS) {
                    ok = true;
                    break;
                }
                ESP_LOGW(TAG, "music: task create %u failed, heap=%u", (unsigned)kStacks[i],
                         (unsigned)esp_get_free_heap_size());
                music_task_ = nullptr;
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
        if (!ok) {
            ESP_LOGE(TAG, "music task create failed (heap=%u)", (unsigned)esp_get_free_heap_size());
            music_name_.clear();
        }
    }

    static void MusicTask(void* arg) {
        auto* self = static_cast<QuandongS3DevBoard*>(arg);
        self->DoMusicPlay();
        self->music_task_ = nullptr;
        vTaskDelete(NULL);
    }

    void DoMusicPlay() {
        auto& app = Application::GetInstance();
        auto& as = app.GetAudioService();
        auto* disp = Board::GetInstance().GetDisplay();

        char url[640];
        snprintf(url, sizeof(url), "http://%s:%d/stream_wav?song=%s",
                 MUSIC_SERVER_HOST, MUSIC_SERVER_PORT, UrlEncode(music_name_).c_str());
        ESP_LOGI(TAG, "music: GET %s", url);
        if (disp) disp->SetStatus("准备中…");
        // 注意：music_stop_ 由 StartMusic() 在创建任务前置 false，
        // 这里不要再写 false，否则用户刚按下红键就被覆盖掉了。

        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.timeout_ms = 60000;      // 在线取歌首次可达 ~25s，留足余量
        cfg.buffer_size = 4096;
        cfg.buffer_size_tx = 1024;
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client == nullptr) {
            ESP_LOGE(TAG, "music: http init failed");
            if (disp) disp->SetStatus("网络初始化失败");
            return;
        }

        bool played = false;
        esp_err_t err = esp_http_client_open(client, 0);
        if (err == ESP_OK) {
            esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            ESP_LOGI(TAG, "music: http status=%d", status);
            if (status == 200) {
                // 解析 WAV 头，定位 data chunk
                char hdr[12];
                if (HttpReadExact(client, hdr, 12) == 12 &&
                    memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVE", 4) == 0) {
                    bool data_found = false;
                    for (int guard = 0; guard < 32 && !music_stop_; ++guard) {
                        char ch[8];
                        if (HttpReadExact(client, ch, 8) != 8) break;
                        uint32_t sz = (uint8_t)ch[4] | ((uint8_t)ch[5] << 8) |
                                      ((uint8_t)ch[6] << 16) | ((uint32_t)(uint8_t)ch[7] << 24);
                        if (memcmp(ch, "data", 4) == 0) {
                            ESP_LOGI(TAG, "music: data chunk %u bytes", (unsigned)sz);
                            data_found = true;
                            break;
                        }
                        int skip = (int)sz;
                        while (skip > 0 && !music_stop_) {
                            char tmp[256];
                            int want = skip > 256 ? 256 : skip;
                            int k = HttpReadExact(client, tmp, want);
                            if (k <= 0) break;
                            skip -= k;
                        }
                        if (sz & 1) { char pad; HttpReadExact(client, &pad, 1); }
                    }

                    if (data_found) {
                        // 等小智把「正在准备…」这句 TTS 说完再开始，避免两个声音叠在一起
                        for (int i = 0; i < 600 && !music_stop_; ++i) {
                            if (as.IsIdle()) break;
                            vTaskDelay(pdMS_TO_TICKS(50));
                        }
                        if (music_stop_) {
                            ESP_LOGI(TAG, "music: stopped before playback");
                        }
                        // 播放期间关掉唤醒词/语音处理，避免自己唱的歌被麦克风拾到
                        as.EnableVoiceProcessing(false);
                        as.EnableWakeWordDetection(false);
                        if (disp) disp->SetStatus("播放中…");
                        if (disp) {
                            std::string tip = "♪ " + music_name_;
                            disp->SetChatMessage("assistant", tip.c_str());
                        }

                        static uint8_t buf[MUSIC_CHUNK_SAMPLES * 2 + 1];
                        int carry = 0;   // 0/1：上一轮剩下的半个采样（字节）
                        while (!music_stop_) {
                            // 队列里最多留 4 块（≈240ms），再拉会把延迟拖长
                            while (!music_stop_ && as.GetPlaybackQueueDepth() > 3) {
                                vTaskDelay(pdMS_TO_TICKS(10));
                            }
                            if (music_stop_) break;
                            int n = esp_http_client_read(client, (char*)buf + carry,
                                                         (int)sizeof(buf) - 1 - carry);
                            if (n <= 0) {
                                ESP_LOGI(TAG, "music: stream end n=%d", n);
                                break;
                            }
                            n += carry;
                            carry = 0;
                            if (n & 1) {
                                // 奇数字节：留一个到下一轮，否则后面所有采样错位 = 白噪声
                                buf[0] = buf[n - 1];
                                carry = 1;
                                n -= 1;
                            }
                            std::vector<int16_t> pcm(n / 2);
                            if (!pcm.empty()) {
                                memcpy(pcm.data(), buf, pcm.size() * 2);
                                as.PushPcmToPlayback(std::move(pcm));
                            }
                        }
                        played = true;
                    } else {
                        ESP_LOGW(TAG, "music: no data chunk in WAV");
                    }
                } else {
                    ESP_LOGW(TAG, "music: not a RIFF/WAVE stream");
                }
            } else {
                ESP_LOGW(TAG, "music: server returned %d", status);
            }
            esp_http_client_close(client);
        } else {
            ESP_LOGE(TAG, "music: http open failed %s", esp_err_to_name(err));
        }
        esp_http_client_cleanup(client);

        // 收尾：等队列播完（最多 2 秒）再清，避免掐掉最后几百毫秒
        for (int i = 0; i < 200 && !music_stop_ && as.GetPlaybackQueueDepth() > 0; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        as.ClearPlaybackQueue();
        as.EnableVoiceProcessing(true);
        as.EnableWakeWordDetection(true);
        if (disp) disp->SetStatus(played ? "" : "播放失败");
        ESP_LOGI(TAG, "music: done, played=%d, stopped=%d", (int)played, (int)music_stop_);
    }

    void InitializeIli9341Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;


        
/********音频驱动低电平使能，需要加入以下使能引脚使用********/
    #define OUTPUT_LOW_PIN GPIO_NUM_1  // 音频使能引脚
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << OUTPUT_LOW_PIN);
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io_conf);
    gpio_set_level(OUTPUT_LOW_PIN, 0);  // 输出低电平



        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");
        const ili9341_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(ili9341_lcd_init_cmd_t),
        };

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.flags.reset_active_high = 1;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void *)&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));
        
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new SpiLcdDisplay(panel_io, panel,
                                    DISPLAY_HEIGHT,DISPLAY_WIDTH, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    // ===== Pico 新增：触摸面板初始化（FT6336G，走 FT5x06 驱动）=====
    void InitializeTouch() {
        esp_lcd_panel_io_handle_t tp_io = nullptr;
        esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
        tp_io_cfg.scl_speed_hz = 400 * 1000;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_cfg, &tp_io));

        esp_lcd_touch_config_t tp_cfg = {};
        // 屏是横屏（逻辑 320x240）。这里让驱动原样输出物理坐标（flags 全关），
        // 坐标映射完全由下面自己的 TouchInputReadCallback 做，避免驱动 swap/mirror 行为不可预测。
        tp_cfg.x_max = DISPLAY_WIDTH;    // 240 物理短边
        tp_cfg.y_max = DISPLAY_HEIGHT;   // 320 物理长边
        tp_cfg.rst_gpio_num = TP_RST_GPIO;
        tp_cfg.int_gpio_num = GPIO_NUM_NC;  // 不用 INT，LVGL 定时轮询读取，避免中断极性踩坑
        tp_cfg.levels.reset = 0;
        tp_cfg.levels.interrupt = 0;
        tp_cfg.flags.swap_xy = 0;
        tp_cfg.flags.mirror_x = 0;
        tp_cfg.flags.mirror_y = 0;
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io, &tp_cfg, &tp_));

        // Pico: 不用 lvgl_port_add_touch，自己注册 indev 以便完全控制坐标映射
        DisplayLockGuard lock(static_cast<Display*>(display_));
        touch_indev_ = lv_indev_create();
        lv_indev_set_type(touch_indev_, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(touch_indev_, &QuandongS3DevBoard::TouchInputReadCallback);
        lv_indev_set_user_data(touch_indev_, this);
        ESP_LOGI(TAG, "Touch panel (FT6336G) initialized, custom indev registered");
    }

    // Pico: 自己读触摸做映射。物理面板 240x320 竖装，显示旋转成 320x240 横屏。
    // 映射实测定死：屏幕x = 319 - 原始y，屏幕y = 原始x
    static void TouchInputReadCallback(lv_indev_t* indev, lv_indev_data_t* data) {
        auto* self = static_cast<QuandongS3DevBoard*>(lv_indev_get_user_data(indev));
        if (self == nullptr || self->tp_ == nullptr) {
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
        uint16_t rx = 0, ry = 0, strength = 0;
        uint8_t cnt = 0;
        esp_lcd_touch_read_data(self->tp_);
        // 注意：本函数返回 bool（是否读到点），不是 esp_err_t！
        bool touched = esp_lcd_touch_get_coordinates(self->tp_, &rx, &ry, &strength, &cnt, 1);
        bool down = (touched && cnt > 0);
        self->tp_prev_pressed_ = down;

        if (down) {
            self->dbg_raw_x_ = rx;
            self->dbg_raw_y_ = ry;
            // 本板实测几何（唯一解）：屏幕 x 由原始 y 反相得来，屏幕 y 直通原始 x
            int sx = (int)((float)(SCR_W - 1) - (float)ry + 0.5f);
            int sy = (int)((float)rx + 0.5f);
            if (sx < 0) sx = 0;
            if (sx > SCR_W - 1) sx = SCR_W - 1;
            if (sy < 0) sy = 0;
            if (sy > SCR_H - 1) sy = SCR_H - 1;
            data->point.x = (int32_t)sx;
            data->point.y = (int32_t)sy;
            data->state = LV_INDEV_STATE_PRESSED;
        } else {
            data->state = LV_INDEV_STATE_RELEASED;
        }
    }

    // ===== Pico 新增：屏幕上的圆形按钮 =====
    // 图标改成「用 LVGL 图形画出来的白色圆角方块」＝ 通用停止符号 ⏹。
    // 原因：原来用 FontAwesome 码位 U+F053，但 font_awesome_30_4 里没有这个字形
    //      （只有 U+F04D 是真的 stop，而且是 fa-light 细线描边），屏上就只剩一个空红圆。
    //      画图形不依赖任何字体，保证一定看得见。
    lv_obj_t* CreateTouchButton(lv_obj_t* parent, lv_color_t color) {
        lv_obj_t* btn = lv_button_create(parent);
        lv_obj_set_size(btn, 60, 60);
        lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(btn, color, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_70, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);

        // 白色圆角方块：22x22，居中
        lv_obj_t* icon = lv_obj_create(btn);
        lv_obj_clear_flag(icon, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(icon, LV_OBJ_FLAG_CLICKABLE);   // 别抢按钮的点击事件
        lv_obj_set_size(icon, 22, 22);
        lv_obj_set_style_radius(icon, 5, 0);
        lv_obj_set_style_bg_color(icon, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(icon, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(icon, 0, 0);
        lv_obj_set_style_shadow_width(icon, 0, 0);
        lv_obj_set_style_pad_all(icon, 0, 0);
        lv_obj_center(icon);

        icon_square_ = icon;
        return btn;
    }

    // 唯一的屏幕按钮：说话中 -> 立刻打断；聆听中 -> 停止聆听。
    // 两种情况最终都会回到 kDeviceStateIdle（待命）。
    static void OnTouchStop(lv_event_t* e) {
        auto* self = static_cast<QuandongS3DevBoard*>(lv_event_get_user_data(e));
        // Pico: 正在放音乐时，红键优先当"停止播放"
        if (self != nullptr && self->music_task_ != nullptr) {
            ESP_LOGW(TAG, "music: stop by touch button");
            self->music_stop_ = true;   // DoMusicPlay 循环每 10ms 检查，会自行退出并收尾
            return;
        }
        auto& app = Application::GetInstance();
        auto state = app.GetDeviceState();
        if (state == kDeviceStateSpeaking) {
            app.AbortSpeaking(kAbortReasonNone);
            // 打断后服务端可能把状态切回 listening（自动/实时模式），
            // 所以置个标志，由 300ms 定时器继续把状态推到 idle。
            if (self != nullptr) {
                self->want_idle_ = true;
            }
        } else if (state == kDeviceStateListening) {
            app.StopListening();
        }
        // idle / connecting / activating 等情况无需动作
    }

    // ===== Pico：主界面回调 =====
    static void OnHomePick(int app) {
        QuandongS3DevBoard* self = static_cast<QuandongS3DevBoard*>(&Board::GetInstance());
        if (self == nullptr) return;
        self->app_mode_ = (app == 0) ? kAppFishtank : kAppChat;
        ESP_LOGI(TAG, "home pick -> app=%d", app);
    }

    static void OnHomeBack(lv_event_t* e) {
        QuandongS3DevBoard* self = static_cast<QuandongS3DevBoard*>(lv_event_get_user_data(e));
        if (self == nullptr) return;
        self->app_mode_ = kAppHome;
        ESP_LOGI(TAG, "back to home");
    }

    void CreateTouchUi() {
        DisplayLockGuard lock(static_cast<Display*>(display_));
        lv_obj_t* layer = lv_layer_top();
        lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
        // 调试用的坐标标签/光标圆点已去掉（定标完成后不再需要）
        if (touch_indev_ == nullptr) {
            ESP_LOGW(TAG, "NO LVGL indev found - touch never registered!");
        }

        // 屏幕右边缘只放一个按钮：打断 / 待命
        btn_stop_ = CreateTouchButton(layer, lv_color_hex(0xC62828));
        lv_obj_align(btn_stop_, LV_ALIGN_RIGHT_MID, -24, 0);   // 距右边 24px（边缘 20px 触摸不到）
        lv_obj_add_event_cb(btn_stop_, &QuandongS3DevBoard::OnTouchStop, LV_EVENT_CLICKED, this);

        // 右下角「返回」：从鱼缸 / 小智界面回到主界面（仅在 idle 且不在主界面时显示）
        // 只画像素箭头，不要胶囊边框/底色；对象仅作为透明点击热区
        btn_home_ = lv_obj_create(layer);
        lv_obj_remove_style_all(btn_home_);
        lv_obj_set_size(btn_home_, 48, 30);
        lv_obj_set_style_bg_opa(btn_home_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(btn_home_, 0, 0);
        lv_obj_align(btn_home_, LV_ALIGN_BOTTOM_RIGHT, -26, -26);  // 右下角，内缩避四边 ~20px 触摸死区
        lv_obj_clear_flag(btn_home_, LV_OBJ_FLAG_SCROLLABLE);
        {
            // 像素风左箭头：7 行 x 9 列，每格 3px = 27x21，居中对齐在按钮里
            static const char* kArrow[7] = {
                "...#.....",
                "..##.....",
                ".###.....",
                "#########",
                ".###.....",
                "..##.....",
                "...#.....",
            };
            const int CELL = 3;
            for (int r = 0; r < 7; ++r) {
                for (int c = 0; c < 9; ++c) {
                    if (kArrow[r][c] != '#') continue;
                    lv_obj_t* px = lv_obj_create(btn_home_);
                    lv_obj_remove_style_all(px);
                    lv_obj_set_size(px, CELL, CELL);
                    lv_obj_set_style_radius(px, 0, 0);
                    lv_obj_set_style_bg_color(px, lv_color_hex(0x9EF0DA), 0);
                    lv_obj_set_style_bg_opa(px, LV_OPA_COVER, 0);
                    lv_obj_set_style_border_width(px, 0, 0);
                    lv_obj_set_style_pad_all(px, 0, 0);
                    lv_obj_clear_flag(px, LV_OBJ_FLAG_SCROLLABLE);
                    lv_obj_clear_flag(px, LV_OBJ_FLAG_CLICKABLE);   // 别抢父按钮的点击
                    // 网格中心对齐：x=(3c-12), y=(3r-9)
                    lv_obj_align(px, LV_ALIGN_CENTER, c * CELL - 12, r * CELL - 9);
                }
            }
        }
        lv_obj_add_flag(btn_home_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(btn_home_, &QuandongS3DevBoard::OnHomeBack, LV_EVENT_CLICKED, this);

        ESP_LOGI(TAG, "touch ok, builtin mapping (x<-319-rawY, y<-rawX), stop+home buttons (v35-mic36-thr10)");

        // 待机画面：复古线框鱼缸（只在鱼缸模式下显示）
        FishtankInit();
        // 主界面：延迟到 RefreshTouchUi 里第一次「WiFi 已就绪」时创建
        //（曾在启动早期创建，esp_wifi_sta_get_ap_info 把主任务挂死，30 秒无任何日志）
    }

    static void TouchUiTimerCb(void* arg) {
        static_cast<QuandongS3DevBoard*>(arg)->RefreshTouchUi();
    }

    void RefreshTouchUi() {
        auto state = Application::GetInstance().GetDeviceState();
        bool listening = (state == kDeviceStateListening);
        bool speaking = (state == kDeviceStateSpeaking);

        DisplayLockGuard lock(static_cast<Display*>(display_));

        // ===== Pico：WiFi 就绪判定 + 主界面延迟创建 =====
        // 只有状态越过 Starting/WifiConfiguring 才说明 WiFi 栈初始化完毕，
        // 此时调用 esp_wifi_sta_get_ap_info 才安全（早期调用会挂死主任务）
        {
            bool wifi_ready = (state != kDeviceStateUnknown) &&
                              (state != kDeviceStateStarting) &&
                              (state != kDeviceStateWifiConfiguring);
            HomeSetWifiReady(wifi_ready);
            if (wifi_ready && !HomeInited()) {
                HomeInit(&QuandongS3DevBoard::OnHomePick);
            }
            // Pico: BLE 扫描要等 WiFi 栈就绪后再启（两者共用射频，coex 需 WiFi 先初始化）
            // 用独立任务启动，避免 nimble_port_init 卡住 LVGL 定时器
            if (wifi_ready && !ble_started_) {
                ble_started_ = true;
                if (xTaskCreate(&QuandongS3DevBoard::BleStartTask, "ble_init", 8192,
                                nullptr, 3, nullptr) != pdPASS) {
                    ESP_LOGE(TAG, "ble task create FAILED, free_internal=%u",
                             (unsigned)esp_get_free_heap_size());
                }
            }
        }

        // ===== Pico：BLE 投喂 -> 切鱼缸 + 音效 + 到时回落 =====
        {
            unsigned fseq = FishtankFeedSeq();
            if (fseq != last_feed_seq_) {
                last_feed_seq_ = fseq;
                if (app_mode_ != kAppFishtank) mode_before_feed_ = app_mode_;
                app_mode_ = kAppFishtank;
                feed_show_until_us_ = esp_timer_get_time() + 8000000LL;   // 看 8 秒抢食
                // 音效单独起任务播：PlaySound 是同步解码，绝不能卡在 UI 定时器里
                xTaskCreate(&QuandongS3DevBoard::FeedSoundTask, "feed_snd", 4096, nullptr, 5, nullptr);
                ESP_LOGI(TAG, "feed #%u -> fishtank (count=%d, ble_ready=%d, hits=%d)",
                         fseq, FishtankFeedCount(), (int)BleFeedReady(), BleFeedHits());
            }
            if (feed_show_until_us_ != 0 && esp_timer_get_time() > feed_show_until_us_) {
                feed_show_until_us_ = 0;
                // Pico：投喂结束后**不回主界面**，留在鱼缸（要回主界面点右下角返回箭头）
                ESP_LOGI(TAG, "feed show timeout -> stay in fishtank (app %d)", app_mode_);
            }
        }

        // 按过按钮后持续收尾：speaking 让步给 abort，listening 直接停，直到 idle
        if (want_idle_) {
            if (state == kDeviceStateListening) {
                Application::GetInstance().StopListening();
            } else if (state == kDeviceStateIdle) {
                want_idle_ = false;
            } else if (state != kDeviceStateSpeaking) {
                want_idle_ = false;   // connecting / activating 等不强求
            }
        }

        // 屏幕软关时，一旦有对话（说话/聆听）就自动亮屏
        if (screen_off_ && state != kDeviceStateIdle) {
            screen_off_ = false;
            GetBacklight()->SetBrightness(100);
        }

        // ===== Pico：主界面 / 鱼缸 / 小智 三态切换 =====
        // 规则：
        //   idle + 亮屏 + Home     -> 显示主界面
        //   idle + 亮屏 + 鱼缸     -> 显示鱼缸
        //   idle + 亮屏 + 小智     -> 都不显示，露原生聊天 UI
        //   非 idle（说话/聆听/连接）-> 一律露原生聊天 UI（临时打断鱼缸，说完自动回来）
        //   正在放音乐（music_task_ 存在）-> 强制显示鱼缸，不管当前是哪个 app
        bool playing_music = (music_task_ != nullptr);
        bool idle_screen = (state == kDeviceStateIdle) && !screen_off_;
        // 从主界面被唤醒过一次 -> 自动进小智界面（否则说完话又弹回主界面，很怪）
        // ⚠️ 只有「先在 idle 待机过」才算被唤醒；启动过程的 starting/activating 一律不算，
        //    否则开机第一次定时器就把它切成小智，主界面永远看不到（v9 修的 bug）
        if (state == kDeviceStateIdle) seen_idle_ = true;
        if (!playing_music && state != kDeviceStateIdle && app_mode_ == kAppHome && seen_idle_) {
            app_mode_ = kAppChat;
        }
        int mode = app_mode_;
        if (playing_music) {
            HomeSetVisible(false);
            FishtankSetActive(!screen_off_);
        } else {
            HomeSetVisible(idle_screen && mode == kAppHome);
            FishtankSetActive(idle_screen && mode == kAppFishtank);
        }

        if (btn_home_ != nullptr) {
            bool show_back = idle_screen && !playing_music && mode != kAppHome;
            int hv = show_back ? 1 : 0;
            if (hv != home_btn_vis_) {
                home_btn_vis_ = hv;
                home_btn_fg_ = false;
                if (show_back) {
                    lv_obj_clear_flag(btn_home_, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(btn_home_, LV_OBJ_FLAG_HIDDEN);
                }
            }
            if (show_back && !home_btn_fg_) {
                lv_obj_move_foreground(btn_home_);
                home_btn_fg_ = true;
            }
        }

        // ===== 红键（打断/停止）=====
        // 主界面 / 鱼缸 待机时红键没有任何功能 -> 直接隐藏，画面保持干净
        // （主界面隐藏还顺带解决右侧白线闪：免得它每 300ms 被重绘）
        // 放音乐 或 非 idle（说话/聆听）时仍然要显示，否则没法停歌 / 打断
        if (btn_stop_ != nullptr) {
            bool show_stop = playing_music ||
                             !(idle_screen && (mode == kAppHome || mode == kAppFishtank));
            int vis = show_stop ? 1 : 0;
            if (vis != stop_ui_vis_) {
                stop_ui_vis_ = vis;
                stop_ui_fg_ = false;          // 可见性变了，重新算一次层级
                if (show_stop) {
                    lv_obj_clear_flag(btn_stop_, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(btn_stop_, LV_OBJ_FLAG_HIDDEN);
                }
                ESP_LOGI(TAG, "stop btn %s", show_stop ? "show" : "hide");
            }

            // 高亮只在状态真正变化时才改，避免每 300ms 无条件重绘按钮
            if (show_stop) {
                int act = (speaking || listening) ? 1 : 0;
                if (act != stop_ui_active_) {
                    stop_ui_active_ = act;
                    lv_obj_set_style_border_width(btn_stop_, act ? 4 : 0, 0);
                    lv_obj_set_style_border_color(btn_stop_, lv_color_white(), 0);
                    lv_obj_set_style_bg_opa(btn_stop_, act ? LV_OPA_COVER : LV_OPA_70, 0);
                    if (icon_square_ != nullptr) {
                        lv_obj_set_style_bg_opa(icon_square_, act ? LV_OPA_COVER : LV_OPA_80, 0);
                    }
                }
            }

            // 鱼缸层是全屏的，会把红键压在下面 -> 鱼缸/放歌时把红键提到最前，保证能停歌
            // 只在「需要且还没提过」时调一次，避免反复 move_foreground 造成重绘
            bool need_fg = show_stop && (playing_music || (idle_screen && mode == kAppFishtank));
            if (need_fg && !stop_ui_fg_) {
                lv_obj_move_foreground(btn_stop_);
                stop_ui_fg_ = true;
            } else if (!need_fg) {
                stop_ui_fg_ = false;
            }
        }

        // v16: removed native-screen hide block (LoadProhibited panic on restore)
    }

    void StartTouchUiTimer() {
        esp_timer_create_args_t args = {};
        args.callback = &QuandongS3DevBoard::TouchUiTimerCb;
        args.arg = this;
        args.name = "touch_ui";
        ESP_ERROR_CHECK(esp_timer_create(&args, &ui_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(ui_timer_, 300 * 1000));
    }

public:

    // ===== Pico v34: 电池电量（LCDWiki 官方 I/O 表 BATTERY -> IO9，板上 200K/200K 分压）=====
    // 原来不覆写 GetBatteryLevel，走 Board 基类默认实现恒返回 false，UI 只能显示 100%
    adc_oneshot_unit_handle_t bat_adc_ = nullptr;
    adc_cali_handle_t bat_cali_ = nullptr;
    bool bat_adc_ok_ = false;
    int bat_last_mv_ = 0;

    void InitBatteryAdc() {
        if (bat_adc_ok_ || bat_adc_ != nullptr) return;
        adc_oneshot_unit_init_cfg_t ucfg = {};
        ucfg.unit_id = ADC_UNIT_1;
        ucfg.ulp_mode = ADC_ULP_MODE_DISABLE;
        if (adc_oneshot_new_unit(&ucfg, &bat_adc_) != ESP_OK) {
            ESP_LOGW(TAG, "bat adc: unit init failed");
            bat_adc_ = nullptr;
            return;
        }
        adc_oneshot_chan_cfg_t ccfg = {};
        ccfg.atten = ADC_ATTEN_DB_12;
        ccfg.bitwidth = ADC_BITWIDTH_DEFAULT;
        if (adc_oneshot_config_channel(bat_adc_, ADC_CHANNEL_8, &ccfg) != ESP_OK) {
            ESP_LOGW(TAG, "bat adc: channel config failed");
            return;
        }
        adc_cali_curve_fitting_config_t cali_cfg = {};
        cali_cfg.unit_id = ADC_UNIT_1;
        cali_cfg.chan = ADC_CHANNEL_8;
        cali_cfg.atten = ADC_ATTEN_DB_12;
        cali_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
        if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &bat_cali_) != ESP_OK) {
            bat_cali_ = nullptr;   // 没有校准就退回线性换算
        }
        bat_adc_ok_ = true;
        ESP_LOGI(TAG, "bat adc ready (GPIO9/ADC1_CH8, cali=%d)", bat_cali_ != nullptr);
    }

    // 读电池电压(mV)，失败返回 -1。16 次平均，抑制 ADC 抖动
    int ReadBatteryMilliVolts() {
        if (!bat_adc_ok_) return -1;
        int sum = 0, n = 0;
        for (int i = 0; i < 16; ++i) {
            int raw = 0;
            if (adc_oneshot_read(bat_adc_, ADC_CHANNEL_8, &raw) != ESP_OK) continue;
            int mv = 0;
            if (bat_cali_ != nullptr) {
                if (adc_cali_raw_to_voltage(bat_cali_, raw, &mv) != ESP_OK) continue;
            } else {
                mv = raw * 3100 / 4095;
            }
            sum += mv;
            ++n;
        }
        if (n == 0) return -1;
        return (sum / n) * 2;   // 200K / 200K 分压：电池电压 = ADC 电压 x2
    }

    // 锂电放电曲线（静置电压 -> 容量），分段线性
    static int VoltageToPercent(int mv) {
        static const int tab[][2] = {
            {4150, 100}, {4100, 95}, {4000, 88}, {3900, 78}, {3800, 65},
            {3700, 50}, {3650, 40}, {3600, 30}, {3550, 20}, {3500, 12},
            {3400, 5}, {3300, 0}
        };
        const int rows = (int)(sizeof(tab) / sizeof(tab[0]));
        if (mv >= tab[0][0]) return 100;
        for (int i = 0; i < rows - 1; ++i) {
            if (mv >= tab[i + 1][0]) {
                int hi_mv = tab[i][0], hi_p = tab[i][1];
                int lo_mv = tab[i + 1][0], lo_p = tab[i + 1][1];
                return lo_p + (hi_p - lo_p) * (mv - lo_mv) / (hi_mv - lo_mv);
            }
        }
        return 0;
    }

    // 覆写基类：返回 true 时 level/charging/discharging 才算有效
    virtual bool GetBatteryLevel(int &level, bool &charging, bool &discharging) override {
        InitBatteryAdc();
        if (!bat_adc_ok_) return false;
        int mv = ReadBatteryMilliVolts();
        if (mv <= 0) return false;
        bat_last_mv_ = mv;
        int p = VoltageToPercent(mv);
        if (p < 0) p = 0;
        if (p > 100) p = 100;
        level = p;
        // TP4054 的 CHRG 脚没有接到 MCU（官方 I/O 表无充电状态脚），只能按电压粗判
        charging = (mv >= 4160);
        discharging = !charging;
        return true;
    }

    int BatLastMilliVolts() { return bat_last_mv_; }
QuandongS3DevBoard() : boot_button_(BOOT_BUTTON_GPIO, false, 3000) {
        ESP_LOGI(TAG, "boot: sleep wakeup cause=%d", (int)esp_sleep_get_wakeup_cause());
        ESP_LOGI(TAG, "boot: heap int=%u psram=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        InitializeI2c();
        InitializeSpi();
        InitializeIli9341Display();
        InitializeTouch();       // Pico: 触摸
        CreateTouchUi();         // Pico: 屏幕按钮
        StartTouchUiTimer();     // Pico: 按钮状态高亮
        InitializeButtons();
        InitializeMusicTool();   // Pico: 注册 self.music.play_song
        InitMusicWorker();       // Pico: 常驻点歌队列任务（堆宽裕时创建，避免运行期建栈失败）
        InitializeFishtankTool();// Pico: 注册 self.fishtank.feed（语音投喂备用路径）
        GetBacklight()->SetBrightness(100);
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_, 
            I2C_NUM_0, 
            AUDIO_INPUT_SAMPLE_RATE, 
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, 
            AUDIO_I2S_GPIO_BCLK, 
            AUDIO_I2S_GPIO_WS, 
            AUDIO_I2S_GPIO_DOUT, 
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, 
            AUDIO_CODEC_ES8311_ADDR,
            true,
            true);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    // Pico: 板载 WS2812（IO42）作为状态指示灯
    // SingleLed 会按 Application 的设备状态自动换色/闪烁：
    //   启动·配网=蓝闪  连接=蓝常亮  聆听=红(说话时更亮)  说话=绿  升级=绿闪
    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }
};

DECLARE_BOARD(QuandongS3DevBoard);
