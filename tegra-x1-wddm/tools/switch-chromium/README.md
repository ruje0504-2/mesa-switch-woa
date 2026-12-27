# Switch Chromium ARM64

这是 Switch Windows on ARM 的独立浏览器，基于 Electron 45.4.1 和 Chromium 156。桌面入口直接打开带地址栏、标签页和书签的新标签页。这个包不含独立播放器，不修改系统音量、证书、显卡驱动或默认浏览器。

## 安装

1. 在已经安装匹配版 Tegra 显卡驱动和 NVDEC 固件的 Windows ARM64 设备上，下载 [Switch-Chromium-ARM64.zip](release/Switch-Chromium-ARM64.zip)，用 [SHA256SUMS](release/SHA256SUMS) 核对下载后解压。
2. 在解压目录的 PowerShell 中运行 `./Install.ps1 -DownloadRuntime`。已安装匹配运行时的设备会复用它。也可自行下载 [Electron 官方 ARM64 运行时](https://github.com/electron/electron/releases/tag/v45.4.1) 并运行 `./Install.ps1 -RuntimeZip .\electron-v45.4.1-win32-arm64.zip`。程序核对归档及可执行文件的 SHA-256。
3. 完全退出旧版后，打开桌面上的 **Switch Chromium**。书签和网页数据仍使用原有配置目录。安装程序会保留原版本目录，方便恢复。

## 确认硬解

在 B 站播放普通网页视频，实际绘制出解码帧后，地址栏会出现 **NVDEC**。标记消失时网页可能已经恢复软件解码。启动、跳转、切换视频或设备资源不足时可能先用软解。浏览器保留网页播放器的声音、进度和倍速控制，不替换网站的音频轨。

- 默认在 B 站和 YouTube 的顶层 HTTPS 页面优先请求 H.264。网站可能只为其他编码提供某些清晰度。如需网站原有格式列表，请取消菜单中的「新标签页优先 H.264 硬解」，在新标签页打开视频。
- 只处理独立、未加密的 H.264 8 位 4:2:0 逐行 fMP4 视频轨。没有固定分辨率列表，也不设置网站的画质 ID。实际可用尺寸由码流、驱动、缓冲区和设备内存决定。其他编码、加密内容、独立 Worker 中的媒体源和嵌入式播放器未接入硬解。
- WebGL 和 GPU 页面合成仍关闭。视频由隔离的原生解码进程处理。切换分段时重用兼容的硬件上下文。新格式、超时或错误会触发回退。
- 0.4.1 在跳转时清空旧帧，保留有上限的压缩分段缓存，从目标附近的独立分段重新开始解码。拖动时允许暂时回到网页视频轨，显示新位置的硬解帧后恢复标志。如果某个尺寸解码失败，本次媒体源会先跳过该尺寸，换到可用的清晰度时自动再试。
- Switch Lite 上的三条 B 站访客视频均为 360p。验收包括快进、回拖、跨缓存跳转和连续拖动。720p、480p 的切换另用 H.264 分段样片验证。样片在 360p、480p、720p 之间连续切换时保持硬解，拖动可短暂回退。详见 [实测记录](tests/acceptance.json)。
- **已知问题**　使用 0.1.0.164 驱动时，1080p 样片出现软解。一项独立的首帧提交测试返回 `0xC000009A`，驱动无法分配 NVDEC 会话工作区。切回 720p 后能恢复硬解。此次没有验证登录后的 B 站高清流或 YouTube。

## 实现与构建

参考 [Switchroot 的 Chromium Tegra 方案](https://github.com/theofficialgman/chromium-tegra-scripts/tree/2bfd5683a807bbba4a3bc19c753a5e4d55ddee89/chromium)。本实现复用同仓库的 DXVA 参数映射、WDDM 客户端和驱动已安装的固件。优先调用 D3D11VA。旧版显示驱动拒绝特殊尺寸纹理时，私有 FFmpeg 构建用专用 H.264 硬件后端提交给同一 Tegra KMD。后端逐帧核验同步点、宏块数、错误状态和 NV12 布局。网页端只显示通过检查的输出。

在 Mesa 工作树中的本目录构建。需要 Python 3、Node.js 及头文件、llvm-mingw ARM64 工具、GNU make 和已有 ARM64 tgd3d 构建生成的 WDK 头文件目录。样片测试另需支持 libx264 的本机 FFmpeg。

```sh
export MESA="$(cd ../../.. && pwd)"
export LLVM="/path/to/llvm-mingw/bin"
export HEADERS="/path/to/build-arm64/headers"
mkdir -p build
tar -xf vendor/ffmpeg-7.1.6.tar.xz -C build
export FF="$PWD/build/ffmpeg-7.1.6"
bash tools/ffmpeg.sh "$PWD/build/ff-arm64"
bash tools/module.sh "$PWD/build/ff-arm64"
node tests/browser.cjs
node tests/codec-choice.cjs
bash tools/generate-browser-test.sh "$PWD/build/vertical" 360x490
python3 tools/browser.py build/browser.zip
```

测试归档可加 `--fixture build/vertical`。将测试包解到独立空目录，并把该目录作为 Electron 的第一个参数，另加 `--switch-media-acceptance=trial-vertical`。测试会使用独立配置并在测试目录生成 result.json。正式包不包含测试网页和样片。

## 第三方代码

[FFmpeg 7.1.6 源码](vendor/ffmpeg-7.1.6.tar.xz) 的 SHA-256 为 `d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f`。原生模块静态链接 FFmpeg，遵循 [LGPL 2.1 或更高版本](FFmpeg-LICENSE.txt)。本目录提供重新编译和链接所需的代码及脚本。`tools/tegra-ffmpeg.py` 在构建目录生成修改版 H.264 硬件后端，保留原文件的许可和版权声明。Electron 及其许可文件由官方运行时单独提供。发布包不含固件或网页视频。
