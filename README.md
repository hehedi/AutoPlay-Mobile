[简体中文](README.md) | [English](README_EN.md)

# 一键播放 AutoPlay Mobile

**在手机与平板上看片、听歌、看图，同样可以便捷，同样可以专业。**

> **当前状态：Beta阶段，还有部分功能没有对齐，但当前处于可用状态**

[发布与下载](../../releases) · [AutoPlay 桌面版](https://github.com/hehedi/AutoPlay) · [关联软件](#related-apps) · [图文介绍](https://www.bilibili.com/opus/1261109162464509972) · [授权条款](https://github.com/hehedi/AutoPlay/blob/main/LICENSE)

免费 · **Android 8.0+（仅 64 位）** · 手机 / 平板 / TV 模式 · 多语言

AutoPlay 的移动端版本，在应用内也提供**AutoLibrary**（可在设置内关闭）。除了常见音视频与图片，也能直接打开 PSD / PSB、OpenEXR、图像序列、GIF / WebP 动图与 Motion Photo，内置 HDR / 杜比视界适配、3D LUT 预览、逐帧定位、A/B 对比、音画波形图表与字幕浏览器等工具，并与桌面端共用同一套响应式界面与交互逻辑。

内置「字幕浏览器」与「在线元数据」两款官方插件，也支持通过插件页面载入适配的 `.autoplayex` 扩展；开放 API 说明见：[查看 API 开放手册](https://github.com/hehedi/AutoPlay/tree/main/extensions)

可作为独立本地播放器使用，也可连接 AutoLibrary 服务端进行播放资产库内容与跨端播控。

AutoCard、AutoPlay、AutoLibrary 不会收集你的任何个人信息，全部数据均在本地或你自己的设备上运行，软件本身不会主动联网。

![AutoPlay Mobile 主界面](docs/autoplay-mobile-main.png)

## 请注意

· 软件内置了「在线元数据」插件，用于按需联网检索曲目/影片资料、封面、歌词与外挂字幕，具体访问域名与来源署名请查看该插件的“关于”页面。
该插件**默认关闭**，开启前会弹出权限与域名确认；因随安装包内嵌暂不支持单独卸载，若不想使用保持关闭或在「设置 → 插件」中随时关闭即可，关闭状态下不会联网。

· 「诊断日志」仅用于排查本地运行问题，会记录终端基础信息与运行日志，具体可在「软件设置 → 诊断日志」查看详情。此功能**默认关闭**，且不会自动上传。

## 核心功能

| 功能 | 说明 |
| --- | --- |
| **音视频与图像序列** | 播放常见音视频（优先硬件解码，HEVC SDR 原件支持软解备选）、无损音频及 `.cue` 分轨；支持本地连续静图自动归并为图像序列播放。 |
| **图片、动图与图层** | 支持常见图片、HEIF（依系统支持）、GIF / WebP 动图、Motion Photo、TGA、ICO / CUR、SVG，以及 OpenEXR 与 PSD / PSB；支持播放器内分图层查看 PSD 与多层 OpenEXR。 |
| **HDR、杜比视界与 LUT** | 识别 HDR10、HDR10+、HLG 与 Dolby Vision ，在具备解码与显示能力的设备上输出 HDR ，或自动回退兼容基础层 / SDR 色调映射；支持加载自定义 `.cube` 3D LUT。 |
| **音乐、歌词与音频链路** | 完整显示当前音频输出链路与实际输出规格；Android 14+ 支持兼容 USB DAC 的无混音（BitPerfect）偏好请求。支持本地与外挂歌词，也同样支持歌词增强。 |
| **字幕与字幕浏览器** | 支持 SRT、WebVTT、ASS / SSA、SBV 与蓝光 PGS / DVD 位图字幕；内置可开关的「字幕浏览器」插件，支持搜索、筛选、跟随高亮、点击跳转、延迟微调与复制/导出。 |
| **精确审阅与触控** | 逐帧步进、SMPTE 时间码定位、倍速与 A/B 点循环；提供原画与降分辨率回放档位，提示网络、读盘、解码或性能环节的掉帧。支持手势拖动进度、调节亮度与音量、长按呼出右键菜单及快捷键。 |
| **A/B 画面对比** | 横屏支持并排、滑动分割或叠加差异图；可载入参考图或对比视频片段，独立对齐后进行静帧或逐帧核对。 |
| **画面与声音分析** | 提供亮度波形、RGB 直方图与白平衡辅助；支持分声道音频波形、频谱图与 LUFS 响度表。 |
| **截图、标注与裁剪** | 保存无损当前帧、对比图或波形图；支持在画面上添加形状、文字与马赛克标注，支持旋转与裁切（均保存为新文件，不修改原件），并支持本地视频的 A/B 区间片段导出。 |
| **光盘、外设与投射** | 支持 USB OTG 外接光驱、本地 `BDMV` / `VIDEO_TS` 目录及 `.iso` / `.cue` 镜像（CD-DA 含 CD-TEXT、未加密 DVD 与蓝光，含内嵌 HDMV 交互菜单与外挂字幕）；支持 USB UVC 采集卡与本机摄像头预览；支持 DLNA 投射与接收、局域网网页/AutoPlay 广播及网络电台流播放。 |
| **手机、平板与 TV 适配** | 手机竖屏与平板/大屏完全使用桌面端布局，也内置了 TV 大屏幕浏览模式（在资产库进入）。 |

<a id="related-apps"></a>

## 与 AutoPlay、AutoCard、AutoLibrary 协作

| 软件 | 适合的工作 |
| --- | --- |
| **一键播放 AutoPlay Mobile** | 移动端独立影音/图片/图层播放器，同时内置 AutoLibrary 远程客户端；无需单独安装服务端即可在手机和平板上使用。 |
| **[一键播放 AutoPlay（桌面版）](https://github.com/hehedi/AutoPlay)** | Windows / Linux / macOS 桌面端完整专业播放器，额外支持摄影机原生 RAW SDK、WASAPI / ASIO / DSD、NDI 投射与资源管理器缩略图等桌面能力。 |
| **[一键导卡 AutoCard](https://github.com/hehedi/AutoCard)** | 桌面端拍摄团队 DIT 拷卡工具。自动识别机型，按项目、日期、机位与卡号归档，多目标盘同步复制、校验并生成导卡报告；支持批量转码生成代理文件。 |
| **[媒体资产库 AutoLibrary](https://github.com/hehedi/AutoLibrary)** | 本地媒体资产库，统一管理视频、照片与音乐，支持分类检索、树状浏览、照片墙、专辑/艺术家联动与 TV 模式。服务端需部署在桌面端或 Docker，移动端通过 TLS 指纹校验连接后可串流原件、脱机下载、上传入库、编辑元数据与歌词，并支持跨端远程播控与 Squeezelite 服务端终端。 |

## 下载与安装

1. 在 [Releases](../../releases) 下载对应架构的 APK 安装包及 `.sha256` 校验文件：
   - **绝大多数手机与平板**：选择 `arm64-v8a`（`-arm64-`）版本。
   - **模拟器或 x86_64 设备**：选择 `x86_64`（`-x64-`）版本。
   - 系统要求：**Android 8.0（API 26）及以上，仅支持 64 位设备**。
2. 核对 SHA-256 校验值无误后，在设备上允许“安装未知应用”并完成安装。
3. 无需额外分组件安装，单 APK 即包含播放器与 AutoLibrary 客户端。
4. 首次打开媒体时，可通过系统文件选择器（SAF）授权单个文件或目录；若希望使用内置文件浏览器及自动识别同目录外挂字幕/图像序列，可在「软件设置」中按需授予“所有文件访问权限”。

**与桌面版的平台差异说明**
- **摄影机原片 SDK**：移动端不支持解码电影机原片；连接 AutoLibrary 资产库时仍可查看其资料与已有预览。
- **加密光盘**：光盘播放仅支持未加密的 CD / DVD / 蓝光，不内置 CSS / AACS / BD+ 解密能力，BD-J 菜单未支持。
- **硬件与系统依赖**：HDR / 杜比视界显示、USB DAC 无混音偏好、外接光驱/采集卡供电与协议、倍速及高分辨率/高帧率回放效果受设备 SoC、GPU、驱动、Android 版本与存储/网络速度影响，不承诺任意设备均可满帧播放。

图表、差异图和显示调整用于辅助审阅，不能单独证明屏幕已完成物理校准。各格式可用的高级处理功能以当前回放路线为准。

## 项目缘起

AutoPlay 最初只是 AutoCard 素材浏览器里的一个快速预览窗口，后来随着拍摄工作与日常影音需求逐步发展为独立播放器。AutoPlay Mobile 将这套工具带到了手机与平板上——无论在片场回看、通勤听歌还是连接家里的 AutoLibrary 媒体库，都能用熟悉的方式顺手操作。

[早期开发记录与图文展示 →](https://www.bilibili.com/opus/1261109162464509972)

## 语言与许可

内置多语言，可在「软件设置 → 语言」中切换，同时支持在设置中自定义软件字体与歌词字体。

本软件**免费使用，采用专有授权，不公开源代码**。使用与分发限制请参阅 [`LICENSE`](https://github.com/hehedi/AutoPlay/blob/main/LICENSE)。第三方组件的许可声明见软件“关于”页面；随包内置的 LGPL 共享组件（FFmpeg 9.0.2 等）对应源代码归档随发布版本在 [Mobile FFmpeg](https://github.com/hehedi/AutoPlay/tree/main/AutoPlay-Android-FFmpeg-LGPL-sources) 一并提供，不包含 GPL 组件。

Copyright © 2026 **hehedi**. All Rights Reserved.
