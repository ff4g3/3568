/*
 * gst_convert.h —— 只负责「原始帧 -> jpg」这件事
 * ---------------------------------------------------------------------------
 * 这个模块不碰摄像头、不碰 V4L2，只接收一个目录和一堆参数，
 * 然后调用 GStreamer 把目录下的 raw_*.yuv 转成 jpg_*.jpg。
 *
 * 所以你可以把它单独拿去用在别的项目里（哪怕摄像头部分是别的代码写的）。
 */

#ifndef GST_CONVERT_H
#define GST_CONVERT_H

/*
 * 转换参数。
 * 全部由调用者填，本模块不猜任何东西。
 */
struct gst_convert_options {
    const char *directory;      /* 原始帧和 jpg 都放在这个目录 */
    unsigned    width;          /* 图像宽 */
    unsigned    height;         /* 图像高 */
    const char *format_tag;     /* 文件名里的格式标签，如 "nv12"、"nv21" */
    const char *caps_format;    /* GStreamer caps 里的格式名，如 "NV12"、"NV21" */
    unsigned    frame_rate;     /* 帧率，填错不影响出图，只影响时间戳 */
    double      brightness;     /* 亮度 -1.0 ~ 1.0，0 为原样 */
    double      contrast;       /* 对比度，1.0 为原样 */
    int         quality;        /* JPEG 质量 0~100 */
    int         keep_last_files;/* 只保留最新几张，0 = 全部保留 */
    int         convert_now;    /* 0 = 只打印命令不执行（方便调参） */
};

/*
 * 把 options->directory 下的 raw_*.yuv 转成 jpg_*.jpg。
 * 返回 0 成功，-1 失败。
 */
int gst_convert_raw_frames_to_jpg(const struct gst_convert_options *options);

/*
 * 转换成功后删除目录下的 .yuv 原始帧（可选调用）。
 * 返回 0 成功，-1 失败。
 */
int gst_remove_raw_frames(const char *directory);

#endif /* GST_CONVERT_H */