# RK3568 V4L2 采集与 GStreamer 转 JPEG 学习笔记

**实验日期** 2026-12-03  
**源码目录** `D:\桌面文件存放\rk3568\camera_dispaly_capture`  
**实验结果** 在 RK3568 上用 V4L2 采集原始帧，经过 GStreamer 转成 JPEG，再在 Windows 电脑上查看。

这个实验的核心是跟踪一帧像素的去向。摄像头产生图像，驱动把处理好的像素写进帧缓冲区，C 程序把缓冲区中的有效字节保存到磁盘，GStreamer 根据像素格式和分辨率重新解释这些字节并编码为 JPEG。理解这条路径后，遇到采不到帧、花屏、偏色或看不到照片时，就知道该查哪一层。

## 1. 从镜头到电脑，一帧经过哪些地方

```text
镜头 → 图像传感器 → MIPI CSI-2 → RK3568 的摄像头接收链路和 ISP
                                             ↓
                                    帧缓冲区（内存）
                                             ↓ /dev/video0
                              v4l2_min.c：mmap 取帧并保存 .yuv
                                             ↓ 采够帧后关闭设备
                  gst_convert.c：读取 .yuv → 调亮度和对比度 → 编码 .jpg
                                             ↓ 通过 SSH 浏览或复制
                                    Windows 查看 JPEG
```

镜头把光投到传感器上，传感器完成曝光和数字化。常见的 Bayer 传感器会把原始采样数据送进 MIPI CSI-2 接收端，再交给 ISP 做去马赛克、白平衡和颜色处理等操作。在之前的板端日志里，`/dev/video0` 对应 `rkisp_mainpath`，因此本实验是在 Linux 里打开 ISP 输出节点，读取已经可以用 `NV12` 等格式描述的图像。应用层借助 V4L2 接口和内核驱动交互，硬件传输、传感器配置和采集队列由驱动协调。改 `VIDIOC_S_FMT` 请求的是该节点的输出尺寸，传感器模式、裁剪或缩放的具体配置取决于底层媒体链路。[KICKPI K1 MINI 文档](https://doc.kickpi.cn/Products/Beginner-Guide/KICKPI-K1MINI/) · [Linux V4L2 格式协商](https://docs.kernel.org/userspace-api/media/v4l/vidioc-g-fmt.html)

| 文件 | 在实验中的职责 |
| --- | --- |
| [v4l2_min.c](../camera_dispaly_capture/v4l2_min.c) | 打开设备、配置尺寸、管理缓冲区、保存原始帧，最后把转换参数交给下一模块 |
| [gst_convert.h](../camera_dispaly_capture/gst_convert.h) | 定义目录、实际宽高、像素格式、帧率和编码参数等模块接口 |
| [gst_convert.c](../camera_dispaly_capture/gst_convert.c) | 拼装并执行 `gst-launch-1.0` 命令，转换成功后可清理 `.yuv` |
| [Makefile](../camera_dispaly_capture/Makefile) | 把两个 `.c` 编译成 `v4l2_min`，默认运行节点为 `/dev/video0` |

## 2. V4L2 如何把一帧交给 C 程序

`open()` 返回的 `fd` 代表一个已打开的设备会话。`ioctl(fd, 命令, 参数)` 是应用向驱动发控制请求的入口。下面这张表可以搭配 `v4l2_min.c` 的 `main()`、`give_buffer_back()` 和 `get_ready_frame()` 对照着读。[Linux V4L2 MMAP 流式采集](https://docs.kernel.org/userspace-api/media/v4l/mmap.html) · [Linux V4L2 缓冲区](https://docs.kernel.org/userspace-api/media/v4l/buffer.html)

| 顺序 | 代码做的事 | 理解方式 |
| --- | --- | --- |
| `open` → `VIDIOC_QUERYCAP` | 打开 `/dev/video0`，判断单平面或多平面采集接口 | 后续 `v4l2_format` 和 `v4l2_buffer` 要按同一接口填写 |
| `VIDIOC_G_FMT` → `VIDIOC_S_FMT` | 读取原格式，保留当前像素格式并请求 `1280×720` | 驱动可以调整请求。代码成功后再读 `G_FMT`，用实际宽高、像素格式、每行字节数和内存平面数 |
| `VIDIOC_REQBUFS` | 用 `V4L2_MEMORY_MMAP` 向驱动请求 4 块缓冲区 | 4 是请求值。`buffer_request.count` 是驱动返回的数量 |
| `VIDIOC_QUERYBUF` → `mmap` | 取每块缓冲区的映射偏移和长度，把它映射到进程 | `frame_memory[i]` 就是第 `i` 块缓冲区的用户态访问地址 |
| `VIDIOC_QBUF` → `VIDIOC_STREAMON` | 把缓冲区交给驱动，启动采集 | 驱动从已入队的缓冲区中取一块填像素 |
| `poll` → `VIDIOC_DQBUF` | 等待出帧，从完成队列取回对应的缓冲区 | `buffer.index` 告诉你是哪一块，`bytesused` 说明这一帧使用了多少字节 |
| `fwrite` → `VIDIOC_QBUF` | 把像素写成 `.yuv`，再把缓冲区还给驱动 | 写文件期间该缓冲区由应用持有。归还以后驱动可以覆盖它 |
| `VIDIOC_STREAMOFF` → `munmap` → `close` | 停流、解除映射、关闭设备 | 接下来用磁盘文件做 JPEG 转换，设备可以释放 |

缓冲区的使用权会在应用和驱动之间反复交接。同一块缓冲区在不同时间会装不同帧，**`buffer.index` 是缓冲区编号，`frame_count` 是应用统计的帧序号**。如果在 `QBUF` 后继续用此前拿到的指针读图，驱动可能已经开始写下一帧。如果始终不归还，几块缓冲区用尽后采集就会停住。`mmap` 省掉了采集接口额外复制像素的一步，这个工程随后仍要把像素写盘、从磁盘读回并编码。

`poll()` 的 `1000` 表示一次最多等待约 1 秒。当前循环超时后会继续等，因而设备一直没有帧时也会反复等待。代码尝试通过 `VIDIOC_G_PARM` 获取帧周期，再换算为整数帧率。读取失败或结果为零时使用 `30`，这个值会传给 GStreamer 的文件序列 caps，实测出帧速率要根据采集时间戳另行计算。

## 3. NV12、多平面接口和文件大小

以紧密排列的 `1280×720 NV12` 为例，前面是每像素一个 Y 字节，记录亮度。后面是交错的 `U,V`，每个 `2×2` 像素区块共享一组色度。所以一帧有 `1280×720` 字节的 Y 和 `1280×720÷2` 字节的 UV，共 **1,382,400 字节**。`NV21` 把色度顺序换成 `V,U`，两者写错通常会明显偏色。`UYVY` 则是打包的 4:2:2，每两个像素按 `U Y0 V Y1` 排列，紧密排列时是每像素 2 字节。[Linux 半平面 YUV 格式](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-yuv-planar.html) · [Linux 打包 YUV 格式](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-packed-yuv.html)

**V4L2 多平面 API 描述的是独立的内存平面。** `NV12` 的 Y 区和 UV 区可以连续存放在一个内存平面里，所以 `VIDEO_CAPTURE_MPLANE` 配 `num_planes=1` 很正常。当前代码的多平面分支只映射和保存 `plane_list[0]`，对应这种布局。若换成把 Y 和 UV 放在独立内存平面中的 `NV12M`，就要分别映射并处理两块数据。[Linux 多平面格式结构](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-v4l2-mplane.html)

排查时把三个数字分开看：**宽度**以像素计，**`bytesperline`** 是相邻行起点之间的字节数，**`bytesused`** 是当前缓冲区报告的使用量。驱动可能为了对齐给每行增加填充。多平面 API 还允许 `data_offset`，有效像素从这个偏移开始，长度为 `bytesused - data_offset`。当前代码打印了行跨度，但从映射起点直接写 `bytesused`，转换阶段也只传了宽高和格式。碰到花屏或斜纹时，先核对 `data_offset` 和行跨度，再考虑按正确布局逐行保存或向 GStreamer 显式传递布局。[Linux V4L2 缓冲区字段](https://docs.kernel.org/userspace-api/media/v4l/buffer.html)

## 4. GStreamer 怎么把原始字节变成 JPEG

采集结束后，`main()` 填写 `gst_convert_options`。例如一帧实际是 `1280×720 NV12`，原始文件名会像 `raw_00001_1280x720_nv12.yuv`。采集模块把宽高和格式另行传给转换模块，转换模块用这组参数同时拼出文件名模板和 caps，二者需要一致。[转换函数](../camera_dispaly_capture/gst_convert.c)

```text
multifilesrc → videoconvert → videobalance → jpegenc → multifilesink
```

1. `multifilesrc` 从序号 `1` 开始读取 `raw_%05d_...yuv`，每个文件成为一个输入缓冲。`%05d` 把序号补成 `00001`，C 的 `snprintf` 格式串里写成 `%%05d` 才会输出这个占位符。
2. `caps="video/x-raw,format=NV12,width=1280,height=720,framerate=30/1"` 给原始字节附上解释规则。`.yuv` 文件本身没有尺寸和像素格式的头部。`videoconvert` 根据上下游协商的格式完成需要的像素或颜色空间转换。
3. `videobalance` 调整采集之后的像素。源码默认亮度 `0.30`、对比度 `1.20`，原始值分别是 `0.0` 和 `1.0`。光线不足时可以看看补光或调整曝光前后的原始画面，再对比软件提亮的效果。
4. `jpegenc quality=75` 把每个视频帧独立编码成 JPEG，`multifilesink` 输出 `jpg_00001.jpg` 等文件。`max-files=10` 限制本次管线跟踪的输出文件数量，目录里以前留下的文件需要单独留意。正常执行转换并成功返回后，代码会清理该输出目录里的 `raw_*.yuv`。[GStreamer multifilesrc](https://gstreamer.freedesktop.org/documentation/multifile/multifilesrc.html) · [videobalance](https://gstreamer.freedesktop.org/documentation/videofilter/videobalance.html) · [jpegenc](https://gstreamer.freedesktop.org/documentation/jpeg/jpegenc.html) · [multifilesink](https://gstreamer.freedesktop.org/documentation/multifile/multifilesink.html)

常见 JPEG 压缩会把每个分量切成 `8×8` 块，经离散余弦变换（DCT）把像素值表示成不同频率的系数，然后做量化和熵编码。量化取整会损失部分细节，比如文字边缘的高频成分。提高 `quality` 通常能保留更多细节并增大文件，输出的宽高仍由输入帧决定。电脑打开 JPEG 时会解码像素并转换成显示所需的颜色格式。[JPEG 1 标准简介](https://jpeg.org/jpeg/) · [JPEG 编解码原理](https://jpeg.org/downloads/jpegxt/IEEE_MM-preprint-AA-TE.pdf#page=2)

`gst_convert.c` 通过 `system()` 启动命令行里的 `gst-launch-1.0`。因此 `make` 编译时只编译这两个 C 文件，板上运行 JPEG 转换时才需要 GStreamer 工具和对应插件。控制台打印的完整管线也可以单独拿出来调试。

## 5. 跟着源码做一次复盘

在板子的源码目录运行下面两组命令。两次使用不同的新目录，可以直接比对原始帧和 JPEG，也能避开复用目录时残留的旧编号文件。

```bash
make
./v4l2_min -n /dev/video0 study_raw_01 5
ls -lh study_raw_01/

./v4l2_min /dev/video0 study_jpg_01 5
ls -lh study_jpg_01/
file study_jpg_01/jpg_00001.jpg
```

第一组的 `-n` 会采集并保留 `.yuv`，同时打印转换命令。把终端显示的格式、尺寸、每行字节数和文件大小记下来，与第 3 节的理论值比较。第二组检查是否得到预期的 5 张 JPEG，并用 `file` 核对第一张图的尺寸。普通运行的默认目录是 `photos`，默认帧数是 `5`，都可以通过命令行覆盖。

在电脑上可以通过 VS Code Remote SSH 打开远端 JPEG 预览，也可以用项目旁的 `pull-photos.ps1` 下载。使用下载脚本时，让 `-RemotePath` 指向板上实际生成 JPEG 的绝对目录。两种方式显示的都是已经编码完成的照片。主程序在关闭摄像头之后才调用转换函数，因此这条链路的延迟包括取帧、写盘、读盘、编码和传输。要做实时显示，可以让采集端把帧直接交给内存里的处理管线，例如通过 GStreamer `appsrc` 送入应用自己的显示或网络输出分支。若下游异步消费 mmap 缓冲区，要等它用完再归还，或者提前复制到由应用管理的缓冲区。[下载脚本](../pull-photos.ps1) · [GStreamer appsrc](https://gstreamer.freedesktop.org/documentation/app/appsrc.html)

## 6. 读源码时值得留意的几个边界

| 现象或场景 | 对照代码检查 |
| --- | --- |
| 把节点换了，`G_FMT` 或 `STREAMON` 报错 | 当前用 `capabilities` 判断接口。如果 `V4L2_CAP_DEVICE_CAPS` 存在，应查看 `device_caps` 来判断已打开节点的具体能力，再核对采集类型和流式 I/O 支持。 [Linux QUERYCAP](https://docs.kernel.org/userspace-api/media/v4l/vidioc-querycap.html) |
| 日志显示 `yuyv`，转换却无法协商 | 源码把 `V4L2_PIX_FMT_YUYV` 映射成了 GStreamer caps 的 `YUYV`。GStreamer 对这个 `Y0 U Y1 V` 布局使用 `YUY2`，文件名标签仍可写 `yuyv`。这是源码中条件触发的兼容性问题，使用 `NV12` 或 `UYVY` 的这次路径与它独立。 [GStreamer 视频格式](https://gstreamer.freedesktop.org/documentation/video/video-format.html) |
| 终端显示采了 N 帧，文件数比 N 少 | `frame_count` 在保存前递增，主循环没有检查 `save_raw_frame()` 与 `give_buffer_back()` 的返回值，保存函数也未检查 `fwrite()` 与 `fclose()` 的结果。实验验收时要核对实际文件数量和大小 |
| 复用输出目录时出现旧图或多转几帧 | 原始文件名从 `00001` 重新开始，`multifilesrc` 继续读取存在的连续编号，当前命令没有按本次帧数设置终止索引。特别是上次用了 `-n` 或转换失败后，优先用新目录跑对照实验 |
