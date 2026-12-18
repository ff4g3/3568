#ifndef DEMO0_QT_UI_H
#define DEMO0_QT_UI_H

/* 只有 C++ 编译器需要 extern "C"，让两种语言使用同样的函数名链接。 */
#ifdef __cplusplus
extern "C" {
#endif

int qt_run(int argc, char **argv);   /* 在 qt_ui.cpp 实现，供 main.c 调用 */
int demo_should_stop(void);         /* 在 main.c 实现，供 Qt 定时器调用 */

#ifdef __cplusplus
}
#endif
#endif
