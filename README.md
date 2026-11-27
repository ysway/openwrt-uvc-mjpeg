# OpenWrt UVC MJPEG

在 OpenWrt/Linux 用户态通过 USBFS 采集 USB 摄像头的原生 MJPEG。程序用 C 编写，静态链接，发布版使用 UPX 压缩。Linux 需要能访问 `/dev/bus/usb`。视频采集无需 `uvcvideo`、V4L2 或 `/dev/video*`，JPEG 帧直接输出。

加上 `--audio` 可用同一复合 USB 设备的 UAC1 麦克风。程序在用户态录取 16 位 PCM，并把 MJPEG 和 PCM 封装成一个 HTTP Matroska 流。音频无需 ALSA 设备或 `snd-usb-audio`。摄像头的音频接口若已绑定内核驱动，程序在采集期间接管接口，正常退出时恢复原绑定。HID 和串口接口照常工作。

## 下载和运行

从 [GitHub Releases](https://github.com/ysway/openwrt-uvc-mjpeg/releases) 下载对应架构的文件。可用路由器上的 `uname -m` 和软件包架构（`opkg print-architecture` 或 `apk --print-arch`）判断下载项。

以下以 ARM64 Cortex-A53 为例。将 `192.168.1.1` 换成路由器的 LAN 地址。

```sh
scp -O uvc-mjpeg-openwrt-aarch64_cortex-a53 root@192.168.1.1:/tmp/uvc-mjpeg
ssh root@192.168.1.1
chmod +x /tmp/uvc-mjpeg
/tmp/uvc-mjpeg --list
/tmp/uvc-mjpeg --check --audio
/tmp/uvc-mjpeg --audio --bind 192.168.1.1 --port 8080
```

| 路径 | 用法 |
| --- | --- |
| `/` | 浏览器预览 |
| `/stream.mjpg` | HTTP multipart MJPEG |
| `/snapshot.jpg` | 当前 JPEG |
| `/av.mkv` | 使用 VLC 或 FFplay 播放带声音的直播。用 `--audio` 开启 |

```sh
ffplay http://192.168.1.1:8080/av.mkv
```

默认监听 `127.0.0.1:8080`、分辨率为 640×480、帧率为 30。HTTP 无鉴权，可用 SSH 转发访问默认监听地址，例如 `ssh -N -L 8080:127.0.0.1:8080 root@192.168.1.1`。用 `--list` 查看摄像头提供的 MJPEG 模式。音频支持 USB Audio Class 1.0 Type I PCM16 麦克风。

## 按需采集与多个客户端

HTTP 服务启动时等待媒体请求。第一次请求 `/stream.mjpg`、`/snapshot.jpg` 或启用音频时的 `/av.mkv` 才打开 USB。并发的媒体请求共用一次采集和 JPEG 缓冲区，最后一个请求结束后释放 USB 和采集缓冲。摄像头暂时不可用时，媒体请求返回 HTTP 503，服务会在下一次请求时重新尝试。浏览器加载预览页后会另外请求 MJPEG。

启用 `--audio` 后，首个 `/av.mkv` 请求才启动麦克风，最后一个音视频请求结束后释放音频接口。麦克风启动失败时，音视频请求返回 HTTP 503，视频请求仍可正常工作。

用 `--max-clients N` 设置并发 HTTP 连接上限，默认 8，可设为 1 至 32。视频跳过未取走的旧帧，音频跳过应用队列内超过 150 毫秒的积压块。Linux 支持 `TCP_NOTSENT_LOWAT` 时，每条连接会把该阈值设为 32 KiB，以限制 TCP 尚未发出的积压。整帧持续 3 秒发不完时关闭该连接。HTTP 为每位观众单独发送数据，多位观众仍会叠加出口带宽。

## Docker 后台运行

下面使用支持按需采集的预览版镜像。把 `192.168.1.1` 替换为宿主机的 LAN 地址。默认选择第一台 UVC 摄像头，也可追加 `--device VID:PID` 指定设备。

```sh
docker run -d --name uvc-mjpeg --restart unless-stopped \
  --read-only --cap-drop ALL \
  --mount type=bind,src=/dev/bus/usb,dst=/dev/bus/usb,readonly \
  --device-cgroup-rule 'c 189:* rw' \
  --publish 192.168.1.1:18082:8080 \
  ghcr.io/ysway/openwrt-uvc-mjpeg:v0.1.3-rc.2 --bind 0.0.0.0 --audio
```

浏览器打开 `http://192.168.1.1:18082/` 可看画面。用 VLC 或 FFplay 打开 `http://192.168.1.1:18082/av.mkv` 可同时听麦克风。HTTP 无鉴权，可将发布地址绑定到 `127.0.0.1` 并通过 SSH 转发访问。

`docker logs uvc-mjpeg` 查看采集日志，`docker stop uvc-mjpeg` 停止采集。镜像平台见 [SDK 目标列表](scripts/targets.txt)，稳定版本同时发布到 GHCR 的 `latest` 标签。

## 构建

在 Linux 或 WSL 里使用 Docker。脚本参考了 [openwrt-aria2-next](https://github.com/ysway/openwrt-aria2-next) 的 OpenWrt SDK 容器和矩阵构建方式。GitHub Actions 按 [SDK 目标列表](scripts/targets.txt) 构建，检查 ELF 没有动态解释器或动态依赖，再使用 UPX 压缩并校验。推送版本标签后，工作流会发布二进制、SHA256SUMS 和对应源码包。

```sh
bash scripts/build.sh aarch64_cortex-a53
PACK_WITH_UPX=0 bash scripts/build.sh aarch64_cortex-a53 dist-unpacked
```

当前目标覆盖 ARM64 Cortex-A53、ARMv7 Cortex-A7、x86_64、i386、MIPS 大端、MIPS 小端和 RISC-V 64 位。二进制文件在 `dist/`。上面第二条命令生成解压版。

## 许可证和重新链接

本项目代码使用 MIT 许可。发布的静态二进制链接了 BSD 许可的 [libuvc](https://github.com/libuvc/libuvc/tree/v0.0.9) 和 LGPL-2.1-or-later 的 [libusb](https://github.com/libusb/libusb/tree/v1.0.29)。每个 Release 的 `*-source.tar.gz` 包含依赖源码、相应许可证和构建脚本。

要替换 libusb，解开 Release 的源码包和 `vendor/libusb-1.0.29.tar.bz2`，在解出的 libusb 目录修改所需源码，然后从项目根目录执行以下命令。

```sh
PACK_WITH_UPX=0 SOURCE_CACHE="$PWD/vendor" LIBUSB_SOURCE_DIR=/path/to/modified/libusb-1.0.29 \
  bash scripts/build.sh aarch64_cortex-a53 dist-relinked
```
