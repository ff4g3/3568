#ifndef DEMO0_GS_RTSP_H
#define DEMO0_GS_RTSP_H

#include "../camera/capture.h"

/*
 * 单摄像头、单路 H.264 发布。板子负责推流，电脑运行 MediaMTX。
 * 运行示例（把 IP 换成电脑当前的局域网地址）
 * CAMERA_RTSP_URL=rtsp://192.168.1.20:8554/camera01 ./demo0_camera
 * 也可以直接填写下面的默认地址。地址留空时终端版只采集，Qt 版同时本地预览。
 */
#define GS_RTSP_URL           ""
#define GS_RTSP_FPS           30      /* 声明给编码器的帧率，应与相机实际输出匹配 */
#define GS_RTSP_BITRATE_KBPS  2500    /* 码率，单位 kbit/s */
#define GS_RTSP_GOP           30      /* 关键帧间隔，单位帧 */
#define GS_RTSP_LATENCY_MS    200
#define GS_RTSP_TIMEOUT_MS    5000    /* TCP 超时，单位毫秒 */

/* 返回值决定采集线程何时归还 frame.index。 */
enum {
    GS_RTSP_ERROR = -1,   /* 推流出错，停止采集并统一清理 */
    GS_RTSP_RELEASE = 0,  /* 已复制或主动跳过该帧，现在就可以 QBUF */
    GS_RTSP_HELD = 1      /* DMA-BUF 正在使用，等释放通知后再 QBUF */
};

/* 主线程在创建工作线程之前调用。成功返回 0，失败返回 -1。 */
int gs_rtsp_start(const char *url);

/* 采集线程在 DQBUF 成功后调用，首帧的实际宽高决定 appsrc 的 caps。 */
int gs_rtsp_push(const CaptureFrame *frame);

/* 采集线程取出一个已用完的 DMA-BUF 编号。1 有编号，0 暂无。 */
int gs_rtsp_take_released(unsigned *index);

/* GstBus 线程限时等待消息。正常或超时返回 0，错误或意外 EOS 返回 -1。 */
int gs_rtsp_poll(unsigned timeout_ms);

/* 两个线程都退出后由主线程调用，先关闭管线，再调用 capture_cleanup()。 */
int gs_rtsp_stop(void);

#endif
