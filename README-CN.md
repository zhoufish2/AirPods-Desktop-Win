<h1 align="center">
    <a href="https://github.com/zhoufish2/AirPods-Desktop-Win"><img src="/Source/Resource/Image/Icon.svg" alt="Icon" width="128"></a>
    <br>
    AirPods-Desktop-Win
</h1>
<p align="center">提升 AirPods 在 Windows 上的使用体验</p>
<p align="center">
    <a href="https://github.com/zhoufish2/AirPods-Desktop-Win/actions/workflows/windows.yml">
        <img src="https://github.com/zhoufish2/AirPods-Desktop-Win/actions/workflows/windows.yml/badge.svg"/>
    </a>
    <a href="https://github.com/zhoufish2/AirPods-Desktop-Win/releases">
        <img src="https://img.shields.io/github/v/release/zhoufish2/AirPods-Desktop-Win?include_prereleases"/>
    </a>
    <a href="https://github.com/zhoufish2/AirPods-Desktop-Win/releases">
        <img src="https://img.shields.io/github/downloads/zhoufish2/AirPods-Desktop-Win/total.svg"/>
    </a>
    <a href="https://github.com/zhoufish2/AirPods-Desktop-Win/compare">
        <img src="https://img.shields.io/badge/PRs-welcome-brightgreen.svg"/>
    </a>
    <a href="/LICENSE">
        <img src="https://img.shields.io/badge/license-GPLv3-yellow.svg"/>
    </a>
</p>
<p align="center">🌎 <a href="/README.md">English</a> | 🌏 简体中文 | 🌏 <a href="/README-TW.md">繁體中文</a></p>

## 🔍 预览

| 浅色主题 | 深色主题 |
| :---: | :---: |
| <img src="/Assets/Preview-Light.gif" alt="浅色主题弹窗动画" width="360"> | <img src="/Assets/Preview-Dark.gif" alt="深色主题弹窗动画" width="360"> |

## ✨ 特性

* 🔋 通知区域电池信息与弹窗显示。
* 🔌 系统托盘一键连接 / 断开，实时状态同步，并支持关机锁定防开机抢蓝牙。
* 👂 自动入耳检测与媒体播放控制（支持单耳/双耳暂停模式、双耳同时摘戴去重，可选 [MagicAAP](https://magicpods.app/magicaap/) L2CAP 耳检解决 AirPods Pro 3 非广播耳不刷新的问题，未装驱动自动回退 BLE）。
* 🚀 低延迟音频模式。
* 🌈 设备弹出窗口动画，以及浅色、深色或系统主题。

## 💻 系统要求

正式版本支持 Windows 10 1809 以上或 Windows 11 x64，不支持 32 位 Windows 与 ARM64。
现有 Qt 5／Win32 用户可直接使用程序内更新器迁移至 Qt 6／x64，现有用户设置会保留。

## 🛠️ 构建与测试

Windows 环境要求、构建命令与测试方式请参阅[构建说明](/Docs/Build.md)。

## 🤝 贡献

*AirPods-Desktop-Win* 是一个开源项目（GPL-3.0），基于 [SpriteOvO/AirPodsDesktop](https://github.com/SpriteOvO/AirPodsDesktop) 开发，您可以通过以下方式贡献：

* [打开问题](https://github.com/zhoufish2/AirPods-Desktop-Win/issues/new/choose) 来报告错误或建议新功能。
* [提交 PR](https://github.com/zhoufish2/AirPods-Desktop-Win/compare) 来修复错误、改进文档或添加功能。
* [翻译到其他语言](/CONTRIBUTING.md#-translation-guide) 或 [改进现有的翻译](/CONTRIBUTING.md#-translation-guide)。

更新项目文档时，请保持 `README.md`、`README-CN.md` 与 `README-TW.md` 的章节顺序、功能、命令、链接及致谢内容一致。

## 💎 第三方依赖项

* [Qt 6.8.3](https://www.qt.io/download-qt-installer) ([LGPLv3 License](https://doc.qt.io/qt-6/lgpl.html))
* [spdlog](https://github.com/gabime/spdlog) ([MIT License](https://github.com/gabime/spdlog/blob/v1.x/LICENSE))
* [cxxopts](https://github.com/jarro2783/cxxopts) ([MIT License](https://github.com/jarro2783/cxxopts/blob/master/LICENSE))
* [cpr](https://github.com/whoshuu/cpr) ([MIT License](https://github.com/whoshuu/cpr/blob/master/LICENSE))
* [json](https://github.com/nlohmann/json) ([MIT License](https://github.com/nlohmann/json/blob/develop/LICENSE.MIT))
* [SingleApplication](https://github.com/itay-grudev/SingleApplication) ([MIT License](https://github.com/itay-grudev/SingleApplication/blob/master/LICENSE))
* [pfr](https://github.com/boostorg/pfr) ([BSL-1.0 License](https://github.com/boostorg/pfr/blob/develop/LICENSE_1_0.txt))
* [magic_enum](https://github.com/Neargye/magic_enum) ([MIT License](https://github.com/Neargye/magic_enum/blob/master/LICENSE))
* [stacktrace](https://github.com/boostorg/stacktrace) ([BSL-1.0 License](https://www.boost.org/LICENSE_1_0.txt))
* [Inter](/Source/Resource/Font/Inter/LICENSE.txt) (SIL Open Font License 1.1)
* [Noto Sans TC](/Source/Resource/Font/NotoSansTC/LICENSE.txt) (SIL Open Font License 1.1)

## 🍺 致谢

* [SpriteOvO/AirPodsDesktop](https://github.com/SpriteOvO/AirPodsDesktop)
* [lyzbcy/AirPods-Windows](https://github.com/lyzbcy/AirPods-Windows)
* [OpenPods](https://github.com/adolfintel/OpenPods)
* [Discontinued Privacy: Personal Data Leaks in Apple Bluetooth-Low-Energy Continuity Protocols](https://hal.inria.fr/hal-02394619/document)
* [MagicPods](https://magicpods.app/)
