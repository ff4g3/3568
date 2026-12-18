#ifndef DEMO0_DISPLAY_H
#define DEMO0_DISPLAY_H

#include <stdint.h>

/* 5 英寸竖屏为 720×1280，预览区域按 16:9 分配 720×405。
 * 这两个参数控制本地预览，摄像头与推流仍使用实际采集分辨率。 */
#define DISPLAY_WIDTH       720
#define DISPLAY_HEIGHT      405
#define DISPLAY_INTERVAL_MS 33   /* Qt 检查新画面的时间间隔 */

#ifdef __cplusplus
extern "C" {
#endif

/* 只声明元素类型，Qt 一侧不必包含 GStreamer 的头文件。 */
struct _GstElement;

/* 主线程建管线时调用一次。成功返回 0，失败返回 -1。 */
int display_attach(struct _GstElement *pipeline, struct _GstElement *tee);

/* Qt 主线程提供一幅 DISPLAY_WIDTH × DISPLAY_HEIGHT 的 RGB888 图像。
 * stride 是目标图像每行的字节数。返回 1 表示画面已更新，0 表示暂时无新帧，
 * -1 表示布局或映射出错。函数返回后 Qt 独立拥有像素。 */
int display_read(uint8_t *pixels, int stride);

/* Qt 定时器停止、管线切到 NULL 后调用。 */
void display_close(void);

#ifdef __cplusplus
}
#endif
#endif
