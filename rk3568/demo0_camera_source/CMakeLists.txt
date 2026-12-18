cmake_minimum_required(VERSION 3.10)
project(demo0_camera LANGUAGES C CXX)

# 入口用 C11，界面用 C++。Qt 的 uic 会从 .ui 自动生成 ui_mainwindow.h。
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_AUTOUIC ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
    gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-allocators-1.0)
find_package(QT NAMES Qt5 Qt6 REQUIRED COMPONENTS Widgets)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Widgets)

add_executable(demo0_qt
    main.c
    camera/capture.c camera/capture.h
    gs_rtsp/gs_rtsp.c gs_rtsp/gs_rtsp.h
    dispaly/display.c dispaly/display.h
    qt/qt_ui.cpp qt/qt_ui.h qt/mainwindow.ui)
target_compile_definitions(demo0_qt PRIVATE WITH_QT)
target_link_libraries(demo0_qt PRIVATE Threads::Threads PkgConfig::GST Qt${QT_VERSION_MAJOR}::Widgets)

