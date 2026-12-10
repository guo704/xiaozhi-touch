#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把「触摸按钮」改动应用到官方 xiaozhi-esp32 v2.1.0 源码上。

用法:  python3 patch.py <xiaozhi源码目录>

做的事:
  1. 复制 overlay/ 下的板级文件（quandong-s3-dev 板 + 触摸按钮 UI）
  2. 给 main/display/lcd_display.h/.cc 加字体访问接口
  3. 给根 CMakeLists.txt 加两条忽略警告的编译选项
每一步都幂等，重复跑不会重复插入。
"""
import os
import sys
import shutil

HERE = os.path.dirname(os.path.abspath(__file__))


def log(msg):
    print("[patch] " + msg)


def copy_overlay(root):
    src_root = os.path.join(HERE, "overlay")
    if not os.path.isdir(src_root):
        log("没有 overlay 目录，跳过")
        return
    count = 0
    for dirpath, _dirnames, filenames in os.walk(src_root):
        rel = os.path.relpath(dirpath, src_root)
        dst_dir = root if rel == "." else os.path.join(root, rel)
        if not os.path.isdir(dst_dir):
            os.makedirs(dst_dir)
        for name in filenames:
            shutil.copyfile(os.path.join(dirpath, name), os.path.join(dst_dir, name))
            count += 1
    log("overlay 复制完成，%d 个文件" % count)


def edit(root, relpath, old, new, marker):
    path = os.path.join(root, relpath)
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if marker in text:
        log("%s 已改过，跳过" % relpath)
        return
    if old not in text:
        raise SystemExit("[patch] 锚点没找到，源码版本可能不匹配: %s" % relpath)
    text = text.replace(old, new, 1)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    log("%s 修改成功" % relpath)


def main():
    if len(sys.argv) < 2:
        raise SystemExit("用法: python3 patch.py <xiaozhi源码目录>")
    root = sys.argv[1]
    if not os.path.isdir(os.path.join(root, "main")):
        raise SystemExit("[patch] 目录不对，找不到 main/")

    copy_overlay(root)

    # 1) lcd_display.h —— 暴露主题字体
    edit(
        root,
        "main/display/lcd_display.h",
        "    // Set whether to hide chat messages/subtitles\n"
        "    void SetHideSubtitle(bool hide);\n",
        "    // Set whether to hide chat messages/subtitles\n"
        "    void SetHideSubtitle(bool hide);\n"
        "\n"
        "    // Pico: 供外部（板级代码）创建控件时取字体用\n"
        "    lv_font_t* GetTextFont();\n"
        "    lv_font_t* GetLargeIconFont();\n",
        "GetLargeIconFont",
    )

    # 2) lcd_display.cc —— 实现（追加到文件末尾）
    path_cc = os.path.join(root, "main/display/lcd_display.cc")
    with open(path_cc, "r", encoding="utf-8") as f:
        cc = f.read()
    if "LcdDisplay::GetLargeIconFont" in cc:
        # 已打过补丁：把早期那版「丢 const」的写法升级成 const_cast
        old_text = ("    return static_cast<LvglTheme*>(current_theme_)->text_font()->font();")
        old_icon = ("    return static_cast<LvglTheme*>(current_theme_)->large_icon_font()->font();")
        if old_text in cc or old_icon in cc:
            cc = cc.replace(
                old_text,
                "    return const_cast<lv_font_t*>(\n"
                "        static_cast<LvglTheme*>(current_theme_)->text_font()->font());")
            cc = cc.replace(
                old_icon,
                "    return const_cast<lv_font_t*>(\n"
                "        static_cast<LvglTheme*>(current_theme_)->large_icon_font()->font());")
            with open(path_cc, "w", encoding="utf-8") as f:
                f.write(cc)
            log("main/display/lcd_display.cc 已升级为 const_cast 版本")
        else:
            log("main/display/lcd_display.cc 已改过，跳过")
    else:
        cc = cc.rstrip("\n") + "\n" + (
            "\n"
            "// Pico: 字体访问（不加锁，调用方需已持 DisplayLockGuard）\n"
            "// lv_font_t* 签名是给板级 UI 用的，而 LvglFont::font() 返回 const 指针，\n"
            "// 这里必须 const_cast 掉；字体对象本身由主题持有，不会被我们改写。\n"
            "lv_font_t* LcdDisplay::GetTextFont() {\n"
            "    return const_cast<lv_font_t*>(\n"
            "        static_cast<LvglTheme*>(current_theme_)->text_font()->font());\n"
            "}\n"
            "\n"
            "lv_font_t* LcdDisplay::GetLargeIconFont() {\n"
            "    return const_cast<lv_font_t*>(\n"
            "        static_cast<LvglTheme*>(current_theme_)->large_icon_font()->font());\n"
            "}\n"
        )
        with open(path_cc, "w", encoding="utf-8") as f:
            f.write(cc)
        log("main/display/lcd_display.cc 修改成功")

    # 3) 根 CMakeLists.txt —— 放宽两条警告
    edit(
        root,
        "CMakeLists.txt",
        "project(xiaozhi)\n",
        "project(xiaozhi)\n"
        "\n"
        'idf_build_set_property(COMPILE_OPTIONS "-Wno-error=format" APPEND)\n'
        'idf_build_set_property(COMPILE_OPTIONS "-Wno-error=implicit-function-declaration" APPEND)\n',
        "Wno-error=implicit-function-declaration",
    )

    # 4) 【关键】main/Kconfig.projbuild —— 注册新板型
    #    没有这一步，sdkconfig 里的 CONFIG_BOARD_TYPE_QUANDONG_S3_DEV 会被 Kconfig 丢弃，
    #    idf.py 静默回落到默认 BOARD_TYPE_BREAD_COMPACT_WIFI（= CompactWifiBoard + SSD1306），
    #    编出来的固件屏幕根本不亮。这是 2026-11-28 那次失败的根因。
    edit(
        root,
        "main/Kconfig.projbuild",
        '    config BOARD_TYPE_BREAD_COMPACT_WIFI\n'
        '        bool "Bread Compact WiFi (面包板)"\n'
        '        depends on IDF_TARGET_ESP32S3\n',
        '    config BOARD_TYPE_BREAD_COMPACT_WIFI\n'
        '        bool "Bread Compact WiFi (面包板)"\n'
        '        depends on IDF_TARGET_ESP32S3\n'
        '    config BOARD_TYPE_QUANDONG_S3_DEV\n'
        '        bool "LCDWiki ES3C28P 2.8 inch (ILI9341 + FT6336)"\n'
        '        depends on IDF_TARGET_ESP32S3\n',
        "BOARD_TYPE_QUANDONG_S3_DEV",
    )

    # 5) 【关键】main/CMakeLists.txt —— 让 BOARD_TYPE 指向我们的板级目录
    edit(
        root,
        "main/CMakeLists.txt",
        'if(CONFIG_BOARD_TYPE_BREAD_COMPACT_WIFI)\n'
        '    set(BOARD_TYPE "bread-compact-wifi")\n',
        'if(CONFIG_BOARD_TYPE_QUANDONG_S3_DEV)\n'
        '    set(BOARD_TYPE "quandong-s3-dev")\n'
        '    set(BUILTIN_TEXT_FONT font_puhui_basic_20_4)\n'
        '    set(BUILTIN_ICON_FONT font_awesome_20_4)\n'
        '    set(DEFAULT_EMOJI_COLLECTION twemoji_64)\n'
        'elseif(CONFIG_BOARD_TYPE_BREAD_COMPACT_WIFI)\n'
        '    set(BOARD_TYPE "bread-compact-wifi")\n',
        "quandong-s3-dev",
    )

    # 5b) 【关键】main/CMakeLists.txt —— main/ui/*.c（主界面像素图）也要编进去
    #     官方只 GLOB 了 boards/<板型>/*.cc，别的目录不会参与编译。
    edit(
        root,
        "main/CMakeLists.txt",
        "list(APPEND SOURCES ${BOARD_SOURCES})\n",
        "list(APPEND SOURCES ${BOARD_SOURCES})\n"
        "\n"
        "# Pico: 主界面像素图资源（main/ui/*.c）\n"
        "file(GLOB PICO_UI_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/ui/*.c)\n"
        "list(APPEND SOURCES ${PICO_UI_SOURCES})\n",
        "PICO_UI_SOURCES",
    )

    # 6) 状态灯：idle 时留一颗暗绿常亮，一眼能看出板子还在跑
    #    （SingleLed 默认 idle 是 TurnOff，黑着分不清"待机"和"死了"）
    try:
        edit(
            root,
            "main/led/single_led.cc",
            "        case kDeviceStateIdle:\n"
            "            TurnOff();\n"
            "            break;",
            "        case kDeviceStateIdle:\n"
            "            /* Pico: 待机常亮暗绿，指示运行中 */\n"
            "            SetColor(0, 3, 0);\n"
            "            TurnOn();\n"
            "            break;",
            "Pico: 待机常亮暗绿",
        )
    except SystemExit as e:
        log("跳过 idle 状态灯改动: %s" % e)

    # 7) 【Pico】SingleLed 的 TurnOff 本来是 private，关机时要能灭灯
    try:
        edit(
            root,
            "main/led/single_led.h",
            "    void TurnOn();\n"
            "    void TurnOff();\n"
            "    void SetColor(uint8_t r, uint8_t g, uint8_t b);\n",
            "public:  // Pico: 暴露 LED 开关，供板级代码关机时灭灯\n"
            "    void TurnOn();\n"
            "    void TurnOff();\n"
            "    void SetColor(uint8_t r, uint8_t g, uint8_t b);\n",
            "Pico: 暴露 LED 开关",
        )
    except SystemExit as e:
        log("跳过 LED 接口改动: %s" % e)

    # 8) 【Pico】固定深色（黑底）主题 + 高对比配色
    #    官方默认 theme=light（白底黑字）。dark 主题本身已带「黑底 + 白字 + 白图标」，
    #    这里只需：① 强制启用 dark（不读 NVS 残留值）② 用户气泡由亮绿 #00FF00 改暗绿，
    #    因为 dark 主题下气泡文字是白色，白字压在亮绿上看不清 ③ 开机先刷黑，避免白闪。
    try:
        edit(
            root,
            "main/display/lcd_display.cc",
            '    std::string theme_name = settings.GetString("theme", "light");\n'
            "    current_theme_ = LvglThemeManager::GetInstance().GetTheme(theme_name);\n",
            "    // Pico: 固定深色（黑底）主题，忽略 NVS 里可能残留的 light 设置\n"
            '    std::string theme_name = settings.GetString("theme", "dark");\n'
            '    if (theme_name != "dark") {\n'
            '        theme_name = "dark";\n'
            "    }\n"
            "    current_theme_ = LvglThemeManager::GetInstance().GetTheme(theme_name);\n",
            "Pico: 固定深色",
        )

        # 聊天区底色：0x1F1F1F -> 纯黑（用户要求「黑底」）
        edit(
            root,
            "main/display/lcd_display.cc",
            "    dark_theme->set_chat_background_color(lv_color_hex(0x1F1F1F));\n",
            "    /* Pico: 聊天区底色改纯黑 */\n"
            "    dark_theme->set_chat_background_color(lv_color_hex(0x000000));\n",
            "Pico: 聊天区底色改纯黑",
        )

        # 用户气泡：亮绿(白字看不清) -> 深绿(白字清晰)
        edit(
            root,
            "main/display/lcd_display.cc",
            "    dark_theme->set_user_bubble_color(lv_color_hex(0x00FF00));\n",
            "    /* Pico: 用户气泡改深绿，白字可读（原亮绿配白字对比不足） */\n"
            "    dark_theme->set_user_bubble_color(lv_color_hex(0x0B5D2E));\n",
            "Pico: 用户气泡改深绿",
        )

        # 助手气泡稍提亮，和纯黑聊天区拉开层次
        edit(
            root,
            "main/display/lcd_display.cc",
            "    dark_theme->set_assistant_bubble_color(lv_color_hex(0x222222));\n",
            "    /* Pico: 助手气泡提到 #2A2A2A，在黑底上有层次 */\n"
            "    dark_theme->set_assistant_bubble_color(lv_color_hex(0x2A2A2A));\n",
            "Pico: 助手气泡提到",
        )

        # 开机首帧：先刷黑，避免黑底主题下白色一闪
        edit(
            root,
            "main/display/lcd_display.cc",
            "    // draw white\n"
            "    std::vector<uint16_t> buffer(width_, 0xFFFF);\n",
            "    // Pico: 开机先刷黑，避免黑底主题下白闪\n"
            "    std::vector<uint16_t> buffer(width_, 0x0000);\n",
            "Pico: 开机先刷黑",
        )
    except SystemExit as e:
        log("跳过深色主题改动: %s" % e)

    # 9) 【Pico】AudioService：外部 PCM 直接入播放队列（网络音乐播放）
    #    2.1.0 没有 AddAudioData 之类的注入口，官方只有 server Opus 解码这一条路。
    #    这里加三个 public 方法，让板级代码能把 24kHz s16le PCM 直接塞进 audio_playback_queue_，
    #    复用 AudioOutputTask 的完整逻辑（自动 EnableOutput、电源定时器、AEC 时间戳）。
    edit(
        root,
        "main/audio/audio_service.h",
        "    void PlaySound(const std::string_view& sound);\n",
        "    void PlaySound(const std::string_view& sound);\n"
        "\n"
        "    // Pico: 外部 PCM 直接入播放队列（音乐播放用，须与 codec 输出采样率一致）\n"
        "    bool PushPcmToPlayback(std::vector<int16_t>&& pcm);\n"
        "    void ClearPlaybackQueue();\n"
        "    size_t GetPlaybackQueueDepth();\n",
        "Pico: 外部 PCM 直接入播放队列",
    )

    path_cc = os.path.join(root, "main/audio/audio_service.cc")
    with open(path_cc, "r", encoding="utf-8") as f:
        cc = f.read()
    if "AudioService::PushPcmToPlayback" in cc:
        log("main/audio/audio_service.cc 已改过，跳过")
    else:
        cc = cc.rstrip("\n") + "\n" + (
            "\n"
            "// Pico: 外部 PCM 入播放队列（网络音乐播放）\n"
            "bool AudioService::PushPcmToPlayback(std::vector<int16_t>&& pcm) {\n"
            "    if (pcm.empty()) {\n"
            "        return false;\n"
            "    }\n"
            "    auto task = std::make_unique<AudioTask>();\n"
            "    task->type = kAudioTaskTypeDecodeToPlaybackQueue;\n"
            "    task->pcm = std::move(pcm);\n"
            "    task->timestamp = 0;\n"
            "    {\n"
            "        std::lock_guard<std::mutex> lock(audio_queue_mutex_);\n"
            "        if (service_stopped_) {\n"
            "            return false;\n"
            "        }\n"
            "        audio_playback_queue_.push_back(std::move(task));\n"
            "    }\n"
            "    audio_queue_cv_.notify_all();\n"
            "    return true;\n"
            "}\n"
            "\n"
            "void AudioService::ClearPlaybackQueue() {\n"
            "    std::lock_guard<std::mutex> lock(audio_queue_mutex_);\n"
            "    audio_playback_queue_.clear();\n"
            "    audio_decode_queue_.clear();\n"
            "    if (opus_decoder_) {\n"
            "        opus_decoder_->ResetState();\n"
            "    }\n"
            "}\n"
            "\n"
            "size_t AudioService::GetPlaybackQueueDepth() {\n"
            "    std::lock_guard<std::mutex> lock(audio_queue_mutex_);\n"
            "    return audio_playback_queue_.size();\n"
            "}\n"
        )
        with open(path_cc, "w", encoding="utf-8") as f:
            f.write(cc)
        log("main/audio/audio_service.cc 修改成功")

    # 10) 【Pico】board.h —— 加一个「收到用户语音识别文本」的虚函数
    #     用来做本地点歌拦截（见 11）。默认空实现，别的板型不受影响。
    try:
        edit(
            root,
            "main/boards/common/board.h",
            "    virtual void SetNetworkEventCallback(NetworkEventCallback callback) { (void)callback; }\n",
            "    virtual void SetNetworkEventCallback(NetworkEventCallback callback) { (void)callback; }\n"
            "    // Pico: 收到用户语音识别文本(stt)时回调板级代码，用于本地意图拦截\n"
            "    virtual void OnUserText(const std::string& text) { (void)text; }\n",
            "Pico: 收到用户语音识别文本",
        )
    except SystemExit as e:
        log("跳过 board.h OnUserText 改动: %s" % e)

    # 11) 【Pico】application.cc —— stt 分支里把识别文本转给板级代码
    #     云端模型总先调它自己的 search_music，搜不到就回「找不到」，永远不会调用
    #     设备侧的 self.music.play_song。所以在最上游抓文本，板子自己判意图。
    try:
        edit(
            root,
            "main/application.cc",
            '                ESP_LOGI(TAG, ">> %s", text->valuestring);\n',
            '                ESP_LOGI(TAG, ">> %s", text->valuestring);\n'
            "                // Pico: 交给板级代码做本地意图拦截（点歌不依赖云端工具选择）\n"
            "                Board::GetInstance().OnUserText(text->valuestring);\n",
            "Pico: 交给板级代码做本地意图拦截",
        )
    except SystemExit as e:
        log("跳过 application.cc OnUserText 调用: %s" % e)

    # 12) 【Pico】BLE 投喂：打开 NimBLE（observer + central）
    #     为什么需要 central：micro:bit 的 MakeCode「蓝牙串口写入字符串」是 GATT 通知，
    #     只有被连接并订阅了 TX 特征后才真正发出数据；只扫描（observer）永远收不到。
    #     sdkconfig.defaults 会被 `idf.py set-target` 读取并生成 sdkconfig，
    #     所以在这里追加就够，不用去改 workflow。
    path_sdk = os.path.join(root, "sdkconfig.defaults")
    with open(path_sdk, "r", encoding="utf-8") as f:
        sdk = f.read()
    if "CONFIG_BT_NIMBLE_ENABLED" in sdk:
        log("sdkconfig.defaults 已含 NimBLE 配置，跳过")
    else:
        sdk = sdk.rstrip("\n") + "\n" + (
            "\n"
            "# Pico: BLE central（连接 micro:bit 的 UART 服务收 FISHFEED）\n"
            "# observer 用于扫描，central 用于发起连接/做 GATT client\n"
            "CONFIG_BT_ENABLED=y\n"
            "CONFIG_BT_NIMBLE_ENABLED=y\n"
            "CONFIG_BT_NIMBLE_ROLE_CENTRAL=y\n"
            "CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=n\n"
            "CONFIG_BT_NIMBLE_ROLE_BROADCASTER=y\n"
            "CONFIG_BT_NIMBLE_ROLE_OBSERVER=y\n"
            "CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1\n"
            "CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=255\n"
            "CONFIG_BT_NIMBLE_LOG_LEVEL_NONE=y\n"
            "CONFIG_BT_NIMBLE_NVS_PERSIST=n\n"
            "CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=4096\n"
            "# WiFi 与 BLE 共用射频，必须开共存，否则两边互相打断\n"
            "CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y\n"
        )
        with open(path_sdk, "w", encoding="utf-8") as f:
            f.write(sdk)
        log("sdkconfig.defaults 追加 NimBLE(observer+central) 配置")

    # 【Pico 修正】不管上面走哪条分支，都强制把 BROADCASTER 置 y
    #   没有广播角色时 ble_gap_adv_set_fields() 直接返回 BLE_HS_ENOTSUP(8)，
    #   鱼缸信标 "FISHTANK" 广播不出去 → C3 永远判不到「贴近」→ 4 号灯不亮、按键被忽略。
    with open(path_sdk, "r", encoding="utf-8") as f:
        sdk = f.read()
    fixed = sdk
    if "CONFIG_BT_NIMBLE_ROLE_BROADCASTER" in fixed:
        out = []
        for line in fixed.splitlines():
            if line.startswith("CONFIG_BT_NIMBLE_ROLE_BROADCASTER"):
                line = "CONFIG_BT_NIMBLE_ROLE_BROADCASTER=y"
            out.append(line)
        fixed = "\n".join(out) + "\n"
    else:
        fixed = fixed.rstrip("\n") + "\nCONFIG_BT_NIMBLE_ROLE_BROADCASTER=y\n"
    if fixed != sdk:
        with open(path_sdk, "w", encoding="utf-8") as f:
            f.write(fixed)
        log("sdkconfig.defaults 已强制 CONFIG_BT_NIMBLE_ROLE_BROADCASTER=y")
    else:
        log("sdkconfig.defaults BROADCASTER 已是 y")

    # 11) 【Pico】自定义唤醒词：沃雷个豆（MultiNet 命令词识别，替代 WakeNet「你好小智」）
    #    机制（2.1.0 源码已内置，不需要改 C）：
    #      AudioService::SetModelsList() 发现 assets 里有 multinet 模型（ESP_MN_PREFIX）
    #      → 自动 new CustomWakeWord()（MultiNet 命令词）
    #      → CustomWakeWord 从 assets/index.json 的 multinet_model.commands 读拼音命令词
    #      → 命中即触发唤醒（显示文本用 CONFIG_CUSTOM_WAKE_WORD_DISPLAY）
    #    所以只要 sdkconfig 选中 MultiNet + 拼音命令词，build_default_assets.py
    #    会自动把 mn6_cn（3.7MB）打进 assets 分区并写好 index.json。
    with open(path_sdk, "r", encoding="utf-8") as f:
        sdk = f.read()
    if "CONFIG_CUSTOM_WAKE_WORD" not in sdk:
        sdk = sdk.rstrip("\n") + "\n" + (
            "\n"
            "# Pico: 自定义唤醒词（MultiNet，拼音用空格分隔）\n"
            "CONFIG_USE_CUSTOM_WAKE_WORD=y\n"
            'CONFIG_CUSTOM_WAKE_WORD="wo lei ge dou"\n'
            'CONFIG_CUSTOM_WAKE_WORD_DISPLAY="沃雷个豆"\n'
            "CONFIG_CUSTOM_WAKE_WORD_THRESHOLD=10\n"
            "CONFIG_SR_MN_CN_MULTINET6_QUANT=y\n"
        )
        with open(path_sdk, "w", encoding="utf-8") as f:
            f.write(sdk)
        log("sdkconfig.defaults 追加自定义唤醒词「沃雷个豆」")
    else:
        log("sdkconfig.defaults 已含自定义唤醒词配置，跳过")

    # 11b) 【Pico】灵敏度调优：唤醒阈值统一改成 WAKE_TH（数值越小越灵敏）
    #     v35 = 10 → 误唤醒太多；改成 25 折中（仍需远场可唤醒）
    #     阈值写进 assets/index.json 的 multinet_model.threshold，
    #     所以改这个值必须连 assets 分区一起烧（flash_wake2.py）。
    WAKE_TH = 25
    import re
    with open(path_sdk, "r", encoding="utf-8") as f:
        sdk = f.read()
    m = re.search(r"^CONFIG_CUSTOM_WAKE_WORD_THRESHOLD=(\d+)", sdk, re.M)
    if not m:
        log("警告：没找到 CONFIG_CUSTOM_WAKE_WORD_THRESHOLD，请检查")
    elif int(m.group(1)) == WAKE_TH:
        log("唤醒阈值已是 %d，跳过" % WAKE_TH)
    else:
        old = int(m.group(1))
        sdk = sdk[:m.start(1)] + str(WAKE_TH) + sdk[m.end(1):]
        with open(path_sdk, "w", encoding="utf-8") as f:
            f.write(sdk)
        log("sdkconfig.defaults 唤醒阈值 %d → %d" % (old, WAKE_TH))

    # 11c) 【Pico】麦克风灵敏度：ES8311 输入增益 30dB → 36dB
    #     （esp_codec_dev_set_in_gain，开启输入时生效；说话小声/离得远也能听到）
    edit(root, "main/audio/codecs/es8311_audio_codec.cc",
         "    input_gain_ = 30;",
         "    input_gain_ = 36;  // Pico: 提高麦克风灵敏度 30->36dB",
         "Pico: 提高麦克风灵敏度 30->36dB")

    log("全部完成 ✅")


if __name__ == "__main__":
    main()
