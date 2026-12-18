/*
 * 本地显示模块。与 camera/capture.c 一样，按执行顺序分成几个步骤。
 *
 * 采集线程把一帧 NV12 送给 appsrc，tee 在编码之前分出两条支路。
 *   网络  tee -> queue -> H.264 编码 -> RTSP
 *   本地  tee -> queue -> videoconvert -> videoscale -> appsink -> Qt
 *
 * GStreamer 在 queue 的输出线程处理转换和缩放，Qt 只在主线程更新控件。
 * 不再打开 /dev/video0，也不用通过网络把自己的 RTSP 流拉回来。
 */
#include "display.h"
#include <string.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

/* 这条引用从 attach 持有到 close。主线程先建管线，再启动 Qt 定时器。 */
static GstAppSink *preview;

/* 第 1 步：给已有的 tee 增加预览分支。 */
int display_attach(GstElement *pipeline, GstElement *tee)
{
    if (!pipeline || !tee || preview)
        return -1;

    /* 第 2 步：queue 只保留一帧，满时丢旧帧，防止慢屏幕拖住编码分支。
     * 先转 RGB 后缩放，支持 405 这样的奇数高度。固定方形像素，
     * add-borders 保持比例，4:3 图像显示在 16:9 区域时自动加黑边。
     * appsink 也只留一帧，Qt 关窗后不等待用户把残留画面全部取走。 */
    gchar *description = g_strdup_printf(
        "queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! videoconvert ! videoscale add-borders=true "
        "! video/x-raw,format=RGB,width=%d,height=%d,pixel-aspect-ratio=1/1 "
        "! appsink name=preview sync=false max-buffers=1 drop=true "
        "enable-last-sample=false wait-on-eos=false",
        DISPLAY_WIDTH, DISPLAY_HEIGHT);

    GError *error = NULL;
    GstElement *branch = gst_parse_bin_from_description(description, TRUE, &error);
    g_free(description);
    if (!branch || error) {
        g_printerr("[display] 创建预览分支失败：%s\n",
                   error ? error->message : "请检查 GStreamer 基础插件");
        g_clear_error(&error);
        if (branch)
            gst_object_unref(branch);
        return -1;
    }

    /* 第 3 步：把分支交给主管线。链接失败时主管线会统一销毁已经加入的元素。 */
    if (!gst_bin_add(GST_BIN(pipeline), branch)) {
        gst_object_unref(branch);
        return -1;
    }
    if (!gst_element_link(tee, branch)) {
        g_printerr("[display] tee 无法连接到预览分支。\n");
        return -1;
    }
    GstElement *sink = gst_bin_get_by_name(GST_BIN(branch), "preview");
    if (!sink)
        return -1;

    preview = GST_APP_SINK(sink);
    g_print("[display] 本地预览 RGB %dx%d，等待第一帧。\n",
            DISPLAY_WIDTH, DISPLAY_HEIGHT);
    return 0;
}

/* 第 4 步：Qt 定时器每次尝试取一帧。超时时间为 0，不能阻塞界面线程。 */
int display_read(uint8_t *pixels, int stride)
{
    const int row_bytes = DISPLAY_WIDTH * 3;  /* RGB888 每像素 3 字节 */
    if (!preview || !pixels || stride < row_bytes)
        return -1;

    GstSample *sample = gst_app_sink_try_pull_sample(preview, 0);
    if (!sample)
        return 0;  /* 首帧还没到或者暂时没有更新，保留已有画面 */

    /* 第 5 步：从 sample 读取实际输出格式，并以只读方式映射图像。 */
    GstVideoInfo info;
    GstVideoFrame frame;
    GstCaps *caps = gst_sample_get_caps(sample);
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    int result = -1;

    if (!caps || !buffer || !gst_video_info_from_caps(&info, caps) ||
        GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_RGB ||
        info.width != DISPLAY_WIDTH || info.height != DISPLAY_HEIGHT)
        goto done;

    if (!gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ))
        goto done;

    /* 第 6 步：GStreamer 和 Qt 的行步长可能不同，只复制每行有效像素。
     * 显示端进行一次 RGB 复制。Qt 不会在释放 sample 后继续引用其内存。 */
    const uint8_t *src = GST_VIDEO_FRAME_PLANE_DATA(&frame, 0);
    int src_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
    if (src && src_stride >= row_bytes) {
        for (int y = 0; y < DISPLAY_HEIGHT; ++y)
            memcpy(pixels + (size_t)y * stride, src + (size_t)y * src_stride, row_bytes);
        result = 1;
    }
    gst_video_frame_unmap(&frame);

done:
    gst_sample_unref(sample);
    if (result < 0)
        g_printerr("[display] 无法读取 RGB 图像，请检查格式和行步长。\n");
    return result;
}

/* 第 7 步：只释放 get_by_name 取得的引用，pipeline 自己负责销毁整个分支。 */
void display_close(void)
{
    if (preview) {
        gst_object_unref(preview);
        preview = NULL;
    }
}
