/*
 * 单摄像头 V4L2 采集。先看 capture_prepare() 和 capture_cleanup()。
 * 主线程执行第 1～8 步，准备失败也要调用 capture_cleanup()。
 * 采集线程执行第 9 步开流，循环执行第 10～12 步，退出时第 13 步停流。
 * 等采集线程退出、下游用完图像后，主线程执行第 14～15 步释放资源。
 * 所有操作串行执行，static 只限制可见范围，不提供线程同步。
 */
#define _POSIX_C_SOURCE 200809L
#include "capture.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

/* 这些状态要跨函数使用。每次 ioctl 的临时结构体放在各自函数里。 */
static int video_fd = -1;        /* 摄像头设备，和每块缓冲区的 dma_fd 不同 */
static int multi;                /* 1 使用多平面 API，0 使用单平面 API */
static uint32_t type;            /* 第二步选定，之后一直沿用 */
static uint32_t actual_width, actual_height, actual_fourcc;
static uint32_t stride, sizeimage, num_planes;
static CaptureBuffer *buffers;   /* 以驱动返回的 index 查找映射地址和 fd */
static unsigned buffer_count;    /* 驱动实际分配的数量 */
static unsigned mapped;          /* 已按编号依次映射成功的数量 */
static int streaming;            /* STREAMON 成功后为 1 */

/* 打印系统调用失败的原因，同时保留原始 errno 给调用者。 */
static int capture_error(const char *operation)
{
    int saved = errno;
    perror(operation);
    errno = saved;
    return -1;
}

/* ==================== 一、准备设备（主线程） ==================== */

/* 第 1 步：非阻塞打开设备。没有帧时 DQBUF 会返回 EAGAIN。 */
static int capture_open(void)
{
    if (video_fd >= 0) {
        errno = EBUSY;  /* 避免重复初始化时覆盖上一次的设备和映射 */
        return capture_error("capture_open");
    }

    video_fd = open(CAPTURE_DEVICE, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (video_fd < 0)
        return capture_error(CAPTURE_DEVICE);

    return 0;
}

/* 第 2 步：查询当前节点的能力，确定后面所有 ioctl 使用的 type。 */
static int capture_query_cap(void)
{
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof cap);
    if (ioctl(video_fd, VIDIOC_QUERYCAP, &cap) < 0)
        return capture_error("VIDIOC_QUERYCAP");

    /* 能力是位掩码，用 & 判断某一位是否置位。 */
    unsigned caps;
    if (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
        caps = cap.device_caps;
    else
        caps = cap.capabilities;

    if (!(caps & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "%s 不支持流式采集。\n", CAPTURE_DEVICE);
        errno = ENOTSUP;
        return -1;
    }

    /* 同时支持两套接口时优先选多平面。连续 NV12 仍只有一个内存平面。 */
    if (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) {
        multi = 1;
        type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    } else if (caps & V4L2_CAP_VIDEO_CAPTURE) {
        multi = 0;
        type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    } else {
        fprintf(stderr, "%s 不支持视频采集。\n", CAPTURE_DEVICE);
        errno = ENOTSUP;
        return -1;
    }
    return 0;
}

/* 第 3、5 步：读当前格式。第一次读到的旧格式可以不是 NV12。 */
static int capture_get_format(void)
{
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.type = type;
    if (ioctl(video_fd, VIDIOC_G_FMT, &fmt) < 0)
        return capture_error("VIDIOC_G_FMT");

    if (multi) {
        actual_width = fmt.fmt.pix_mp.width;
        actual_height = fmt.fmt.pix_mp.height;
        actual_fourcc = fmt.fmt.pix_mp.pixelformat;
        num_planes = fmt.fmt.pix_mp.num_planes;

        if (num_planes == 0 || num_planes > VIDEO_MAX_PLANES) {
            fprintf(stderr, "图像平面数量异常\n");
            errno = EINVAL;
            return -1;
        }

        /* 连续 NV12 的 Y 和 UV 都在第 0 个内存平面中。 */
        stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        sizeimage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    } else {
        /* 单平面接口直接从 pix 获取行步长和缓冲区容量。 */
        actual_width = fmt.fmt.pix.width;
        actual_height = fmt.fmt.pix.height;
        actual_fourcc = fmt.fmt.pix.pixelformat;
        num_planes = 1;
        stride = fmt.fmt.pix.bytesperline;
        sizeimage = fmt.fmt.pix.sizeimage;
    }

    printf("========== 摄像头图像格式 ==========\n");

    printf("图像宽度：%u\n", actual_width);
    printf("图像高度：%u\n", actual_height);

    printf("像素格式：%c%c%c%c\n",
           actual_fourcc & 0xff,
           (actual_fourcc >> 8) & 0xff,
           (actual_fourcc >> 16) & 0xff,
           (actual_fourcc >> 24) & 0xff);

    printf("内存平面数量：%u\n", num_planes);
    printf("行步长：%u 字节\n", stride);
    printf("缓冲区容量：%u 字节\n", sizeimage);

    printf("====================================\n");

    return 0;
}

/* 第 4 步：请求逐行 NV12，行步长和容量交给驱动计算。 */
static int capture_set_format(void)
{
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.type = type;
    const unsigned capture_format = V4L2_PIX_FMT_NV12;
    if (multi) {
        fmt.fmt.pix_mp.width = CAPTURE_WIDTH;
        fmt.fmt.pix_mp.height = CAPTURE_HEIGHT;
        fmt.fmt.pix_mp.pixelformat = capture_format;
        fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes = 1;
        fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 0;
        fmt.fmt.pix_mp.plane_fmt[0].sizeimage = 0;
    } else {
        fmt.fmt.pix.width = CAPTURE_WIDTH;
        fmt.fmt.pix.height = CAPTURE_HEIGHT;
        fmt.fmt.pix.pixelformat = capture_format;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        fmt.fmt.pix.bytesperline = 0;
        fmt.fmt.pix.sizeimage = 0;
    }
    if (ioctl(video_fd, VIDIOC_S_FMT, &fmt) < 0)
        return capture_error("VIDIOC_S_FMT");
    return 0;
}

/* 第 6 步：驱动分配图像内存，calloc 只分配用户态的记录表。 */
static int capture_request_buffers(void)
{
    struct v4l2_requestbuffers reqbuf;
    memset(&reqbuf, 0, sizeof reqbuf);
    reqbuf.type = type;
    reqbuf.count = CAPTURE_COUNT;
    reqbuf.memory = V4L2_MEMORY_MMAP;
    if (ioctl(video_fd, VIDIOC_REQBUFS, &reqbuf) < 0)
        return capture_error("VIDIOC_REQBUFS");

    if (reqbuf.count == 0) {
        fprintf(stderr, "驱动没有分配采集缓冲区。\n");
        errno = ENOMEM;
        return -1;
    }

    buffers = calloc(reqbuf.count, sizeof *buffers);
    if (buffers == NULL)
        return capture_error("calloc");

    /* 数量以驱动返回值为准。0 是合法 fd，用 -1 表示尚未导出。 */
    buffer_count = reqbuf.count;
    for (unsigned i = 0; i < buffer_count; i++)
        buffers[i].dma_fd = -1;

    return 0;
}

/* 第 7a 步：查询并映射一块缓冲区。外层函数负责遍历全部编号。 */
static int capture_map_buffer(unsigned index)
{
    if (index >= buffer_count) {
        fprintf(stderr, "index溢出\n");
        errno = EINVAL;
        return -1;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof buf);
    memset(planes, 0, sizeof planes);

    buf.type = type;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    if (multi) {
        buf.m.planes = planes;
        buf.length = VIDEO_MAX_PLANES;  /* 查询前是数组容量 */
    }

    if (ioctl(video_fd, VIDIOC_QUERYBUF, &buf) < 0)
        return capture_error("VIDIOC_QUERYBUF");

    /* 查询成功后再读取映射长度和偏移，不能用 index 自行计算。 */
    size_t length;
    off_t offset;
    if (multi) {
        if (buf.length != 1) {
            fprintf(stderr, "内存平面数量异常\n");
            errno = EINVAL;
            return -1;
        }
        length = planes[0].length;
        offset = planes[0].m.mem_offset;
    } else {
        length = buf.length;
        offset = buf.m.offset;
    }
    if (length < sizeimage) {
        fprintf(stderr, "缓冲区[%u] 容量 %zu 小于格式要求的 %u 字节。\n",
                index, length, sizeimage);
        errno = EINVAL;
        return -1;
    }

    /* NULL 让系统选择虚拟地址。共享映射本身不会复制一帧图像。 */
    void *addr = mmap(NULL, length, PROT_READ | PROT_WRITE,
                      MAP_SHARED, video_fd, offset);
    if (addr == MAP_FAILED)
        return capture_error("mmap");

    buffers[index].addr = addr;
    buffers[index].length = length;
    /* 7a.9 打印映射结果，方便调试 */
    printf("缓冲区[%u] 映射成功，地址=%p,容量=%zu 字节\n",
           index, addr, length);
    return 0;
}

#if CAPTURE_EXPORT_DMABUF
/* 第 7b 步：每块缓冲区只导出一次。第 6 步仍用 MMAP，由摄像头分配。 */
static int capture_export_dmabuf(unsigned index)
{
    if (index >= buffer_count) {
        errno = EINVAL;
        return -1;
    }

    struct v4l2_exportbuffer expbuf;
    memset(&expbuf, 0, sizeof expbuf);
    expbuf.type = type;
    expbuf.index = index;
    expbuf.plane = 0;
    expbuf.flags = O_CLOEXEC;
    if (ioctl(video_fd, VIDIOC_EXPBUF, &expbuf) < 0)
        return capture_error("VIDIOC_EXPBUF");

    /* 中途失败时，之前导出的 fd 在第 14 步统一关闭。 */
    buffers[index].dma_fd = expbuf.fd;
    printf("缓冲区[%u] DMA-BUF fd = %d\n", index, expbuf.fd);
    return 0;
}
#endif

/* 第 8、12 步共用：首次入队供驱动写入，使用完图像后归还同一编号。 */
int capture_queue(unsigned index)
{
    if (index >= buffer_count) {
        fprintf(stderr, "缓冲区编号越界\n");
        errno = EINVAL;
        return -1;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof buf);
    memset(planes, 0, sizeof planes);

    /* 摄像头按 index 找到自己分配的内存，导出后仍然用 MMAP 入队。 */
    buf.type = type;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    if (multi) {
        buf.m.planes = planes;
        buf.length = num_planes;
    }
    if (ioctl(video_fd, VIDIOC_QBUF, &buf) < 0)
        return capture_error("VIDIOC_QBUF");

    return 0;
}

/* 主线程只调用这个准备函数。某一步失败立即返回，由调用者统一清理。 */
int capture_prepare(void)
{
    if (capture_open() < 0)            return -1;  /* 1 */
    if (capture_query_cap() < 0)       return -1;  /* 2 */
    if (capture_get_format() < 0)      return -1;  /* 3 */
    if (capture_set_format() < 0)      return -1;  /* 4 */
    if (capture_get_format() < 0)      return -1;  /* 5 */

    /* 第 5 步：确认驱动给的是单内存平面的 NV12。 */
    if (actual_fourcc != V4L2_PIX_FMT_NV12 || num_planes != 1) {
        fprintf(stderr, "需要单内存平面的 NV12 图像。\n");
        errno = ENOTSUP;
        return -1;
    }

    /* 按实际宽高检查，NV12 的 Y 占整幅高度，UV 占一半高度。 */
    uint64_t rows = (uint64_t)actual_height + actual_height / 2;
    if (actual_width == 0 || actual_height == 0 ||
        actual_width % 2 != 0 || actual_height % 2 != 0 ||
        stride < actual_width || sizeimage / stride < rows) {
        fprintf(stderr, "NV12 宽高、行步长或缓冲区容量异常。\n");
        errno = EINVAL;
        return -1;
    }

    if (capture_request_buffers() < 0) return -1;  /* 6 */

    for (unsigned i = 0; i < buffer_count; ++i) {
        if (capture_map_buffer(i) < 0) return -1;  /* 7a */
        ++mapped;
#if CAPTURE_EXPORT_DMABUF
        if (capture_export_dmabuf(i) < 0) return -1;  /* 7b */
#endif
        if (capture_queue(i) < 0)      return -1;  /* 8 */
    }
    return 0;
}

/* ==================== 二、开流与逐帧采集（采集线程） ==================== */

/* 第 9 步：所有缓冲区首次入队后，开启采集。 */
int capture_start(void)
{
    if (ioctl(video_fd, VIDIOC_STREAMON, &type) < 0)
        return capture_error("VIDIOC_STREAMON");

    streaming = 1;
    return 0;
}

/* 第 10 步：只等待就绪。1 可以尝试取帧，0 超时，-1 由外层检查 errno。 */
int capture_wait(int timeout_ms)
{
    if (!streaming) {
        errno = EINVAL;
        return -1;
    }

    struct pollfd pfd;
    memset(&pfd, 0, sizeof pfd);
    pfd.fd = video_fd;
    pfd.events = POLLIN;

    int ret = poll(&pfd, 1, timeout_ms);
    if (ret <= 0)
        return ret;  /* 超时返回 0，失败保留 poll 设置的 errno，包括 EINTR */

    /* revents 是整数位掩码，可能同时出现多个事件。先检查错误。 */
    if (pfd.revents & POLLNVAL) {
        errno = EBADF;
        return -1;
    }
    if (pfd.revents & (POLLERR | POLLHUP)) {
        errno = EIO;
        return -1;
    }
    if (pfd.revents & POLLIN)
        return 1;

    errno = EIO;  /* 收到未预期的事件 */
    return -1;
}

/* 第 11 步：成功后使用 frame 描述这一帧，不复制图像数据。 */
int capture_dequeue(CaptureFrame *frame)
{
    if (frame == NULL || !streaming) {
        errno = EINVAL;
        return -1;
    }

    /* 11.1 出队时由驱动返回 index，无需提前指定。 */
    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof buf);
    memset(planes, 0, sizeof planes);
    buf.type = type;
    buf.memory = V4L2_MEMORY_MMAP;
    if (multi) {
        buf.m.planes = planes;
        buf.length = VIDEO_MAX_PLANES;  /* 调用前告诉驱动数组容量 */
    }

    /* 11.2 非阻塞模式下，EAGAIN 表示尚未取到帧，外层回到 poll，不要 QBUF。 */
    if (ioctl(video_fd, VIDIOC_DQBUF, &buf) < 0)
        return -1;

    /* 11.3 此处已经出队。驱动返回的编号或布局异常时，外层应停流清理。
     * 明确设置错误码，避免把旧的 EAGAIN 当作本次的错误。 */
    unsigned index = buf.index;
    if (index >= buffer_count) {
        fprintf(stderr, "驱动返回的缓冲区编号 %u 越界。\n", index);
        errno = EINVAL;
        return -1;
    }

    size_t bytesused;
    size_t data_offset;
    if (multi) {
        if (buf.length != 1) {  /* 调用后是实际平面数，连续 NV12 只占一个 */
            fprintf(stderr, "出队时内存平面数量异常。\n");
            errno = EINVAL;
            return -1;
        }
        bytesused = planes[0].bytesused;
        data_offset = planes[0].data_offset;
    } else {
        bytesused = buf.bytesused;
        data_offset = 0;
    }

    /* bytesused 包含前置偏移，先检查范围再做无符号减法。 */
    if (data_offset > bytesused || bytesused > buffers[index].length) {
        fprintf(stderr, "图像数据长度异常，offset=%zu，used=%zu，容量=%zu。\n",
                data_offset, bytesused, buffers[index].length);
        errno = EINVAL;
        return -1;
    }

    /* 11.4 按 index 查记录表。dma_fd 来自 EXPBUF，关闭导出时为 -1。 */
    frame->index = index;
    frame->dma_fd = buffers[index].dma_fd;
    frame->capacity = buffers[index].length;
    frame->data_offset = data_offset;
    frame->width = actual_width;
    frame->height = actual_height;
    frame->fourcc = actual_fourcc;
    frame->stride = stride;

    /* 11.5 mmap 返回的是 CPU 虚拟地址。起点加偏移，长度减偏移。 */
    if (buffers[index].addr != NULL)
        frame->data = (const uint8_t *)buffers[index].addr + data_offset;
    else
        frame->data = NULL;

    frame->length = bytesused - data_offset;
    frame->sequence = buf.sequence;
    frame->flags = buf.flags;

    /* 11.6 数据不足一幅 NV12 时也标记为坏帧。已取到合法 index，
     * 调用者跳过处理，但要和正常帧一样执行第 12 步归还。 */
    uint64_t rows = (uint64_t)actual_height + actual_height / 2;
    if (frame->length / stride < rows)
        frame->flags |= V4L2_BUF_FLAG_ERROR;

    return 0;
}

/* 第 13 步：退出采集循环后停止设备。未开流或已停止时可以直接返回。 */
int capture_stop(void)
{
    if (!streaming)
        return 0;

    if (ioctl(video_fd, VIDIOC_STREAMOFF, &type) < 0)
        return -1;

    streaming = 0;
    return 0;
}

/* ==================== 三、最后释放资源（主线程） ==================== */

/* 第 14 步：部分初始化失败时也能清理。某一项失败仍继续释放其余资源。 */
static int capture_release_buffers(void)
{
    if (buffers == NULL)
        return 0;

    int first_error = 0;

    /* 14.1 所有记录的 dma_fd 都初始化为 -1，只关闭实际导出的 fd。 */
    for (unsigned i = 0; i < buffer_count; i++) {
        if (buffers[i].dma_fd >= 0) {
            if (close(buffers[i].dma_fd) < 0 && first_error == 0)
                first_error = errno;
            buffers[i].dma_fd = -1;
        }
    }

    /* 14.2 按编号依次映射，前 mapped 块成功。使用整块映射容量解除映射。 */
    for (unsigned i = 0; i < mapped; i++) {
        if (munmap(buffers[i].addr, buffers[i].length) < 0 && first_error == 0)
            first_error = errno;
    }

    /* 14.3 最后再释放记录表，避免提前丢失地址、长度和 fd。 */
    free(buffers);
    buffers = NULL;
    buffer_count = 0;
    mapped = 0;

    if (first_error != 0) {
        errno = first_error;
        return -1;
    }
    return 0;
}

/* 第 15 步：关闭摄像头设备。fd 为 0 仍有效，关闭后不重复使用旧编号。 */
static int capture_close(void)
{
    if (video_fd < 0)
        return 0;

    int ret = close(video_fd);
    video_fd = -1;
    streaming = 0;
    return ret;
}

/* 所有工作线程已退出、使用者已释放图像后调用。不能因前一步失败而漏掉后一步。 */
int capture_cleanup(void)
{
    int first_error = 0;
    if (capture_stop() < 0)
        first_error = errno;
    if (capture_release_buffers() < 0 && !first_error)
        first_error = errno;
    if (capture_close() < 0 && !first_error)
        first_error = errno;

    if (first_error) {
        errno = first_error;
        return -1;
    }
    return 0;
}
