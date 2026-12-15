# USB UVC + UAC Host 示例

[English](README_EN.md) | 简体中文

源码路径：example/cherryusb/host/uvc_uac_host

## 概述
本示例演示如何基于 CherryUSB 实现 USB Host 端的 UVC 视频采集、UAC 音频采集和播放：

- UVC 视频流采集（YUYV/MJPEG）
- UAC 麦克风音频流采集
- 在 UAC 耳机上播放正弦测试音
- 通过 finsh 命令动态启动/停止视频与音频流
- 串口打印帧地址、帧长度以及视频帧率信息

默认启动后仅完成 USB Host 初始化与设备枚举，视频流与音频流通过命令触发。
本例程既支持同一设备的音视频联合测试，也支持视频与音频分开测试。

## 硬件要求
- 支持 USB Host 的 SiFli 开发板（例如 sf32lb52）
- 支持数据传输的 USB 线缆
- UVC 摄像头（用于视频测试）
- UAC 音频输入设备（用于音频测试，可与摄像头分开）
- UAC 1.0 耳机或带音频输出的 UAC 1.0 声卡（用于播放测试）
- 串口调试工具

## 用法

### 支持的开发板
此示例可在以下开发板上运行：
- sf32lb52-lcd_n16r8

### 编译和烧录
切换到例程 `project` 目录，运行 scons 命令执行编译：

> scons --board=sf32lb52-lcd_n16r8 -j8

切换到例程 `project/build_xx` 目录，运行 `uart_download.bat`，按提示选择端口进行下载：

> ./uart_download.bat

> Uart Download

> please input the serial port num:5

关于编译、下载的详细步骤，请参考[快速上手](quick_start)的相关介绍。

### 运行步骤
1. 将固件烧录到开发板并打开串口终端（波特率通常为 1000000）
2. 复位开发板，确认看到 `cherryusb host demo!`
3. 将 USB 设备连接到开发板 USB Host 接口并等待枚举完成：
	- 可选 A：带麦克风的 UVC 摄像头（联合测试）
	- 可选 B：普通 UVC 摄像头 + 独立 UAC 设备（分开测试）

4. 启动视频流：
	- `usbh_uvc_start yuyv`：启动 YUYV 视频流（320x240）
	- `usbh_uvc_start mjpeg`：启动 MJPEG 视频流（320x240）
	
5. 启动音频流：
	- `usbh_uac_start <freq>`：按采样率启动麦克风流（如 `usbh_uac_start 16000`）
	- `usbh_uac_volume <volume> <is_tx>`：设置音量（可选）

6. 停止时可分别执行：
	- `usbh_uac_stop`：停止麦克风流
	- `usbh_uvc_stop`：停止视频流

### 调试说明
- 视频线程会持续打印视频帧缓冲区地址与帧长度
- 音频线程会持续打印音频帧缓冲区地址与帧长度
- 帧率统计线程每 5 秒打印一次当前 `fps`

## 示例输出
示例运行成功时，串口可见如下日志（不同摄像头日志会有差异）：
```
cherryusb host demo!
...
msh />usbh_uvc_start mjpeg
frame buf:0x2006d5ac,frame len:6534
frame buf:0x200755ac,frame len:6408
...
fps:30
vc:300

msh />usbh_uac_start 16000
frame buf:0x2007d5ac,frame len:384
frame buf:0x2007d72c,frame len:384

msh />usbh_uac_stop
msh />usbh_uvc_stop
```

## 异常诊断
- 执行 `usbh_uvc_start` 无输出：请先确认摄像头已成功枚举并支持 UVC。
- 视频帧长度长期为 0：请尝试切换流格式（`yuyv`/`mjpeg`）或更换摄像头。
- 执行 `usbh_uac_start` 失败：请确认当前连接的是支持 UAC 输入的音频设备。
- 仅有视频无音频（或反之）：联合测试时请检查设备是否同时暴露 UVC 和 UAC 接口；分开测试时请分别确认对应设备已枚举成功。

如有问题，请在 GitHub 提交 [issue](https://github.com/OpenSiFli/SiFli-SDK/issues)。

## UAC 耳机播放

连接支持 UAC 1.0、16-bit PCM 输出的耳机或 USB 声卡。先运行 `usbh_uac_info` 检查输出流，再运行 `usbh_uac_spk_start <rate> <tone_hz> [duration_ms] [amp_pct]`。例如 `usbh_uac_spk_start 48000 1000 3000 50` 播放 3 秒、1 kHz 测试音。省略时长会持续播放，`tone_hz=0` 输出静音，软件幅度范围为 0 到 100。

`usbh_uac_spk_stop` 停止播放。`usbh_uac_spk_vol <0..100>` 设置设备硬件音量。若耳机不支持硬件音量控制，播放仍可通过 start 命令的 `amp_pct` 调节。

串口 `[spk]` 日志记录初始化、打开输出流、首帧入队、首个 ISO OUT 完成及停止统计。48 kHz 播放时观察 `complete` 是否接近每秒 1000 次。持续为零表示传输未推进。`pool_waits` 记录帧池暂时无空闲缓冲的次数，队列满时也会增长。失败时保留串口日志、`usbh_uac_info` 输出和耳机型号。先执行 stop，再拔除设备。

预编译流库要求保留每接口两个 alternate settings，含 alt 0。播放要求 1 ms 定长数据包，包长须等于每毫秒的 PCM 字节数。44.1 kHz、UAC 2.0 和需要异步反馈的设备不在本例程验证范围内。

验收顺序：无设备和纯麦克风设备时确认 start 明确失败；连接耳机并确认 `is_tx=1` 后播放 48 kHz/1 kHz 3 秒并实际监听；运行 `usbh_uac_spk_start 48000 0 3000` 确认通路打开但静音；重复 start/stop 10 次并检查无崩溃或持续欠载。硬件播放、音高测量及负向场景须在目标板和对应 USB 音频设备上实测。

## 参考文档
- [SiFli-SDK 快速入门](https://docs.sifli.com/projects/sdk/latest/sf32lb52x/quickstart/index.html)
- [SiFli-SDK 开发指南](https://docs.sifli.com/projects/sdk/latest/sf32lb52x/development/index.html)
- [CherryUSB 官方文档](https://cherryusb.readthedocs.io/)
