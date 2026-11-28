// Pico 修改版：在原 LCDWiki quandong-s3-dev 板子上加入 FT6336G 电容触摸
// 并在 LVGL 顶层图层上放两个按钮：「说」（开始说话/唤醒）和「停」（打断）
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

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <wifi_station.h>

#define TAG "QuandongS3DevBoard"

// 图标（FontAwesome 4 码位）：U+F130 麦克风 / U+F04D 停止
#define TOUCH_ICON_TALK "\xEF\x84\xB0"
#define TOUCH_ICON_STOP "\xEF\x81\x93"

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
    lv_obj_t* btn_talk_ = nullptr;
    lv_obj_t* btn_stop_ = nullptr;
    esp_timer_handle_t ui_timer_ = nullptr;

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
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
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
        // 屏是横屏（逻辑 320x240），触摸原始坐标系需要 swap
        tp_cfg.x_max = DISPLAY_HEIGHT;   // 320
        tp_cfg.y_max = DISPLAY_WIDTH;    // 240
        tp_cfg.rst_gpio_num = TP_RST_GPIO;
        tp_cfg.int_gpio_num = GPIO_NUM_NC;  // 不用 INT，LVGL 定时轮询读取，避免中断极性踩坑
        tp_cfg.levels.reset = 0;
        tp_cfg.levels.interrupt = 0;
        tp_cfg.flags.swap_xy = 1;
        tp_cfg.flags.mirror_x = 0;
        tp_cfg.flags.mirror_y = 0;
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io, &tp_cfg, &tp_));

        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp_,
        };
        lvgl_port_add_touch(&touch_cfg);
        ESP_LOGI(TAG, "Touch panel (FT6336G) initialized");
    }

    // ===== Pico 新增：屏幕上的两个触摸按钮 =====
    lv_obj_t* CreateTouchButton(lv_obj_t* parent, const char* icon, lv_color_t color) {
        lv_obj_t* btn = lv_button_create(parent);
        lv_obj_set_size(btn, 60, 60);
        lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(btn, color, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_70, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);

        lv_obj_t* label = lv_label_create(btn);
        lv_label_set_text(label, icon);
        lv_obj_set_style_text_font(label, display_->GetLargeIconFont(), 0);
        lv_obj_set_style_text_color(label, lv_color_white(), 0);
        lv_obj_center(label);
        return btn;
    }

    static void OnTouchTalk(lv_event_t* e) {
        // idle -> 开通道并进入监听；speaking -> 打断并开始监听
        Application::GetInstance().StartListening();
    }

    static void OnTouchStop(lv_event_t* e) {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateSpeaking) {
            app.AbortSpeaking(kAbortReasonNone);
        } else {
            app.StopListening();
        }
    }

    void CreateTouchUi() {
        DisplayLockGuard lock(static_cast<Display*>(display_));
        lv_obj_t* layer = lv_layer_top();
        lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);

        // 屏幕右边缘竖直排列：上=说，下=停
        btn_talk_ = CreateTouchButton(layer, TOUCH_ICON_TALK, lv_color_hex(0x00A03C));
        lv_obj_align(btn_talk_, LV_ALIGN_MID_RIGHT, -8, -38);
        lv_obj_add_event_cb(btn_talk_, &QuandongS3DevBoard::OnTouchTalk, LV_EVENT_CLICKED, nullptr);

        btn_stop_ = CreateTouchButton(layer, TOUCH_ICON_STOP, lv_color_hex(0xC62828));
        lv_obj_align(btn_stop_, LV_ALIGN_MID_RIGHT, -8, 38);
        lv_obj_add_event_cb(btn_stop_, &QuandongS3DevBoard::OnTouchStop, LV_EVENT_CLICKED, nullptr);
    }

    static void TouchUiTimerCb(void* arg) {
        static_cast<QuandongS3DevBoard*>(arg)->RefreshTouchUi();
    }

    void RefreshTouchUi() {
        if (btn_talk_ == nullptr || btn_stop_ == nullptr) {
            return;
        }
        auto state = Application::GetInstance().GetDeviceState();
        bool listening = (state == kDeviceStateListening);
        bool speaking = (state == kDeviceStateSpeaking);

        DisplayLockGuard lock(static_cast<Display*>(display_));
        lv_obj_set_style_border_width(btn_talk_, listening ? 4 : 0, 0);
        lv_obj_set_style_border_color(btn_talk_, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(btn_talk_, listening ? LV_OPA_COVER : LV_OPA_70, 0);

        lv_obj_set_style_border_width(btn_stop_, speaking ? 4 : 0, 0);
        lv_obj_set_style_border_color(btn_stop_, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(btn_stop_, speaking ? LV_OPA_COVER : LV_OPA_70, 0);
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
QuandongS3DevBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        InitializeSpi();
        InitializeIli9341Display();
        InitializeTouch();       // Pico: 触摸
        CreateTouchUi();         // Pico: 屏幕按钮
        StartTouchUiTimer();     // Pico: 按钮状态高亮
        InitializeButtons();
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
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }
};

DECLARE_BOARD(QuandongS3DevBoard);
