/*
 * gst_convert.c —— 「原始帧 -> jpg」的实现
 * ---------------------------------------------------------------------------
 * 整份文件只和 GStreamer 打交道，不认识 V4L2 的任何结构体。
 *
 * 依赖：板子上有 gst-launch-1.0 以及 base / good 插件
 *   sudo apt install gstreamer1.0-tools gstreamer1.0-plugins-base \
 *                    gstreamer1.0-plugins-good
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gst_convert.h"

int gst_convert_raw_frames_to_jpg(const struct gst_convert_options *options)
{
    char command[2048];
    int result;

    if (options == NULL || options->directory == NULL)
        return -1;

    if (options->format_tag == NULL || options->caps_format == NULL)
        return -1;

    /*
     * 拼 gst-launch 命令。
     *
     * 注意 C 字符串里的 %%%%05d：写出来是 %%05d，
     * 到 shell 里被解释成 %05d，正好是 gst 要的序号占位符。
     */
    snprintf(command, sizeof command,
             "gst-launch-1.0 -e multifilesrc "
             "location=\"%s/raw_%%05d_%ux%u_%s.yuv\" index=1 "
             "caps=\"video/x-raw,format=%s,width=%u,height=%u,framerate=%u/1\" "
             "! videoconvert "
             "! videobalance brightness=%.2f contrast=%.2f "
             "! jpegenc quality=%d "
             "! multifilesink location=\"%s/jpg_%%05d.jpg\" index=1 "
             "max-files=%d",
             options->directory,
             options->width, options->height, options->format_tag,
             options->caps_format,
             options->width, options->height, options->frame_rate,
             options->brightness, options->contrast,
             options->quality,
             options->directory,
             options->keep_last_files);

    printf("\n===== GStreamer 转换 =====\n");
    printf("命令:\n%s\n\n", command);

    if (options->convert_now == 0) {
        printf("（convert_now = 0：只打印命令，不执行）\n");
        return 0;
    }

    printf("正在转换 ...\n");
    fflush(stdout);

    result = system(command);
    if (result != 0) {
        fprintf(stderr,
                "转换失败（返回 %d）。检查是否装了 gst-launch-1.0 和 good 插件：\n"
                "  sudo apt install gstreamer1.0-tools gstreamer1.0-plugins-good\n",
                result);
        return -1;
    }

    printf("转换完成，图片在 %s/jpg_*.jpg\n", options->directory);
    return 0;
}

int gst_remove_raw_frames(const char *directory)
{
    char command[512];

    if (directory == NULL)
        return -1;

    snprintf(command, sizeof command, "rm -f \"%s\"/raw_*.yuv", directory);

    if (system(command) != 0) {
        fprintf(stderr, "清理 %s 下的 .yuv 失败\n", directory);
        return -1;
    }
    return 0;
}