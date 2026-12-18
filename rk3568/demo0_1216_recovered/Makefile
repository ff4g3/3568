# Relink the original AArch64 objects using runtime SONAMEs on the board.
GST = -l:libgstapp-1.0.so.0 -l:libgstvideo-1.0.so.0 -l:libgstbase-1.0.so.0 -l:libgstreamer-1.0.so.0 -l:libgobject-2.0.so.0 -l:libglib-2.0.so.0
QT = -l:libQt5Widgets.so.5 -l:libQt5Gui.so.5 -l:libQt5Core.so.5
.PHONY: all
all: demo0_qt demo0_camera
demo0_qt: qt/main.o qt/capture.o qt/display.o qt/gs_rtsp.o qt/qt_ui.o
	$(CXX) -no-pie -pthread -o $@ $^ $(QT) $(GST)
demo0_camera: cli/main.o cli/capture.o cli/gs_rtsp.o
	$(CC) -no-pie -pthread -o $@ $^ $(GST)
