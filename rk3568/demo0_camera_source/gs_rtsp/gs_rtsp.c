/*
 * RK3568 单路 RTSP 发布，配合 main.c 和 camera/capture.c 阅读。
 *
 * 主线程     第 1～3 步 创建管线，创建好之后才启动两个工作线程
 * 采集线程   第 4～7 步 首帧协商格式，送帧，归还用完的缓冲区
 * 消息线程   第 8 步    监听 GstBus，通知主线程退出
 * 主线程     第 9 步    等工作线程退出后结束推流，释放 GStreamer 资源
 *
 * 数据路径
 * V4L2 -> appsrc -> tee -> queue -> H.264 编码 -> h264parse -> rtspclientsink
 * Qt 版从 tee 分出独立的本地预览支路，即使未设置 RTSP 地址也能显示。
 */
#define _POSIX_C_SOURCE 200809L
#include "gs_rtsp.h"
#ifdef WITH_QT
#include "../dispaly/display.h"
#endif
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#if CAPTURE_EXPORT_DMABUF
#include <gst/allocators/gstdmabuf.h>
#endif

/* 只管理一条管线。source 由 pipeline 持有，bus 是单独取得的引用。
 * 工作线程运行期间，不可以在其他线程销毁或替换这些对象。 */
static GstElement *pipeline;
static GstElement *source;
static GstBus *bus;
static GstVideoInfo input;    /* GStreamer 的标准 NV12 布局 */
static gboolean playing;     /* 首帧设置 caps 后才切换到 PLAYING */
static gboolean bus_failed;  /* 消息线程写，主线程在 join 之后读 */

#if CAPTURE_EXPORT_DMABUF
static GstAllocator *allocator;
static GAsyncQueue *released; /* GStreamer 的释放通知 -> V4L2 采集线程 */
#endif

/* 第 1 步：创建一个元素并立即交给 pipeline 管理。
 * 缺插件时打印具体的名字，板子上可用 gst-inspect-1.0 元素名 检查。 */
static GstElement *add_element(const char *name)
{
    GstElement *element = gst_element_factory_make(name, NULL);
    if (!element) {
        g_printerr("[gst] 无法创建 %s，请检查插件是否已安装。\n", name);
        return NULL;
    }
    if (!gst_bin_add(GST_BIN(pipeline), element)) {
        gst_object_unref(element);
        return NULL;
    }
    return element;
}

/* 第 2 步：优先使用 RK3568 的 MPP 硬件编码器。
 * 没安装 MPP 插件时自动尝试 x264。也可以用 CAMERA_ENCODER 指定其一。 */
static GstElement *create_encoder(void)
{
    const char *name = g_getenv("CAMERA_ENCODER");
    if (!name || !*name) {
        GstElementFactory *mpp = gst_element_factory_find("mpph264enc");
        name = mpp ? "mpph264enc" : "x264enc";
        if (mpp)
            gst_object_unref(mpp);
    }

    if (!g_str_equal(name, "mpph264enc") && !g_str_equal(name, "x264enc")) {
        g_printerr("[gst] CAMERA_ENCODER 仅支持 mpph264enc 或 x264enc。\n");
        return NULL;
    }

    GstElement *encoder = add_element(name);
    if (!encoder)
        return NULL;

    if (g_str_equal(name, "mpph264enc")) {
        /* MPP 的 bps 单位是 bit/s。部分板卡插件使用不同的属性集合。 */
        GObjectClass *klass = G_OBJECT_GET_CLASS(encoder);
        if (g_object_class_find_property(klass, "bps"))
            g_object_set(encoder, "bps", (guint)GS_RTSP_BITRATE_KBPS * 1000, NULL);
        if (g_object_class_find_property(klass, "gop"))
            g_object_set(encoder, "gop", (gint)GS_RTSP_GOP, NULL);
    } else {
        /* x264 的 bitrate 单位是 kbit/s。减少编码缓存和 CPU 开销。 */
        g_object_set(encoder, "bitrate", (guint)GS_RTSP_BITRATE_KBPS,
                     "key-int-max", (guint)GS_RTSP_GOP, NULL);
        gst_util_set_object_arg(G_OBJECT(encoder), "tune", "zerolatency");
        gst_util_set_object_arg(G_OBJECT(encoder), "speed-preset", "ultrafast");
    }
    g_print("[gst] 编码器 %s，RTSP 通过 TCP 发布。\n", name);
    return encoder;
}

/* 仅在指定地址时添加网络分支。本地预览不需要编码器或 RTSP 插件。 */
static int attach_rtsp(GstElement *tee, const char *url)
{
    /* 地址由属性单独传入，不拼到管线字符串里，也不打印用户名和密码。 */
    GstUri *uri = gst_uri_from_string(url);
    gchar *path = uri ? gst_uri_get_path(uri) : NULL;
    gboolean valid = uri && gst_uri_get_host(uri) && *gst_uri_get_host(uri)
                     && path && path[0] == '/' && path[1] != '\0'
                     && (gst_uri_has_protocol(url, "rtsp") ||
                         gst_uri_has_protocol(url, "rtsps"));
    g_free(path);
    if (uri)
        gst_uri_unref(uri);
    if (!valid) {
        g_printerr("[gst] 地址格式应为 rtsp://电脑IP:8554/camera01\n");
        return -1;
    }

    GstElement *queue = add_element("queue");
    GstElement *encoder = create_encoder();
    GstElement *parser = add_element("h264parse");
    GstElement *sink = add_element("rtspclientsink");
    if (!queue || !encoder || !parser || !sink)
        return -1;

    /* 3.2 队列最多保留两帧，满时丢掉旧的原始帧，避免延迟一直增加。 */
    g_object_set(queue, "max-size-buffers", 2u, "max-size-bytes", 0u,
                 "max-size-time", (guint64)0, NULL);
    gst_util_set_object_arg(G_OBJECT(queue), "leaky", "downstream");

    /* 3.3 每个 IDR 重发 SPS/PPS。rtspclientsink 会自行选择 RTP 打包器。 */
    g_object_set(parser, "config-interval", -1, NULL);
    g_object_set(sink, "location", url, "latency", (guint)GS_RTSP_LATENCY_MS,
                 "tcp-timeout", (guint64)GS_RTSP_TIMEOUT_MS * 1000, NULL);
    gst_util_set_object_arg(G_OBJECT(sink), "protocols", "tcp");

    /* 3.4 约定每个输出缓冲区包含一个 H.264 访问单元。 */
    GstCaps *h264 = gst_caps_from_string("video/x-h264,stream-format=byte-stream,alignment=au");
    gboolean linked = gst_element_link_many(tee, queue, encoder, parser, NULL)
                      && gst_element_link_filtered(parser, sink, h264);
    gst_caps_unref(h264);
    if (!linked) {
        g_printerr("[gst] 管线连接失败，请检查编码器和 RTSP 插件。\n");
        return -1;
    }
    return 0;
}

/* 第 3 步：主线程准备管线。设备可能调整宽高，所以等第一帧再确定输入格式。 */
int gs_rtsp_start(const char *url)
{
    if (pipeline || !url || GS_RTSP_FPS <= 0)
        return -1;

#ifndef WITH_QT
    if (!*url)
        return -1;
#endif
    GError *error = NULL;
    if (!gst_init_check(NULL, NULL, &error)) {
        g_printerr("[gst] 初始化失败：%s\n", error ? error->message : "未知错误");
        g_clear_error(&error);
        return -1;
    }

    pipeline = gst_pipeline_new("camera-publish");
    if (!pipeline)
        return -1;

    source = add_element("appsrc");
    GstElement *tee = add_element("tee");
    if (!source || !tee || !gst_element_link(source, tee))
        goto fail;

    /* 3.1 实时源用管线时钟打时间戳。采集线程不能被慢网络无限阻塞。 */
    g_object_set(source, "is-live", TRUE, "format", GST_FORMAT_TIME,
                 "do-timestamp", TRUE, "block", FALSE, "emit-signals", FALSE,
                 "min-latency", (gint64)0, NULL);

    /* 共用一次采集。两条支路分别排队，显示缩放不会改变编码分辨率。 */
#ifdef WITH_QT
    if (display_attach(pipeline, tee) < 0)
        goto fail;
#endif
    if (*url && attach_rtsp(tee, url) < 0)
        goto fail;

    bus = gst_element_get_bus(pipeline);
    if (!bus)
        goto fail;

#if CAPTURE_EXPORT_DMABUF
    allocator = gst_dmabuf_allocator_new();
    released = g_async_queue_new();
    if (!allocator)
        goto fail;
#endif
    return 0;

fail:
    gs_rtsp_stop(); /* 中途失败也回收已经创建好的元素 */
    return -1;
}

/* 第 4 步：用第一帧实际宽高创建 caps，不直接使用 CAPTURE_WIDTH/HEIGHT。
 * CaptureFrame 尚未提供帧率，GS_RTSP_FPS 只声明名义帧率，不改变传感器。 */
static int start_with_frame(const CaptureFrame *frame)
{
    gst_video_info_init(&input);
    if (!gst_video_info_set_format(&input, GST_VIDEO_FORMAT_NV12,
                                   frame->width, frame->height))
        return -1;

    input.fps_n = GS_RTSP_FPS;
    input.fps_d = 1;
    GstCaps *caps = gst_video_info_to_caps(&input);
    if (!caps)
        return -1;
    gst_app_src_set_caps(GST_APP_SRC(source), caps);
    gst_caps_unref(caps);
    gst_app_src_set_max_bytes(GST_APP_SRC(source), (guint64)input.size * 2);

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        g_printerr("[gst] 进入 PLAYING 失败。\n");
        return -1;
    }
    playing = TRUE;
    g_print("[gst] NV12 %ux%u，采集步长 %u，声明帧率 %d，开始送帧。\n",
            frame->width, frame->height, frame->stride, GS_RTSP_FPS);
    return 0;
}

/* 第 5 步：MMAP 方式。把有效像素复制到 GStreamer 自己的内存中。
 * 连续 NV12 的 Y、UV 在 V4L2 中共用一块内存，在 GStreamer 中按两部分描述。
 * 例如宽度 1280、stride 1344，每行只复制 1280 字节，跳过行末填充。 */
static GstBuffer *copy_nv12(const CaptureFrame *frame)
{
    if (!frame->data)
        return NULL;

    GstBuffer *buffer = gst_buffer_new_allocate(NULL, input.size, NULL);
    if (!buffer)
        return NULL;
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        return NULL;
    }

    /* 目标有行尾填充时清零，避免把未初始化的字节交给编码器。 */
    if ((unsigned)input.stride[0] != frame->width)
        memset(map.data, 0, map.size);
    const uint8_t *src = frame->data; /* capture_dequeue 已经加过 data_offset */
    for (unsigned plane = 0; plane < 2; ++plane) {
        unsigned rows = plane == 0 ? frame->height : frame->height / 2;
        uint8_t *dst = map.data + input.offset[plane];
        for (unsigned y = 0; y < rows; ++y) {
            memcpy(dst, src, frame->width);
            dst += input.stride[plane];
            src += frame->stride;
        }
    }
    gst_buffer_unmap(buffer, &map);
    return buffer;
}

#if CAPTURE_EXPORT_DMABUF
/* 第 6 步：可选的 DMA-BUF 路径。
 * GstBuffer 可能被复制成多个帧头，这些帧头仍可能引用同一个 GstMemory。
 * 因此把归还通知挂在 GstMemory 上，最后一个引用释放时才通知采集线程。 */
typedef struct {
    GAsyncQueue *queue;
    unsigned index;
} ReturnNotice;

static void notify_released(gpointer data)
{
    ReturnNotice *notice = data;
    /* 回调可能在编码线程执行，不能在这里操作 video_fd。
     * GAsyncQueue 不接受 NULL，因此编号加 1，取出时再减 1。 */
    g_async_queue_push(notice->queue, GUINT_TO_POINTER(notice->index + 1));
    g_async_queue_unref(notice->queue);
    g_free(notice);
}

static GstBuffer *share_nv12(const CaptureFrame *frame)
{
    /* 原 fd 归 capture.c 管理。给 GstMemory 一个副本，关闭它不会关掉原 fd。 */
    int fd = fcntl(frame->dma_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return NULL;

    GstMemory *memory = gst_dmabuf_allocator_alloc(allocator, fd, frame->capacity);
    if (!memory) {
        close(fd);
        return NULL;
    }
    gst_memory_resize(memory, 0, input.size);
    GstBuffer *buffer = gst_buffer_new();
    if (!buffer) {
        gst_memory_unref(memory);
        return NULL;
    }

    ReturnNotice *notice = g_new(ReturnNotice, 1);
    notice->queue = g_async_queue_ref(released);
    notice->index = frame->index;
    gst_mini_object_set_qdata(GST_MINI_OBJECT(memory),
                              g_quark_from_static_string("demo0-return-buffer"),
                              notice, notify_released);
    gst_buffer_append_memory(buffer, memory);
    return buffer;
}
#endif

/* 第 7 步：采集线程每取到一帧调用一次。返回值由 main.c 决定何时 QBUF。 */
int gs_rtsp_push(const CaptureFrame *frame)
{
    if (!source || !frame)
        return GS_RTSP_ERROR;
    if ((frame->flags & V4L2_BUF_FLAG_ERROR) || !frame->length)
        return GS_RTSP_RELEASE;

    /* 复制前验证输入范围。使用除法避免 stride * 行数 溢出。 */
    uint64_t rows = (uint64_t)frame->height + frame->height / 2;
    if (frame->fourcc != V4L2_PIX_FMT_NV12 || !frame->width || !frame->height ||
        frame->width > G_MAXINT || frame->height > G_MAXINT ||
        frame->width % 2 || frame->height % 2 || frame->stride < frame->width ||
        frame->data_offset > frame->capacity ||
        frame->length > frame->capacity - frame->data_offset ||
        frame->length / frame->stride < rows) {
        g_printerr("[gst] NV12 帧布局或数据长度异常。\n");
        return GS_RTSP_ERROR;
    }

    gboolean first_frame = !playing;
    if (first_frame && start_with_frame(frame) < 0)
        return GS_RTSP_ERROR;
    if (frame->width != (unsigned)input.width || frame->height != (unsigned)input.height) {
        g_printerr("[gst] 运行中分辨率发生变化，请重新启动管线。\n");
        return GS_RTSP_ERROR;
    }

    /* appsrc 自己也有队列。block=false 时需要主动限制积压量。 */
    if (gst_app_src_get_current_level_bytes(GST_APP_SRC(source)) >= 2 * (guint64)input.size)
        return GS_RTSP_RELEASE;

    GstBuffer *buffer;
    int result = GS_RTSP_RELEASE;
#if CAPTURE_EXPORT_DMABUF
    /* 仅在硬件布局匹配标准 NV12 时直接共享。带额外偏移或填充时走行复制。 */
    if (frame->dma_fd >= 0 && frame->data_offset == 0 &&
        frame->stride == (unsigned)input.stride[0] &&
        frame->stride == (unsigned)input.stride[1] &&
        (gsize)frame->stride * frame->height == input.offset[1] &&
        frame->length >= input.size) {
        buffer = share_nv12(frame);
        result = GS_RTSP_HELD;
    } else
#endif
    {
        buffer = copy_nv12(frame);
    }

    if (!buffer) {
        g_printerr("[gst] 创建输入缓冲区失败。\n");
        return GS_RTSP_ERROR;
    }
    if (first_frame)
        g_print("[gst] 首帧传递方式：%s\n",
                result == GS_RTSP_HELD ? "DMA-BUF 共享，等待释放通知" : "NV12 行复制，立即归还");
    GST_BUFFER_DURATION(buffer) = GST_SECOND / GS_RTSP_FPS;
    /* push_buffer 接管 buffer 的引用，即使失败这里也不重复 unref。 */
    GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(source), buffer);
    if (flow != GST_FLOW_OK) {
        g_printerr("[gst] appsrc 送帧失败：%s\n", gst_flow_get_name(flow));
        return GS_RTSP_ERROR;
    }
    return result;
}

/* 第 7 步补充：只有采集线程取通知并 QBUF，避免多线程操作 V4L2 队列。 */
int gs_rtsp_take_released(unsigned *index)
{
#if CAPTURE_EXPORT_DMABUF
    if (released && index) {
        gpointer value = g_async_queue_try_pop(released);
        if (value) {
            *index = GPOINTER_TO_UINT(value) - 1;
            return 1;
        }
    }
#else
    (void)index;
#endif
    return 0;
}

/* 第 8 步：消息线程只读总线，不从这里取图像。 */
static void print_bus_error(GstMessage *message)
{
    GError *error = NULL;
    gst_message_parse_error(message, &error, NULL);
    g_printerr("[gst] %s：%s\n", GST_MESSAGE_SRC(message) ?
               GST_OBJECT_NAME(GST_MESSAGE_SRC(message)) : "pipeline",
               error ? error->message : "未知错误");
    g_clear_error(&error);
}

int gs_rtsp_poll(unsigned timeout_ms)
{
    if (!bus)
        return -1;

    GstMessage *message = gst_bus_timed_pop_filtered(
        bus, timeout_ms * GST_MSECOND, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (!message)
        return 0;

    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
        print_bus_error(message);
    else
        g_printerr("[gst] 管线意外结束，收到 EOS。\n");

    gst_message_unref(message);
    bus_failed = TRUE;
    return -1;
}

/* 第 9 步：此时两个工作线程已经退出，总线只由主线程读取。
 * 正常退出先发 EOS，给编码器机会送出剩余数据。出错时直接停管线。 */
int gs_rtsp_stop(void)
{
    int result = 0;
    if (playing && !bus_failed) {
        if (gst_app_src_end_of_stream(GST_APP_SRC(source)) == GST_FLOW_OK) {
            GstMessage *last = gst_bus_timed_pop_filtered(
                bus, 2 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
            if (!last) {
                g_printerr("[gst] 等待 EOS 超时，停止管线。\n");
                result = -1;
            } else {
                if (GST_MESSAGE_TYPE(last) == GST_MESSAGE_ERROR) {
                    print_bus_error(last);
                    result = -1;
                }
                gst_message_unref(last);
            }
        } else {
            result = -1;
        }
    }

    if (pipeline && gst_element_set_state(pipeline, GST_STATE_NULL) == GST_STATE_CHANGE_FAILURE)
        result = -1;
#ifdef WITH_QT
    display_close();
#endif
    if (bus)
        gst_object_unref(bus);
    if (pipeline)
        gst_object_unref(pipeline);

#if CAPTURE_EXPORT_DMABUF
    /* 停流后不用再 QBUF。每个未完成的回调持有自己的 queue 引用。 */
    if (allocator)
        gst_object_unref(allocator);
    if (released)
        g_async_queue_unref(released);
    allocator = NULL;
    released = NULL;
#endif
    source = NULL;
    pipeline = NULL;
    bus = NULL;
    playing = FALSE;
    bus_failed = FALSE;
    return result;
}
