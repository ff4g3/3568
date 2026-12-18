#ifndef DEMO0_CAPTURE_H
#define DEMO0_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

/*
 * 采集模块的练习接口。先练习连续 NV12，一帧只有一个独立内存平面。
 * 即使设备使用 VIDEO_CAPTURE_MPLANE 接口，连续 NV12 仍可只有一个平面。
 * 暂不处理 NV12M。它需要分别记录两个内存平面的地址、长度等信息。
 */

/* 想要的参数。实际设备节点用 v4l2-ctl --list-devices 确认。 */
#define CAPTURE_DEVICE  "/dev/video0"
#define CAPTURE_WIDTH   1280U
#define CAPTURE_HEIGHT  720U
#define CAPTURE_COUNT   4U
/* 默认只做 MMAP。改成 1 或编译时加 -DCAPTURE_EXPORT_DMABUF=1 测试导出。
 * 两种方案都由驱动分配，开启导出后仍要先确认设备支持 VIDIOC_EXPBUF。 */
#ifndef CAPTURE_EXPORT_DMABUF
#define CAPTURE_EXPORT_DMABUF  0
#endif

/* 一个摄像头有多块缓冲区，每块缓冲区只在初始化阶段导出一次。 */
typedef struct {
    void *addr;          /* 可选的 CPU 映射，硬件只用 fd 时可以不映射 */
    size_t length;       /* QUERYBUF 返回的整块容量 */
    int dma_fd;          /* 本模块拥有，初始值 -1；不能用 0 表示未导出 */
} CaptureBuffer;

/* 每次 DQBUF 得到的一帧。传递这些字段不需要复制图像像素。
 * data 和 dma_fd 都是借用的，使用者不能 free、munmap 或 close。
 * 异步使用时必须等所有使用者完成后，才能把 index 交还给驱动。 */
typedef struct {
    unsigned index;       /* 用哪一块缓冲区装了这帧，归还时传给 QBUF */
    int dma_fd;           /* 来自 buffers[index].dma_fd，未导出为 -1 */
    size_t data_offset;   /* 有效图像相对于该 DMA-BUF 起点的偏移 */
    size_t capacity;      /* 整块缓冲区的长度，区别于下方的有效数据长度 */
    uint32_t width, height;
    uint32_t fourcc;      /* 驱动返回的像素格式 */
    uint32_t stride;      /* 每行实际字节数，包含行尾填充 */
    const uint8_t *data;  /* 已加偏移的有效起点；未做 CPU 映射时为 NULL */
    size_t length;        /* 有效字节数，和映射长度不是同一个概念 */
    uint32_t sequence;    /* 驱动给的帧序号，练习时可用来观察丢帧 */
    uint32_t flags;       /* 包含 V4L2_BUF_FLAG_ERROR 等标志 */
} CaptureFrame;

/* 单摄像头，串行调用。除 wait 外，成功返回 0，失败返回 -1 并设置 errno。
 * 1. 主线程 prepare，即使中途失败也要 cleanup。
 * 2. 采集线程 start 后循环 wait -> dequeue -> 使用 -> queue，退出时 stop。
 *    wait 被信号中断（EINTR）时检查退出标志，再决定是否继续。
 *    dequeue 返回 -1 且 errno 为 EAGAIN 或 EINTR 时未取到帧，不要 queue。
 *    其余出队错误应停止采集。成功时检查 frame.flags 中的 V4L2_BUF_FLAG_ERROR，
 *    坏帧或数据不完整时跳过处理，但仍需归还 frame.index。
 * 3. 主线程等线程退出、下游释放所有帧后调用 cleanup。 */
int capture_prepare(void);                  /* 1～8：准备设备和缓冲池 */
int capture_start(void);                    /* 9：开流 */
int capture_wait(int timeout_ms);           /* 10：1 就绪，0 超时，-1 错误 */
int capture_dequeue(CaptureFrame *frame);   /* 11：填充调用方提供的帧信息 */
int capture_queue(unsigned index);          /* 8、12：按编号入队 */
int capture_stop(void);                     /* 13：停流 */
int capture_cleanup(void);                  /* 13～15：必要时先停流，再释放缓冲池和设备 */

#endif
