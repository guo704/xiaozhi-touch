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

    log("全部完成 ✅")


if __name__ == "__main__":
    main()
