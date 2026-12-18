/* 这个文件没有第二个 main。Qt 在 C 主线程里运行。 */
#include "qt_ui.h"
#include "ui_mainwindow.h"   // 由 CMake 调用 uic 生成，无需手写
#include <QApplication>
#include <QTimer>
#include <QImage>
#include <QPixmap>
#include <QSizePolicy>
#include "../dispaly/display.h"

int qt_run(int argc, char **argv)
{
    // 1. 创建 Qt 应用和窗口，把 Designer 里的控件装入窗口。
    QApplication app(argc, argv);
    QWidget window;
    Ui::MainWindow ui;
    ui.setupUi(&window);

    // 2. 退出按钮只负责关窗，main.c 负责停止采集和释放管线。
    QObject::connect(ui.exitButton, &QPushButton::clicked, &window, &QWidget::close);

    // 3. 让 Qt 自己保存像素。不要把摄像头即将重新入队的地址交给 QLabel。
    QImage image(DISPLAY_WIDTH, DISPLAY_HEIGHT, QImage::Format_RGB888);
    if (image.isNull()) {
        qWarning("Cannot allocate preview image");
        return 1;
    }
    ui.videoArea->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);

    // 4. 在 GUI 主线程取最新画面。没有新帧时立即返回，退出按钮仍可响应。
    QTimer preview;
    bool firstFrame = true;
    QObject::connect(&preview, &QTimer::timeout, &window, [&]() {
        if (demo_should_stop())
            return;
        int result = display_read(image.bits(), static_cast<int>(image.bytesPerLine()));
        if (result < 0) {
            app.exit(1);
            return;
        }
        if (result == 0)
            return;

        // 5. 正常全屏时直接显示。窗口较小时保持宽高比，避免拉伸。
        QPixmap pix = QPixmap::fromImage(image);
        if (pix.size() != ui.videoArea->size())
            pix = pix.scaled(ui.videoArea->size(), Qt::KeepAspectRatio, Qt::FastTransformation);
        ui.videoArea->setPixmap(pix);
        if (firstFrame) {
            ui.statusLabel->setText(QStringLiteral("已收到摄像头画面，预览尺寸 %1 × %2")
                                    .arg(image.width()).arg(image.height()));
            firstFrame = false;
        }
    });
    preview.start(DISPLAY_INTERVAL_MS);

    // 6. Qt 接管了主线程的等待循环。通过定时器检查 Ctrl+C 或工作线程的停止请求。
    QTimer monitor;
    QObject::connect(&monitor, &QTimer::timeout, &window, [&window]() {
        if (demo_should_stop())
            window.close();
    });
    monitor.start(100);

    // 7. 板端用 --fullscreen 适配整个桌面，也可在电脑上用普通窗口改布局。
    if (app.arguments().contains("--fullscreen"))
        window.showFullScreen();
    else
        window.show();

    // --test 用来练习自动关窗，和点击退出按钮共用窗口关闭流程。
    if (app.arguments().contains("--test"))
        QTimer::singleShot(2000, &window, &QWidget::close);

    // 8. 退出事件循环后，局部定时器随函数返回销毁，不再读取 appsink。
    // 窗口关闭后 app.exec() 返回，main.c 继续回收工作线程。
    return app.exec();
}
