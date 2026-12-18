# demo0_camera

终端版和 Qt 版都在 Linux 开发板上运行，使用同一个 C 入口。先看 [main.c](main.c) 的 main 和 capture_thread，再按步骤阅读 [采集模块](camera/capture.c) 和 [发布模块](gs_rtsp/gs_rtsp.c)。Qt 版通过 [显示模块](dispaly/display.c) 直接预览本地画面，可同时推流。

## 第一次使用

1. 板子上确认 ISP 输出节点支持连续 NV12，必要时修改 [capture.h](camera/capture.h) 的 CAPTURE_DEVICE。默认请求 /dev/video0、1280×720、4 块缓冲区。
2. 把整个 demo0_camera 目录复制到开发板家目录。以下命令在板子 Ubuntu 终端执行。

```bash
sudo apt update
sudo apt install build-essential pkg-config v4l-utils libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
    gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
    gstreamer1.0-plugins-bad gstreamer1.0-rtsp
v4l2-ctl --list-devices
v4l2-ctl -d /dev/video0 --list-formats-ext
cd ~/demo0_camera
make
./demo0_camera --test
```

终端版不设置 CAMERA_RTSP_URL 时，默认仅采集。--test 约两秒后请求退出。应看到实际格式及帧序号增加，仅看到线程启动或退出信息不能证明已拿到图像。

## 推流到电脑上的 MediaMTX

1. Windows 双击之前工程里的 `camera_gs_rtsp/windows/start-mediamtx-rtsp.cmd`，保持窗口打开。它使用 TCP 8554 和路径 camera01。用 ipconfig 查看与板子同一网络的电脑 IPv4，确认防火墙允许板子连接该端口。
2. 板子上检查插件，优先使用开发板镜像自带的 mpph264enc。若该插件缺失，程序尝试 x264enc，可通过 sudo apt install gstreamer1.0-plugins-ugly 安装。若已有 MPP 插件但硬件初始化失败，可以用 CAMERA_ENCODER=x264enc 指定软件编码测试。
3. 下面的 IP 是示例。用电脑的实际地址替换它，推流期间不要关闭板端程序。

```bash
for e in appsrc h264parse rtph264pay rtspclientsink mpph264enc; do
    gst-inspect-1.0 "$e" >/dev/null || echo "缺少 $e"
done
cd ~/demo0_camera
export CAMERA_RTSP_URL='rtsp://192.168.1.20:8554/camera01'
./demo0_camera
```

4. MediaMTX 日志显示正在发布 camera01 时，同一台电脑的 VLC 打开网络串流 `rtsp://127.0.0.1:8554/camera01`。其他设备用电脑的局域网 IP。板端按 Ctrl+C 退出。网络出错后会停止程序，排除原因再启动。可用 `unset CAMERA_RTSP_URL` 恢复只采集。

## 配置和缓冲区归还

- [gs_rtsp.h](gs_rtsp/gs_rtsp.h) 集中配置默认地址、帧率、码率、关键帧间隔和延迟。环境变量覆盖默认地址。宽高从第一帧取得。帧率默认声明 30 FPS，摄像头实际帧率需自行核对，改变这个值不会设置传感器帧率。
- 默认按行复制 NV12，送帧结束后立即归还 V4L2 缓冲区。网络积压时允许丢帧以限制延迟。
- 测试 DMA-BUF 时，在 capture.h 将 CAPTURE_EXPORT_DMABUF 设为 1 后重新构建。命令行临时测试也可执行 `make clean && make CPPFLAGS=-DCAPTURE_EXPORT_DMABUF=1`，恢复默认时用 `make clean && make`。驱动必须支持 EXPBUF。
- 当 fd 和布局符合要求时，模块给 GStreamer 传递复制的 fd，原 fd 仍由摄像头管理。最后一个内存引用释放后，回调只通知编号，由采集线程重新入队。含额外偏移或不匹配的行步长时使用复制路径。编码器是否内部复制取决于板端插件。
- 线程协作顺序为 main 准备设备和管线，capture_thread 送帧，gst_bus_thread 监听错误。主线程等工作线程退出，再依次关闭 GStreamer 和摄像头。终端版没有推流地址时不创建消息线程。Qt 版始终需要总线线程。

## 在 KICKPI K1 MINI 上运行 Qt 版

板子已有 Ubuntu 桌面，先在板上原生编译，直接利用板上的编译器和 Qt 库。这个流程不用选择开发板型号，也不用在板上安装 Qt Creator。

先完成上面的 GStreamer 依赖安装。请勿复制电脑端已有的 build 目录或 CMakeCache.txt。打开 **板子触摸屏上的 Ubuntu 桌面终端** 执行下面的命令。已有依赖可跳过前两行。

```bash
sudo apt update
sudo apt install build-essential cmake qtbase5-dev
cd ~/demo0_camera
uname -m
qmake -v
cmake -S . -B build-qt
cmake --build build-qt -j2
for e in appsink videoconvert videoscale; do
    gst-inspect-1.0 "$e" >/dev/null || echo "缺少 $e"
done
CAMERA_RTSP_URL='' ./build-qt/demo0_qt --fullscreen
```

先看屏幕上方是否出现视频。点击退出程序或按 Ctrl+C 后，再用下面的命令同时推流。先启动电脑上的 MediaMTX，将示例 IP 换成电脑的实际 IPv4。

```bash
CAMERA_RTSP_URL='rtsp://192.168.1.20:8554/camera01' ./build-qt/demo0_qt --fullscreen
```

两条分支共用一条管线，推流发生致命错误时预览也会退出。单独预览无需服务器或 VLC。加 --test 约两秒后自动关窗。

如果提示无法连接显示器，在板端桌面终端检查 `echo "$DISPLAY $WAYLAND_DISPLAY"`。普通 SSH 终端可以编译，但通常没有本地桌面会话。仅做无屏测试可执行 `QT_QPA_PLATFORM=offscreen ./build-qt/demo0_qt --test`，需要 Qt 安装了 offscreen 插件。

## Qt Creator 没有 K1 MINI 选项怎么办

- **只想画界面**。在 Windows 的 Qt Designer 里直接打开 [qt/mainwindow.ui](qt/mainwindow.ui)，使用“窗体 → 预览”。不需要选板卡。这里只预览布局，退出按钮的 C++ 逻辑在编译运行后生效。
- **在板子上用 Qt Creator**。直接打开项目根目录的 [CMakeLists.txt](CMakeLists.txt)，选择本机 Desktop Kit。若列表为空，在“工具 → 选项”或“首选项 → Kits”下检查 Qt Versions、Compilers 和 CMake。板端执行 `which qmake gcc g++ cmake` 查看路径，Qt Versions 可手动添加本机 qmake。不要把 Windows 版 qmake 填到板端。
- **在 Windows 上预览**。使用 Qt Designer 打开 .ui 文件。完整工程依赖 Linux V4L2，普通 Windows MinGW 无法直接编译。
- **电脑编译、板上运行**。这是交叉编译。需要与板端架构和 Ubuntu 镜像匹配的交叉工具链、目标 Qt 和系统头文件与库（sysroot）。Qt Creator 中的 Generic Linux Device 用于 SSH 连接和部署，仅添加设备无法生成 ARM64 程序。现阶段建议先用板端命令编译。

参考 [K1 MINI 板卡说明](https://doc.kickpi.com/products/beginner_guide/kickpi_k1mini/)、[注册 Qt 版本](https://doc.qt.io/qtcreator/creator-project-qmake.html) 和 [连接远程 Linux 设备](https://doc.qt.io/qtcreator/creator-how-to-connect-remote-linux.html)。

## Qt 如何共用 C 的 main

1. CMake 定义 WITH_QT。main.c 第 6 步在主线程调用 qt_run(argc, argv)。
2. [qt/qt_ui.h](qt/qt_ui.h) 声明 C 和 C++ 互相调用的两个函数。只有 C++ 编译器看到 extern "C"。
3. [qt/qt_ui.cpp](qt/qt_ui.cpp) 创建 QApplication 和窗口，读取 .ui 布局，连接退出按钮。构建时会自动生成 ui_mainwindow.h，不用手写。
4. Qt 定时器每 100 毫秒检查 demo_should_stop()。关窗后 app.exec() 返回，回到 main.c 第 7、8 步。

5. 另一个定时器每 33 毫秒调用 display_read，从 appsink 非阻塞地取最新一帧。预览队列满时丢掉旧帧。Qt 主线程更新 videoArea。
6. [display.h](dispaly/display.h) 设置预览尺寸和刷新间隔。720×1280 竖屏使用 720×405 视频区，修改区域高度时同步调整 mainwindow.ui 中 videoArea 的最小和最大高度。编码仍使用原始采集尺寸。
7. 本地分支将 NV12 转为 RGB 后缩放，逐行复制到 QImage。即使开启 DMA-BUF，当前显示仍有 CPU 复制。

参考 [GStreamer tee](https://gstreamer.freedesktop.org/documentation/coreelements/tee.html) 和 [Qt 主线程与 GUI](https://doc.qt.io/qt-6/threads-qobject.html)。



//上版
//上版前先打开运行 D:\桌面文件存放\rk3568\camera_gs_rtsp\windows\start-mediamtx-rtsp
再运行
cd /root/lhy_demo/demo0_camera
DISPLAY=:0 QT_XCB_GL_INTEGRATION=none CAMERA_RTSP_URL='rtsp://192.168.186.143:8554/camera01' ./build-kickpi/demo0_qt --fullscreen
//电脑打开VLC Ctrl+N 输入 rtsp://127.0.0.1:8554/camera01
