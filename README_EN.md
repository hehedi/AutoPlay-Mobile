[简体中文](README.md) | [English](README_EN.md)

# AutoPlay Mobile

**Watch videos, listen to music, and view images on phones and tablets — simple for daily use, ready for professional work.**

> **Current Status: Beta — some features are still being aligned with the desktop edition, but the app is ready for everyday use.**

[Releases & Downloads](../../releases) · [AutoPlay Desktop](https://github.com/hehedi/AutoPlay) · [Related Apps](#related-apps) · [Visual Overview](https://www.bilibili.com/opus/1261109162464509972) · [License](LICENSE)

Free · **Android 8.0+ (64-bit only)** · Phone / Tablet / TV Mode · Multilingual

The mobile edition of AutoPlay, with **AutoLibrary** built into the app (can be disabled in Settings). Alongside common audio, video, and image formats, it directly opens PSD / PSB, OpenEXR, image sequences, animated GIF / WebP, and Motion Photos. It includes HDR / Dolby Vision adaptation, 3D LUT preview, frame-accurate stepping, A/B comparison, video/audio scopes, and a Subtitle Browser, sharing the same responsive interface and interaction logic as the desktop edition.

Includes two official built-in plugins — **Subtitle Browser** and **Online Metadata** — and supports loading compatible `.autoplayex` extensions via the Plugins page. Open API documentation: [Plugin API Documentation](https://github.com/hehedi/AutoPlay/tree/main/extensions)

Works as a standalone local player, or connects to an AutoLibrary server for library playback and cross-device playback control.

AutoCard, AutoPlay, and AutoLibrary do not collect any personal information. All data stays local or on your own devices, and the core app does not initiate network connections on its own.

![AutoPlay Mobile Main Interface](docs/autoplay-mobile-main.png)

## Please Note

- The app bundles the **Online Metadata** plugin for on-demand lookup of track/movie details, cover art, lyrics, and external subtitles (see the plugin's "About" page for accessed domains and source attributions).
  This plugin is **disabled by default** and prompts for permission and domain confirmation before enabling. Because it is embedded in the APK, it cannot be uninstalled separately; if you do not want to use it, keep it off or disable it anytime under *Settings > Plugins*. It does not connect to the internet while disabled.

- **Diagnostic Logs** are used strictly for troubleshooting local runtime issues, recording basic device info and runtime logs (see *Settings > Diagnostic Logs* for details). This feature is **disabled by default** and does not upload automatically.

## Key Features

| Feature | Description |
| --- | --- |
| **Audio, Video & Sequences** | Plays common audio/video formats (hardware decoding preferred, with software decoding fallback for HEVC SDR originals), lossless audio, and `.cue` sheets; automatically groups sequential local still images into playable image sequences. |
| **Images, Animations & Layers** | Supports common image formats, HEIF (system-dependent), animated GIF / WebP, Motion Photos, TGA, ICO / CUR, SVG, OpenEXR, and PSD / PSB; inspect individual layers in PSD and multi-layer OpenEXR files inside the player. |
| **HDR, Dolby Vision & LUTs** | Detects HDR10, HDR10+, HLG, and Dolby Vision, outputting HDR on capable decoders and displays or falling back to a compatible base layer / SDR tone mapping; supports loading custom `.cube` 3D LUTs. |
| **Music, Lyrics & Audio Chain** | Displays the full active audio signal path and output specs; supports bit-perfect (mixer-bypass) audio preference requests for compatible USB DACs on Android 14+. Supports local/external lyrics and built-in lyrics enhancement. |
| **Subtitles & Subtitle Browser** | Supports SRT, WebVTT, ASS / SSA, SBV, and Blu-ray PGS / DVD bitmap subtitles; includes a toggleable **Subtitle Browser** plugin with search, filtering, live line highlighting, tap-to-seek, delay fine-tuning, and copy/export. |
| **Accurate Review & Touch** | Frame-by-frame stepping, SMPTE timecode seeking, playback speed control, and A-B loop; offers full- and reduced-resolution modes with frame-drop indicators for network, disk, decode, or performance bottlenecks. Supports touch gestures for scrubbing, brightness, and volume, long-press context menus, and keyboard shortcuts. |
| **A/B Comparison** | Side-by-side, split-wipe, and difference views in landscape orientation; load a reference image or comparison video clip and align independently for still-frame or frame-by-frame checks. |
| **Video & Audio Scopes** | Luma waveform, RGB histogram, and white-balance assist, plus per-channel audio waveform, spectrum analyzer, and LUFS loudness meter. |
| **Capture, Markup & Trimming** | Save lossless still frames, comparison views, or waveform snapshots; add shapes, text, and mosaic blur onto frames, rotate or crop images (saved as new files without modifying originals), and export A-B trimmed clips from local videos. |
| **Discs, Devices & Casting** | Supports USB OTG external optical drives, local `BDMV` / `VIDEO_TS` folders, and `.iso` / `.cue` images (CD-DA with CD-TEXT, unencrypted DVD and Blu-ray, including embedded HDMV interactive menus and external subtitles); supports USB UVC capture cards and built-in camera preview; supports DLNA casting/receiving, LAN browser / AutoPlay broadcasting, and internet radio streams. |
| **Phone, Tablet & TV Layouts** | Uses the full desktop layout across phone portrait, tablet, and large-screen views, and includes a built-in TV big-screen browsing mode (accessible from AutoLibrary). |

<a id="related-apps"></a>

## Working with AutoPlay, AutoCard & AutoLibrary

| Application | What It Does |
| --- | --- |
| **AutoPlay Mobile** | Standalone mobile media, image, and layer player with a built-in AutoLibrary remote client; works on phones and tablets without needing a separate server installation. |
| **[AutoPlay (Desktop)](https://github.com/hehedi/AutoPlay)** | Full desktop player for Windows / Linux / macOS, adding native cinema camera RAW SDKs, WASAPI / ASIO / DSD output, NDI streaming, file explorer thumbnails, and other desktop capabilities. |
| **[AutoCard](https://github.com/hehedi/AutoCard)** | Desktop DIT offload tool for production teams. Auto-detects camera models, archives footage by project, date, camera, and reel, and copies to multiple drives simultaneously with checksum verification and offload reports; supports batch proxy transcoding. |
| **[AutoLibrary](https://github.com/hehedi/AutoLibrary)** | Local media asset library managing videos, photos, and music in one place, with category search, tree view, photo wall, album/artist linking, and TV mode. With the server deployed on desktop or Docker, the mobile app connects via TLS fingerprint verification to stream originals, download for offline playback, upload media to the library, edit metadata and lyrics, and support cross-device remote control and Squeezelite server endpoints. |

## Download & Installation

1. Download the APK for your device architecture along with its `.sha256` checksum file from [Releases](../../releases):
   - **Most phones and tablets**: Choose the `arm64-v8a` (`-arm64-`) build.
   - **Emulators or x86_64 devices**: Choose the `x86_64` (`-x64-`) build.
   - System requirements: **Android 8.0 (API 26) or later, 64-bit devices only**.
2. Verify the SHA-256 checksum, allow "Install unknown apps" on your device, and complete the installation.
3. No separate component installation is required — a single APK includes both the player and the AutoLibrary client.
4. On first launch, you can grant access to individual files or folders via the system file picker (SAF). If you prefer to use the built-in file browser and automatically detect external subtitles or image sequences in the same folder, you can grant "All files access" as needed in *Settings*.

**Platform Differences vs. Desktop**

- **Cinema Camera RAW SDKs**: Decoding native cinema camera RAW files is not supported on mobile; when connected to an AutoLibrary server, you can still inspect item metadata and existing previews.
- **Encrypted Discs**: Optical disc playback supports unencrypted CD / DVD / Blu-ray media only. CSS / AACS / BD+ decryption is not built in, and BD-J menus are not supported.
- **Hardware & OS Dependencies**: HDR / Dolby Vision output, USB DAC bit-perfect audio preference, external optical drive / capture card power and protocol support, variable-speed playback, and high-resolution / high-frame-rate performance depend on the device SoC, GPU, drivers, Android version, and storage or network speed. Full-frame-rate playback is not promised on every device.

Scopes, difference views, and display adjustments are intended to assist review and do not by themselves verify physical screen calibration. Available advanced processing features vary depending on the format and active playback path.

## Origin

AutoPlay originally started as a quick-preview window inside AutoCard's media browser, and later grew into a standalone player driven by both on-set work and everyday media needs. AutoPlay Mobile brings this toolkit to phones and tablets — whether reviewing clips on set, listening to music on a commute, or connecting to your home AutoLibrary server, everything works in the same familiar way.

[Early development notes & visual showcase (Chinese) →](https://www.bilibili.com/opus/1261109162464509972)

## Language & License

Multiple languages are built in and can be switched under *Settings > Language*. Custom UI and lyrics fonts can also be set in Settings.

This software is **free to use under a proprietary license; source code is not publicly available**. Please refer to [`LICENSE`](LICENSE) for usage and redistribution restrictions. Third-party component notices can be found on the in-app "About" page; corresponding source archives for bundled LGPL shared components (FFmpeg 9.0.2, etc.) are provided alongside releases at [Mobile FFmpeg](https://github.com/hehedi/AutoPlay/tree/main/AutoPlay-Android-FFmpeg-LGPL-sources), with no GPL components included.

Copyright © 2026 **hehedi**. All Rights Reserved.
