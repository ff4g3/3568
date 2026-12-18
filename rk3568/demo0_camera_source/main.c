/*
 * demo0_camera  学习顺序：先读最下面的 main()，再看两个线程函数。
 *
 * make 保留纯 C 练习；CMake 构建时增加 Qt 窗口。两个目标共用同一套采集与推流代码。
 *
 * 视频数据流：
 *   V4L2 采集 -> appsrc -> tee -> queue -> H.264 编码 -> RTSP 服务器
 *                              -> queue -> 缩放和转色 -> appsink -> Qt 视频区域
 *   gst_bus_thread 只监听管线消息，不接收图像，也不负责逐帧转发。
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef WITH_QT
#include "qt/qt_ui.h"
#endif

#include <errno.h>
#include <time.h>
#include <linux/videodev2.h>

#include "camera/capture.h"
#include "gs_rtsp/gs_rtsp.h"

/* Ctrl+C 的处理函数只记录信号。线程之间用原子变量传递停止请求。 */
static volatile sig_atomic_t interrupted = 0;
static atomic_bool stop = false;
static bool use_pipeline;  /* 主线程在创建线程前确定，运行中保持不变 */

static void on_signal(int sig)
{
    (void)sig;
    interrupted = 1;
}

/* Qt 定时器和终端模式共用这个判断。Qt 端不需要直接访问 C 的原子变量。 */
int demo_should_stop(void)
{
    return interrupted || atomic_load(&stop);
}

/* 工作线程 1：只有采集线程执行运行中的 DQBUF 和 QBUF。 */
static void *capture_thread(void *arg)
{
    int *failed = arg;  /* 指向 main 中的 capture_failed，join 后主线程再读 */
    unsigned count = 0;
    puts("[capture] 采集线程已启动");

    /* 第 9 步：开流。初始化阶段的首次入队已在 capture_prepare 中完成。 */
    if (capture_start() < 0) {
        *failed = 1;
        atomic_store(&stop, true);
        return NULL;
    }

    while (!atomic_load(&stop)) {
#if CAPTURE_EXPORT_DMABUF
        /* 第 12 步的延迟归还。即使摄像头暂时没有新帧，也要定期取通知。
         * 不能在编码器刚收到帧时就归还，否则摄像头会覆盖仍在读取的图像。 */
        unsigned index;
        while (gs_rtsp_take_released(&index)) {
            if (capture_queue(index) < 0) {
                *failed = 1;
                break;
            }
        }
        if (*failed)
            break;
#endif

        /* 第 10 步：普通模式最多等 500 ms。共享内存时缩短等待，及时归还。 */
        int ready = capture_wait(CAPTURE_EXPORT_DMABUF && use_pipeline ? 20 : 500);
        if (ready == 0)
            continue;
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            perror("capture_wait");
            *failed = 1;
            break;
        }

        /* 第 11 步：取出图像。没有成功 DQBUF 就不能 QBUF。 */
        CaptureFrame frame = { .dma_fd = -1 };
        if (capture_dequeue(&frame) < 0) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            perror("capture_dequeue");
            *failed = 1;
            break;
        }

        int action = GS_RTSP_RELEASE;
        if (!(frame.flags & V4L2_BUF_FLAG_ERROR) && frame.length > 0) {
            ++count;
            if (count == 1 || count % 30 == 0) {
                printf("采集数量=%u 帧序号=%u 缓冲区编号=%u 分辨率=%ux%u "
                       "有效长度=%zu dma_fd=%d\n",
                       count, frame.sequence, frame.index, frame.width,
                       frame.height, frame.length, frame.dma_fd);
            }

            /* 送帧只需传结构体地址。推流出错时停止采集，统一释放。 */
            if (use_pipeline) {
                action = gs_rtsp_push(&frame);
                if (action == GS_RTSP_ERROR) {
                    *failed = 1;
                    break;
                }
            }
        }

        /* 第 12 步：复制完成、坏帧、跳帧都立即归还。HELD 等回调通知。 */
        if (action == GS_RTSP_RELEASE && capture_queue(frame.index) < 0) {
            *failed = 1;
            break;
        }
    }

    /* 第 13 步：先停止写入，主线程关闭管线后才能释放映射和 fd。 */
    if (capture_stop() < 0) {
        perror("capture_stop");
        *failed = 1;
    }
    if (*failed)
        atomic_store(&stop, true);

    puts("[capture] 采集线程已退出");
    return NULL;
}

/* 工作线程 2：带超时监听 GStreamer 总线。收到异常时通知整个程序退出。 */
static void *gst_bus_thread(void *arg)
{
    int *failed = arg;
    puts("[gst] GStreamer 消息线程已启动");
    while (!atomic_load(&stop)) {
        if (gs_rtsp_poll(100) < 0) {
            *failed = 1;
            atomic_store(&stop, true);
            break;
        }
    }
    puts("[gst] GStreamer 消息线程已退出");
    return NULL;
}

int main(int argc, char *argv[])
{
    pthread_t capture_tid, bus_tid;
    int rc;
    int result = 0;
    int capture_failed = 0, bus_failed = 0;
    bool bus_created = false;

    /* 1. 注册停止信号。终端按 Ctrl+C，或从其他终端发送 SIGTERM。 */
    if (signal(SIGINT, on_signal) == SIG_ERR ||
        signal(SIGTERM, on_signal) == SIG_ERR) {
        perror("signal");
        return 1;
    }

    /* 2. 初始化摄像头，完成第 1～8 步。失败时也要清理已申请的资源。 */
    if (capture_prepare() < 0) {
        fprintf(stderr, "摄像头初始化失败\n");
        result = 1;
        goto cleanup;
    }

    /* 3. 环境变量优先，未设置时读取头文件中的默认地址。
     * 首帧到达后才设置 appsrc 的实际分辨率，无需重复打开摄像头。 */
    const char *url = getenv("CAMERA_RTSP_URL");
    if (!url)
        url = GS_RTSP_URL;
#ifdef WITH_QT
    /* 即使未设置推流地址，Qt 本地显示也要启动 GStreamer 管线。 */
    use_pipeline = true;
#else
    use_pipeline = url[0] != 0;
#endif
    if (use_pipeline) {
        if (gs_rtsp_start(url) < 0) {
            fprintf(stderr, "GStreamer 管线初始化失败\n");
            result = 1;
            goto cleanup;
        }

        /* 4. 有管线才需要总线线程。pthread_create 直接返回错误码。 */
        rc = pthread_create(&bus_tid, NULL, gst_bus_thread, &bus_failed);
        if (rc != 0) {
            fprintf(stderr, "创建消息线程失败：%s\n", strerror(rc));
            result = 1;
            goto cleanup;
        }
        bus_created = true;
    } else {
        puts("[main] 只采集，不推流。设置 CAMERA_RTSP_URL 后启用 RTSP。");
    }

    /* 5. 把错误状态的地址传给采集线程，线程内通过 *failed 写入。 */
    rc = pthread_create(&capture_tid, NULL, capture_thread, &capture_failed);
    if (rc != 0) {
        fprintf(stderr, "创建采集线程失败：%s\n", strerror(rc));
        result = 1;
        atomic_store(&stop, true);
        goto join_bus;
    }

    /* 6. 两种构建只有此处的等待方式不同，线程创建和回收完全共用。 */
#ifdef WITH_QT
    /* 直接调用 C++ 入口，不另开 GUI 线程。关窗后返回，继续执行第 7 步。 */
    result = qt_run(argc, argv);
#else
    puts("[main] 采集程序运行中。按 Ctrl+C 退出，--test 模式约 2 秒退出。");
    if (argc == 2 && strcmp(argv[1], "--test") == 0) {
        sleep(2);
    } else {
        while (!demo_should_stop())
            sleep(1);
    }
#endif

    /* 7. 停止并回收线程。先通知，再 join；join 本身不会让线程停止。 */
    atomic_store(&stop, true);
    rc = pthread_join(capture_tid, NULL);
    if (rc != 0) {
        fprintf(stderr, "回收采集线程失败：%s\n", strerror(rc));
        return 1;  /* 无法确认线程退出，不能在它运行时手动销毁共享对象 */
    }
    if (capture_failed)
        result = 1;

join_bus:
    if (bus_created) {
        rc = pthread_join(bus_tid, NULL);
        if (rc != 0) {
            fprintf(stderr, "回收消息线程失败：%s\n", strerror(rc));
            return 1;
        }
        if (bus_failed)
            result = 1;
    }

cleanup:
    /* 8. 先释放管线持有的图像，再解除摄像头映射，关闭 DMA-BUF 和设备。 */
    if (use_pipeline && gs_rtsp_stop() < 0)
        result = 1;
    if (capture_cleanup() < 0) {
        perror("capture_cleanup");
        result = 1;
    }
    printf("[main] 主程序退出，返回值 %d\n", result);
    return result;
}
