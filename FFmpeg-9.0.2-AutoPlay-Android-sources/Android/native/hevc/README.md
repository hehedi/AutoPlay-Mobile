# Android FFmpeg 软件解码部件

AutoPlay 使用 FFmpeg 项目的 `libavcodec`、`libavutil`、`libswscale`、`libswresample` 和 `libavformat`，在 LGPL 2.1 或后续版本配置下启用 `hevc`、`h264`、`mpeg2video`、`mpeg4`、`vp8`、`vp9`、`prores`、`dnxhd`、`mjpeg`、`vc1`、`dvvideo`、`wmv3`、`wmv1`、`wmv2`、`msmpeg4v3`、`msmpeg4v2`、`flv`、`vp6`、`vp6f`、`vp6a`、`hq_hqa`、`hqx`、`rawvideo`、`svq3`、`svq1`、`cinepak`、`huffyuv`、`utvideo`、`ffv1`、`cfhd` 视频解码器，`aac`、`aac_latm`、`ac3`、`ac3_fixed`、`eac3`、`truehd`、`mlp`、`dca`、`flac`、`opus`、`mp3`、`mp2`、`mp2float`、`mp1`、`vorbis`、`alac`、`wmav1`、`wmav2`、`wmapro`、`adpcm_ima_qt`、`adpcm_ima_wav`、`adpcm_ms` 及多款 PCM 音频解码器，`dvdsub`、`pgssub`、`dvbsub`、`subrip`、`ass`、`ssa`、`webvtt`、`movtext`、`text` 字幕解码器，以及 `mov`、`matroska`、`mxf`、`mpegts`、`mpegps`、`mpegvideo`、`avi`、`flv`、`asf`、`dv`、`srt`、`webvtt`、`ass` 解复用器。对应源为未修改的 FFmpeg 9.0.2 归档，SHA-256 为 `8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e`。源包附 `COPYING.LGPLv2.1`、`LICENSE.md`、桥接源码（`autoplay_hevc.h`、`autoplay_hevc.c`、`autoplay_media_bridge.c`）及构建入口。[FFmpeg 源码](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz) · [FFmpeg 许可说明](https://ffmpeg.org/legal.html)

## 输入、输出和资源边界

- 每次提交 Android MediaExtractor 的 Annex-B codec-specific data 或一个 Access Unit，时间戳为微秒。调用方串行使用同一实例，保留送包状态中的 Again，并在 seek 时 flush 后从前一个同步样本送包。桥保留一张已解码帧，调用方根据既有播放时钟显示或丢弃。
- 桥支持有明确 BT.709 矩阵和 limited/full range 的平面 8 或 10 位 YUV 4:2:0，显示格式为 8 位 SDR RGBA。BT.709 的 primaries 或 transfer 可省略。显式其它色域、HDR transfer、HDR 内容元数据及 Dolby Vision 元数据会在出帧前返回格式错误。
- 输入上限为 CSD 1 MiB、Access Unit 16 MiB、画面 3840×2160，解码器使用四线程。AVFrame 尺寸、格式和 PTS 通过验证后才进行转换。Surface 路径调用 Android NDK `ANativeWindow` 写入 RGBA8888。
- 系统缺少 DVD MPEG-2 解码器时，软件路径按已验证的 DVD 标题 VOB 授权范围供给可定位节目流。显示按实际帧的画幅和样本宽高比，支持标清八位 BT.601／BT.709 SDR。音轨使用同一解复用器和标题时间零点。视频预读目标为 600 ms，上限为 20 张标清帧。PCM 回调持有单个原始时标的交错 S16 块。AC-3 多声道有立体声下混配置。Android 使用系统媒体 AudioTrack 出声。
- 带 AC-3 的 DVD 定位先回读至目标之前最多 900 ms，保留一组 DVD 图像及音频解析、解码重叠状态的预滚。Android 按目标时间丢弃旧帧和 PCM，重新创建输出轨。暂停保留当前轨的设备位置。AudioTrack 队列最多预写 160 ms PCM。对真实时标空隙保留静默，同格式的设备轨维持连续。
- DVD 音轨按实际探测到的 AC-3 子流 0x80–0x87 枚举。切换在同一节目流实例先打开新解码器，再在现有标题时钟定位。每次切换隔离旧 PCM、解码帧与异步输出回执。
- 正文 DVD 位图字幕使用 IFO 确认的子流和 16 色 PGC 调色板。独立 BGRA 叠层的时间对应视频标题零点，定位时从常规视频音频预滚点前额外读最多约 10 秒、8192 个节目流包。字幕位图最多 720×576，供现有原生叠层使用。
- 当一张 DVD 位图横跨多个 PES 时，桥接层保存首包时标，FFmpeg 拼接续包。定位、换轨和新的带时标首包清理未完成的拼接，无法对应首包的续片直接丢弃。
- 同一字幕子流跨多个 PGC 时，根据标题节目流偏移确定首包对应的 16 色调色板。定位和反向定位都按当前包位置选表。
- 实时 DVD 回放在 20 帧容量内同时检查 600 ms 视频预读窗和 160 ms 已解码 PCM 目标，衔接在节目流中晚于视频出现的音频包。

## 在工程中重建

准备同 SHA 的 `artifacts/cache/ffmpeg-9.0.2.tar.xz` 和 Android NDK r30 30.0.16248370 的 `artifacts/android/toolchain/android-ndk-r30-windows.zip`。NDK Windows 包 SHA-1 为 `9bf167a1985fa7d4a036186b78f702eab9179408`。本次构建使用 Ubuntu 24.04 WSL 的 GCC、GNU Make、NASM、Python 3，及归档提取的 Ubuntu Clang/LLD 20.1.2。Android 目标 ABI、头文件、CRT 和 compiler-rt 来自原 NDK r30，目标 API 为 26。[Android NDK](https://developer.android.com/ndk/downloads)

Ubuntu Clang/LLD 工具的 Debian 包放入 `artifacts/android/hevc-native/llvm-linux/downloads`。本次使用的包为 `clang-20`、`lld-20`、`libclang-cpp20`、`libllvm20`、`llvm-20`、`llvm-20-runtime`、`llvm-20-linker-tools`、`libclang1-20`，版本均为 `1:20.1.2-0ubuntu1~24.04.3`。可使用 Ubuntu 软件源的 `apt-get download` 下载对应版本。提取阶段把所需工具放到工程的生成目录。

```powershell
./Android/scripts/Build-HevcSoftware.ps1 -Step ExtractCodec
./Android/scripts/Build-HevcSoftware.ps1 -Step ExtractRest
./Android/scripts/Build-HevcSoftware.ps1 -Step PrepareLinuxTools
./Android/scripts/Build-HevcSoftware.ps1 -Step RamBuild
./Android/scripts/Build-HevcSoftware.ps1 -Step Verify -Abi x64
./Android/scripts/Build-HevcSoftware.ps1 -Step Verify -Abi arm64
```

脚本 `build-ram.sh` 挂载工程内 `artifacts/android/hevc-native/ram-compile` 临时编译视图，并在结束时卸载。FFmpeg configure 实参见 `build-ffmpeg-linux.sh`，采用 `--disable-everything` 按需启用前述 LGPL 解码器、解复用器与解析器（`--enable-shared --disable-gpl --disable-version3 --disable-nonfree`）。工程保存各阶段编译日志、最终配置和 ELF 验证。五个动态库分别输出至 `artifacts/android/hevc-native/{x64,arm64}`。ELF 可加载段为 16 KiB 对齐。[Android 的 16 KiB 页面要求](https://developer.android.com/guide/practices/page-sizes)

## 替换 FFmpeg 动态库并重新链接

1. 解包提供的对应源归档。修改 FFmpeg 时，可将 `HEVC_BUILD_ROOT` 指向自己的生成目录，把解包后的源码置于它的 `ffmpeg-9.0.2` 子目录。按同样的子目录准备 `llvm-linux/toolchain`，并以 `HEVC_ANDROID_SDK` 指定 Android NDK 的 sysroot 和编译器资源目录所在根。编辑该源码后，运行 `bash build-ffmpeg-linux.sh <工程根> <x64或arm64> Configure`，依次执行 `Avutil`、`Avcodec`、`Swscale` 和 `Avformat`。保留当前动态库 SONAME 和 API 26、16 KiB 链接选项。
2. 用修改后的 FFmpeg 构建树重新运行同一脚本的 `Bridge` 阶段。它按动态库方式链接 `autoplay_hevc.c` 与 `autoplay_media_bridge.c`，输出 `libautoplay_hevc.so`。部署前用 `Verify` 核对该 ABI 五个产物的 SONAME、ELF ABI、Android API 标记、动态依赖和对齐。
3. 若从 AutoPlay 工程重建 APK，将同一 ABI 的五个新库放到对应 `artifacts/android/hevc-native` 子目录，并按 Android 构建入口重建。若在自己的 APK 副本中替换，`x64` 对应 `lib/x86_64/`，`arm64` 对应 `lib/arm64-v8a/`。替换同一 ABI 的五个条目，按 Android APK 的 16 KiB 规则对齐，并用自己的测试证书重新签名。改变签名的测试包使用独立安装环境。原 APK 的签名和发布渠道通过自己的发行流程维护。

## 运行范围

对应源没有 FFmpeg 源代码补丁。首次 Android x86_64 独立探针使用同一原授权影片的压缩包和原 hvcC，连续解码 554 张 1920×1080 Main10 帧。重定位输出的 14.556 秒 RGBA 帧与同版本 FFmpeg 桌面参考逐字节一致。ARM64 完成 ELF 架构、Android API 26、NDK r30 和动态依赖验证。x86_64 探针统计的是解码与颜色转换的吞吐，完整播放器的时间同步、前台渲染和 ARM64 设备表现由各自的端到端验收记录提供。
