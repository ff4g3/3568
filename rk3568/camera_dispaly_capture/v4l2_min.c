/*
 * v4l2_min.c —— 只做摄像头的事：打开、配置、连续取帧、存成原始帧
 * ===========================================================================
 * 这个文件不碰 GStreamer。转成 jpg 的工作交给 gst_convert.c，
 * 我们只在最后（第 9 步）填一个参数结构体、调一次函数。
 *
 * 【整体流程】V4L2 采集固定就是这 8 步，任何摄像头程序都是它的变体：
 *
 *   1. open            打开 /dev/videoX，拿到文件描述符
 *   2. QUERYCAP        问驱动：你是采集设备吗？单平面还是多平面？
 *   3. G_FMT / S_FMT   先读当前格式，再改成我们想要的分辨率
 *   4. REQBUFS         向驱动申请 N 块帧内存
 *   5. QUERYBUF + mmap 把这 N 块内核内存映射到本进程，拿到指针
 *   6. QBUF × N        全部还给驱动，让它能往里写数据
 *   7. STREAMON        下令：开始采集
 *   8. poll/DQBUF/QBUF 循环：等帧 → 取帧 → 处理 → 还回去
 *      STREAMOFF       停下，munmap、close
 *
 * 【为什么不用改驱动】
 * 全程都是用户态程序，只通过 ioctl 和 /dev/videoX 这个标准接口对话。
 * 底下的 rkisp 驱动、传感器驱动由板厂编进内核镜像，我们一行都不用碰。
 *
 * 【为什么用 mmap 而不是 read()】
 * read() 要把数据从内核拷到用户缓冲区，1080p 一帧 3MB，30fps 就是
 * 90MB/s 的纯拷贝。mmap 是把内核那块内存直接映射进来，读到的就是
 * 驱动写进去的那块，零拷贝。
 *
 * 编译（两个 .c 一起编）：
 *   gcc -O2 -Wall -o v4l2_min v4l2_min.c gst_convert.c
 * 或者：
 *   make
 *
 * 运行：
 *   ./v4l2_min                       /dev/video0，存 ./photos，采 5 帧
 *   ./v4l2_min /dev/video0 out 30    /dev/video0，存 ./out，采 30 帧
 *   ./v4l2_min -n                    只采集不转换，只打印命令
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <sys/time.h>
#include <linux/videodev2.h>

#include "gst_convert.h"        /* 只有这一个外部依赖：转 jpg 的模块 */

/*
 * 申请几块帧内存。4 块是为了"边处理边被填充"：
 * 你处理第 1 块的时候，驱动正在往第 2 块里写，互不干扰。
 * 只申请 1 块的话，处理期间驱动只能干等，帧率会掉一半。
 */
#define FRAME_BUFFER_COUNT 4

/*
 * ==================== 想调效果，只改这几行 ====================
 * 这些都是"业务参数"，和 V4L2 本身无关，改完重新 make 即可。
 */
#define CAPTURE_WIDTH    1280    /* 采集宽度：交给 ISP 硬件缩放，几乎不耗 CPU */
#define CAPTURE_HEIGHT   720     /* 采集高度：和上面一起决定图像尺寸 */
#define IMAGE_BRIGHTNESS 0.30    /* 亮度：-1.0 ~ 1.0，0 为原样，暗就往上加 */
#define IMAGE_CONTRAST   1.20    /* 对比度：1.0 为原样，画面发灰就往上加 */
#define JPEG_QUALITY     75      /* JPEG 质量 0~100，越大越清晰、文件也越大 */
#define KEEP_LAST_FILES  10      /* 只保留最新的几张 jpg，0 = 全部保留不删 */
#define DEFAULT_FRAMES   5       /* 不带参数运行时，默认采集多少帧 */

/*
 * ---- 全局变量 ----
 * 这个程序是单线程、单设备的，用全局变量比一层层传参更清爽；
 * 真做产品时应该把这些打包进一个 struct，靠参数传。
 */
static int video_fd = -1;                     /* 摄像头设备描述符 */
static int is_multi_plane;                    /* 1 = 多平面设备（rkisp 就是） */
static enum v4l2_buf_type capture_type;       /* 采集类型：单平面=1，多平面=9 */
static unsigned plane_count = 1;              /* 多平面设备里的平面数，通常是 1 */

static void *frame_memory[FRAME_BUFFER_COUNT];        /* 每块帧内存映射后的首地址 */
static size_t frame_memory_size[FRAME_BUFFER_COUNT];  /* 每块帧内存的大小（字节） */

/* ==================================================================== */
/* 1. 入队 / 出队 —— 整个 V4L2 采集的核心就是这个"队列"                   */
/* ==================================================================== */
/*
 * 理解 V4L2 只要理解这个循环：
 *
 *          空闲队列                          完成队列
 *   驱动 ──取一块──> 写入一帧数据 ──放回──> (等你来取)
 *                                              │
 *   你的程序 <────── DQBUF 取走 ───────────────┘
 *        │
 *        └── 处理完 QBUF 还回去 ──> 回到空闲队列
 *
 * 两块队列里流转的是同样那 N 块内存，只是"所有权"在驱动和你之间来回转移。
 * 所以下面这两个函数，本质就是"还内存"和"取内存"。
 */

/*
 * 把第 buffer_index 块帧内存交还给驱动（QBUF = Queue BUFfer）。
 *
 * 为什么必须还：
 *   内存只有 4 块。你不还，驱动写满 4 块之后就再也拿不到空闲内存，
 *   采集会彻底卡住 —— 这是新手最常见的"跑几帧就停"的原因。
 *
 * 为什么在多平面时要填 m.planes 和 length：
 *   单平面时 video_buffer.length 表示"这块内存多少字节"；
 *   多平面时它表示"这块内存分成几个平面"，而平面信息放在 m.planes
 *   指向的数组里。不填，内核按单平面解析，直接返回 EINVAL。
 */
static int give_buffer_back(unsigned buffer_index)
{
    struct v4l2_buffer video_buffer;
    struct v4l2_plane plane_list[VIDEO_MAX_PLANES];   /* 平面描述数组，临时用 */

    /* ioctl 的出参结构必须先清零，否则里面的垃圾值会被内核当成有效参数 */
    memset(&video_buffer, 0, sizeof video_buffer);
    memset(plane_list, 0, sizeof plane_list);

    video_buffer.type = capture_type;         /* 单平面还是多平面，必须和前面一致 */
    video_buffer.memory = V4L2_MEMORY_MMAP;   /* 我们用 mmap 方式取数据 */
    video_buffer.index = buffer_index;        /* 还第几块 */

    if (is_multi_plane) {
        /*
         * m 是个联合体，四个成员共用同一块内存：
         *   offset（单平面 mmap）/ userptr / planes（多平面）/ fd（dma-buf）
         * 多平面时必须走 planes 这条路，同时 length 填"平面个数"。
         */
        video_buffer.m.planes = plane_list;
        video_buffer.length = plane_count;
    }

    return ioctl(video_fd, VIDIOC_QBUF, &video_buffer);
}

/*
 * 从驱动取出一帧（DQBUF = Dequeue BUFfer）。
 *
 * 返回 0 表示取到了：
 *   *buffer_index → 是第几块内存里有数据
 *   *frame_size   → 这一帧的有效字节数（一般是 宽 × 高 × 1.5，NV12 格式）
 *
 * 拿到的数据在 frame_memory[*buffer_index] 里，可以直接读、写文件、
 * 送编码器 —— 那里就是驱动刚写好的原始像素。
 */
static int get_ready_frame(unsigned *buffer_index, size_t *frame_size)
{
    struct v4l2_buffer video_buffer;
    struct v4l2_plane plane_list[VIDEO_MAX_PLANES];

    memset(&video_buffer, 0, sizeof video_buffer);
    memset(&plane_list, 0, sizeof plane_list);

    video_buffer.type = capture_type;
    video_buffer.memory = V4L2_MEMORY_MMAP;

    if (is_multi_plane) {
        video_buffer.m.planes = plane_list;
        video_buffer.length = plane_count;
    }

    if (ioctl(video_fd, VIDIOC_DQBUF, &video_buffer) < 0)
        return -1;

    /* 内核告诉我们：第 index 块里已经写好了一帧 */
    *buffer_index = video_buffer.index;

    /* 有效字节数：多平面从 plane_list 读，单平面从 video_buffer 读 */
    if (is_multi_plane)
        *frame_size = plane_list[0].bytesused;
    else
        *frame_size = video_buffer.bytesused;

    return 0;
}

/* ==================================================================== */
/* 2. 把一帧原始数据写成文件                                             */
/* ==================================================================== */
/*
 * 这里存的是"原始帧"（.yuv），不是能直接看的图片：
 *   NV12 格式 = 前面 宽×高 字节的亮度(Y) + 后面 宽×高÷2 字节的色度(UV)
 * 1280×720 一帧就是 1280×720×1.5 = 1,382,400 字节。
 *
 * 文件名里故意带上"序号 + 分辨率 + 格式"：
 *   raw_00001_1280x720_nv12.yuv
 * 这样后面 gst_convert 模块不用再问任何参数，直接从文件名就能拼出
 * GStreamer 的 caps，你换分辨率时那边一行代码都不用改。
 */
static int save_raw_frame(const char *directory, unsigned long frame_number,
                          const char *format_tag, unsigned width,
                          unsigned height, const unsigned char *data,
                          size_t size)
{
    char path[512];
    FILE *file;

    snprintf(path, sizeof path, "%s/raw_%05lu_%ux%u_%s.yuv",
             directory, frame_number, width, height, format_tag);

    file = fopen(path, "wb");       /* wb = 二进制写入，别用 "w"（Windows 会转行尾） */
    if (file == NULL) {
        perror(path);
        return -1;
    }
    fwrite(data, 1, size, file);    /* data 就是 frame_memory[i]，映射来的那块内存 */
    fclose(file);

    printf("[%lu] %s  %zu 字节\n", frame_number, path, size);
    fflush(stdout);                 /* 没有换行的 printf 可能被缓冲住，手动冲出来 */
    return 0;
}

/* ==================================================================== */

int main(int argc, char **argv)
{
    const char *device_path = "/dev/video0";
    const char *output_directory = "photos";
    unsigned long frame_limit = DEFAULT_FRAMES;
    int convert_now = 1;

    struct v4l2_capability device_capability;
    struct v4l2_format current_format;
    struct v4l2_requestbuffers buffer_request;
    struct v4l2_streamparm stream_parameters;
    struct gst_convert_options convert_options;

    char format_tag[8];
    const char *caps_format = NULL;
    __u32 pixel_format;

    unsigned frame_width;
    unsigned frame_height;
    unsigned line_length;
    unsigned frame_rate = 30;
    unsigned index;
    unsigned long frame_count = 0;

    /* ---- 解析参数：-n / 设备 / 目录 / 帧数，顺序随意，按内容识别 ----
     *   -n            只打印转换命令，不真执行
     *   /dev/videoX   指定设备节点
     *   纯数字        采集帧数
     *   其他          输出目录名
     */
    for (index = 1; index < (unsigned)argc; index++) {
        if (strcmp(argv[index], "-n") == 0) {
            convert_now = 0;
        } else if (strncmp(argv[index], "/dev/", 5) == 0) {
            device_path = argv[index];
        } else if (argv[index][0] >= '0' && argv[index][0] <= '9') {
            frame_limit = strtoul(argv[index], NULL, 10);
        } else {
            output_directory = argv[index];
        }
    }

    /* ================================================================
     * 1. 打开设备
     *    摄像头在 Linux 里就是一个字符设备文件，open 一下拿到 fd，
     *    后面所有操作都靠这个 fd 发 ioctl。
     * ================================================================ */
    video_fd = open(device_path, O_RDWR);
    if (video_fd < 0) {
        perror(device_path);
        return 1;
    }

    /* ================================================================
     * 2. 查询能力（QUERYCAP）
     *    目的有两个：
     *      a) 确认这个节点是"采集设备"，而不是编码器/输出设备；
     *      b) 判断它是单平面还是多平面 —— 这一条决定了后面所有
     *         ioctl 的参数怎么填，填错就是 EINVAL。
     *
     *    为什么 RK3568 要特别处理：
     *      教科书例子都是给 UVC（USB 摄像头）写的，走单平面；
     *      而板载 MIPI 摄像头走 rkisp，是多平面设备。判断依据就是
     *      capabilities 里有没有 V4L2_CAP_VIDEO_CAPTURE_MPLANE 这一位。
     * ================================================================ */
    memset(&device_capability, 0, sizeof device_capability);
    if (ioctl(video_fd, VIDIOC_QUERYCAP, &device_capability) < 0) {
        perror("VIDIOC_QUERYCAP");
        return 1;
    }

    if (device_capability.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) {
        is_multi_plane = 1;
        capture_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    } else if (device_capability.capabilities & V4L2_CAP_VIDEO_CAPTURE) {
        is_multi_plane = 0;
        capture_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    } else {
        printf("%s 不是视频采集设备\n", device_path);
        return 1;
    }

    /* ================================================================
     * 3. 读格式 + 设分辨率（G_FMT / S_FMT）
     *    先 G_FMT 读驱动当前的格式作为基准，再用 S_FMT 改成我们想要的。
     *    像素格式（NV12）保持不变，只改宽高 —— ISP 会在硬件里缩放，
     *    比后面用软件缩放省几十倍 CPU。
     * ================================================================ */
    memset(&current_format, 0, sizeof current_format);
    current_format.type = capture_type;
    if (ioctl(video_fd, VIDIOC_G_FMT, &current_format) < 0) {
        perror("VIDIOC_G_FMT");
        return 1;
    }

    {
        struct v4l2_format wanted_format;
        __u32 keep_format;

        if (is_multi_plane)
            keep_format = current_format.fmt.pix_mp.pixelformat;
        else
            keep_format = current_format.fmt.pix.pixelformat;

        memset(&wanted_format, 0, sizeof wanted_format);
        wanted_format.type = capture_type;

        if (is_multi_plane) {
            wanted_format.fmt.pix_mp.width = CAPTURE_WIDTH;
            wanted_format.fmt.pix_mp.height = CAPTURE_HEIGHT;
            wanted_format.fmt.pix_mp.pixelformat = keep_format;
            wanted_format.fmt.pix_mp.field = V4L2_FIELD_NONE;
            wanted_format.fmt.pix_mp.num_planes = 1;
        } else {
            wanted_format.fmt.pix.width = CAPTURE_WIDTH;
            wanted_format.fmt.pix.height = CAPTURE_HEIGHT;
            wanted_format.fmt.pix.pixelformat = keep_format;
            wanted_format.fmt.pix.field = V4L2_FIELD_NONE;
        }

        if (ioctl(video_fd, VIDIOC_S_FMT, &wanted_format) < 0) {
            printf("设置 %ux%u 失败，沿用驱动默认分辨率\n",
                   CAPTURE_WIDTH, CAPTURE_HEIGHT);
        } else {
            /* 驱动可能不支持你要的尺寸，就悄悄改成最接近的（比如给它 1280x720，
             * 它给你 1280x960）。不读回来，后面按 720 算 stride 就会花屏。
             * 所以：S_FMT 之后必须再 G_FMT 一次，以驱动实际给的值干活。 */
            memset(&current_format, 0, sizeof current_format);
            current_format.type = capture_type;
            if (ioctl(video_fd, VIDIOC_G_FMT, &current_format) < 0) {
                perror("VIDIOC_G_FMT");
                return 1;
            }
        }
    }

    if (is_multi_plane) {
        frame_width = current_format.fmt.pix_mp.width;
        frame_height = current_format.fmt.pix_mp.height;
        line_length = current_format.fmt.pix_mp.plane_fmt[0].bytesperline;
        if (current_format.fmt.pix_mp.num_planes > 0)
            plane_count = current_format.fmt.pix_mp.num_planes;
    } else {
        frame_width = current_format.fmt.pix.width;
        frame_height = current_format.fmt.pix.height;
        line_length = current_format.fmt.pix.bytesperline;
    }

    /* 帧率：读不到就用 30 */
    memset(&stream_parameters, 0, sizeof stream_parameters);
    stream_parameters.type = capture_type;
    if (ioctl(video_fd, VIDIOC_G_PARM, &stream_parameters) == 0) {
        if (stream_parameters.parm.capture.timeperframe.numerator > 0) {
            frame_rate = stream_parameters.parm.capture.timeperframe.denominator /
                         stream_parameters.parm.capture.timeperframe.numerator;
        }
    }
    if (frame_rate == 0)
        frame_rate = 30;

    /* 取出像素格式：单平面和多平面取值的位置不一样 */
    if (is_multi_plane)
        pixel_format = current_format.fmt.pix_mp.pixelformat;
    else
        pixel_format = current_format.fmt.pix.pixelformat;

    /*
     * 像素格式 -> 文件名标签 + GStreamer 的 caps 名字。
     *
     * 为什么要支持这么多：驱动 S_FMT 之后不一定会给你想要的格式。
     * 比如 rkisp 在 1280x720 下可能返回 UYVY 而不是 NV12，
     * 只认 NV12 的话就会直接退出。
     */
    switch (pixel_format) {
    case V4L2_PIX_FMT_NV12:
        strcpy(format_tag, "nv12");
        caps_format = "NV12";
        break;
    case V4L2_PIX_FMT_NV21:
        strcpy(format_tag, "nv21");
        caps_format = "NV21";
        break;
    case V4L2_PIX_FMT_YUYV:
        strcpy(format_tag, "yuyv");
        caps_format = "YUYV";
        break;
    case V4L2_PIX_FMT_UYVY:
        strcpy(format_tag, "uyvy");
        caps_format = "UYVY";
        break;
    case V4L2_PIX_FMT_RGB24:
        strcpy(format_tag, "rgb24");
        caps_format = "RGB";
        break;
    case V4L2_PIX_FMT_BGR24:
        strcpy(format_tag, "bgr24");
        caps_format = "BGR";
        break;
    default:
        printf("不支持的像素格式 0x%08x（%c%c%c%c）\n",
               pixel_format,
               (int)(pixel_format & 0xff),
               (int)((pixel_format >> 8) & 0xff),
               (int)((pixel_format >> 16) & 0xff),
               (int)((pixel_format >> 24) & 0xff));
        printf("可先用 v4l2-ctl -d /dev/video0 --list-formats-ext 看支持哪些格式\n");
        return 1;
    }

    printf("设备: %s (%s)\n", device_path,
           (const char *)device_capability.card);

    if (is_multi_plane)
        printf("接口: 多平面设备 (MPLANE), 共 %u 个平面\n", plane_count);
    else
        printf("接口: 单平面设备\n");

    printf("格式: %u x %u, 每行 %u 字节, %u fps, 像素格式 %s\n",
           frame_width, frame_height, line_length, frame_rate, format_tag);
    printf("计划采集 %lu 帧，存到 %s/\n\n", frame_limit, output_directory);

    mkdir(output_directory, 0755);

    /* ================================================================
     * 4. 申请帧内存（REQBUFS）
     *    注意是"申请"，不是"分配"：具体多少块、每块多大，都由驱动说了算。
     *    我们请求 4 块，驱动可能只给 2 块（帧内存宝贵时）。
     *    申请完之后，这些内存还在内核里，我们还没有访问权 ——
     *    下一步 mmap 才能拿到用户态指针。
     * ================================================================ */
    memset(&buffer_request, 0, sizeof buffer_request);
    buffer_request.count = FRAME_BUFFER_COUNT;
    buffer_request.type = capture_type;
    buffer_request.memory = V4L2_MEMORY_MMAP;

    if (ioctl(video_fd, VIDIOC_REQBUFS, &buffer_request) < 0) {
        perror("VIDIOC_REQBUFS");
        return 1;
    }

    /* ================================================================
     * 5. 查询 + 映射 + 入队
     *    对每一块内存做三件事：
     *      a) QUERYBUF：问内核"这块内存在你的地址空间里什么位置、多大"
     *      b) mmap    ：把它映射到本进程，拿到可以直接读写的指针
     *      c) QBUF    ：还给驱动，让它能往里面写第一帧
     *    a 和 b 是"拿到内存"，c 是"交出去" —— 顺序不能反。
     * ================================================================ */
    for (index = 0; index < buffer_request.count; index++) {
        struct v4l2_buffer video_buffer;
        struct v4l2_plane plane_list[VIDEO_MAX_PLANES];
        size_t memory_size;
        off_t memory_offset;

        if (index >= FRAME_BUFFER_COUNT)
            break;

        memset(&video_buffer, 0, sizeof video_buffer);
        memset(plane_list, 0, sizeof plane_list);

        video_buffer.type = capture_type;
        video_buffer.memory = V4L2_MEMORY_MMAP;
        video_buffer.index = index;

        if (is_multi_plane) {
            video_buffer.m.planes = plane_list;
            video_buffer.length = plane_count;
        }

        if (ioctl(video_fd, VIDIOC_QUERYBUF, &video_buffer) < 0) {
            perror("VIDIOC_QUERYBUF");
            return 1;
        }

        if (is_multi_plane) {
            memory_size = plane_list[0].length;
            memory_offset = plane_list[0].m.mem_offset;
        } else {
            memory_size = video_buffer.length;
            memory_offset = video_buffer.m.offset;
        }

        /*
         * MAP_SHARED 是必须的：只有共享映射，驱动写的和你读的才是同一块
         * 物理内存；用 MAP_PRIVATE 会变成写时复制，你永远读不到新帧。
         */
        frame_memory_size[index] = memory_size;
        frame_memory[index] = mmap(NULL, memory_size,
                                   PROT_READ | PROT_WRITE,
                                   MAP_SHARED, video_fd, memory_offset);
        if (frame_memory[index] == MAP_FAILED) {
            perror("mmap");
            return 1;
        }

        give_buffer_back(index);    /* 映射好就立刻还给驱动，让它开始填 */
    }

    /* ================================================================
     * 6. 开始采集（STREAMON）
     *    前一步已经把 4 块内存全还给驱动了，这一步是"下令开工"。
     *    执行完这一句，驱动就开始往空闲内存里写图像数据。
     * ================================================================ */
    if (ioctl(video_fd, VIDIOC_STREAMON, &capture_type) < 0) {
        perror("VIDIOC_STREAMON");
        return 1;
    }

    /* ================================================================
     * 7. 主循环：采够 frame_limit 帧就停
     *    每一轮的顺序是固定的：等 → 取 → 用 → 还，四步缺一不可。
     * ================================================================ */
    while (frame_count < frame_limit) {
        struct pollfd frame_watcher;
        unsigned buffer_index;
        size_t frame_size;
        int wait_result;

        frame_watcher.fd = video_fd;
        frame_watcher.events = POLLIN;
        frame_watcher.revents = 0;

        /* 等驱动把一帧数据准备好。
         * 用 poll 而不是死循环查，是因为 poll 会把本进程挂起，
         * 期间不占 CPU；1000ms 只是超时上限，防止意外情况下永久卡住。 */
        wait_result = poll(&frame_watcher, 1, 1000);
        if (wait_result < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }
        if (wait_result == 0)
            continue;

        if (get_ready_frame(&buffer_index, &frame_size) < 0)
            break;

        frame_count++;
        save_raw_frame(output_directory, frame_count, format_tag,
                       frame_width, frame_height,
                       frame_memory[buffer_index], frame_size);

        /* 用完立刻还回去。注意：就算上面 save 失败、就算你想跳过这一帧，
         * 这一句也必须执行，否则驱动很快就没有空闲内存可写。 */
        give_buffer_back(buffer_index);
    }

    /* ================================================================
     * 8. 收尾
     *    顺序也很讲究：先停采集，再解除映射，最后关设备。
     *    如果还在采集就 munmap，驱动可能正往那块内存里写，行为未定义。
     * ================================================================ */
    ioctl(video_fd, VIDIOC_STREAMOFF, &capture_type);   /* 让驱动停手 */

    for (index = 0; index < FRAME_BUFFER_COUNT; index++) {
        if (frame_memory[index] != NULL)
            munmap(frame_memory[index], frame_memory_size[index]);
    }
    close(video_fd);                                    /* 关掉设备节点 */

    printf("\n采集结束，共 %lu 帧\n", frame_count);

    if (frame_count == 0)
        return 0;

    /* ================================================================
     * 9. 交出接力棒
     *    摄像头的事到此为止。下面把刚才采集时得到的参数打包成一个结构体，
     *    交给 gst_convert 模块去转 jpg —— 本文件不再碰 GStreamer。
     *
     *    用结构体传参而不是 9 个位置参数，是因为这样每个值是什么一目了然，
     *    以后加参数也不用改函数签名。
     * ================================================================ */

    memset(&convert_options, 0, sizeof convert_options);
    convert_options.directory       = output_directory;
    convert_options.width           = frame_width;
    convert_options.height          = frame_height;
    convert_options.format_tag      = format_tag;
    convert_options.caps_format     = caps_format;
    convert_options.frame_rate      = frame_rate;
    convert_options.brightness      = IMAGE_BRIGHTNESS;
    convert_options.contrast        = IMAGE_CONTRAST;
    convert_options.quality         = JPEG_QUALITY;
    convert_options.keep_last_files = KEEP_LAST_FILES;
    convert_options.convert_now     = convert_now;

    if (gst_convert_raw_frames_to_jpg(&convert_options) == 0) {
        if (convert_now)
            gst_remove_raw_frames(output_directory);
    }

    return 0;
}