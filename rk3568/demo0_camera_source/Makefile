# KICKPI Ubuntu 20.04 板端编译。make 生成 Qt 版，make demo0_camera 生成终端版。
CC ?= gcc
CXX ?= g++
PKG_CONFIG ?= pkg-config
UIC ?= uic
CFLAGS ?= -std=c11 -Wall -Wextra -g
CXXFLAGS ?= -std=c++17 -Wall -Wextra -g
OUT := build-make
SOURCES := main.c camera/capture.c gs_rtsp/gs_rtsp.c
HEADERS := camera/capture.h gs_rtsp/gs_rtsp.h
OBJECTS := $(SOURCES:%.c=$(OUT)/%.o) $(OUT)/dispaly/display.o $(OUT)/qt/qt_ui.o

.DEFAULT_GOAL := qt
.PHONY: qt clean
qt: $(OUT)/demo0_qt

# 1. 有完整开发库时直接使用系统配置。原厂板缺少三个 .pc 时走下面的备用路径。
GST := gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-allocators-1.0
HAVE_GST := $(shell $(PKG_CONFIG) --exists $(GST) && echo yes)
ifneq ($(HAVE_GST),yes)
GST := gstreamer-base-1.0 gstreamer-1.0
DEB := kickpi-build/base-dev.deb
DEV := $(OUT)/gst-dev
READY := $(DEV)/.ready
GST_INC := -I$(DEV)/usr/include/gstreamer-1.0
# 使用板上已安装的动态库。-l: 可直接指定带版本的库名。
GST_EXTRA := -l:libgstapp-1.0.so.0 -l:libgstvideo-1.0.so.0 -l:libgstallocators-1.0.so.0

# 2. 仅在首次编译或开发包变化后解包，不修改系统目录。
$(READY): $(DEB) Makefile
	$(PKG_CONFIG) --print-errors --exists 'gstreamer-1.0 = 1.18.5' gstreamer-base-1.0
	echo "772ea3a6b7351a4feecaf52d651df4c2fe95d5c2d7736c52c75e068ee389d0aa  $(DEB)" | sha256sum -c -
	mkdir -p $(DEV)
	dpkg-deb -x $(DEB) $(DEV)
	touch $@
endif

# 3. Qt 的界面文件由 uic 转换成 C++ 头文件。
$(OUT)/ui_mainwindow.h: qt/mainwindow.ui Makefile
	mkdir -p $(@D)
	$(UIC) $< -o $@

# 4. C 模块单独用 C 编译器编译，-MMD 记录头文件依赖。
$(OUT)/%.o: %.c Makefile $(READY)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DWITH_QT -pthread -fPIC -MMD -MP $(GST_INC) \
		$$($(PKG_CONFIG) --cflags $(GST)) -c $< -o $@

# 5. Qt 界面使用 C++ 编译，最后由 C++ 编译器链接整个程序。
$(OUT)/qt/qt_ui.o: qt/qt_ui.cpp $(OUT)/ui_mainwindow.h Makefile
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DWITH_QT -fPIC -MMD -MP -I$(OUT) \
		$$($(PKG_CONFIG) --cflags Qt5Widgets) -c $< -o $@

$(OUT)/demo0_qt: $(OBJECTS)
	$(CXX) $(LDFLAGS) -pthread -o $@ $^ $(GST_EXTRA) \
		$$($(PKG_CONFIG) --libs $(GST) Qt5Widgets) $(LDLIBS)

# 6. 保留原来的纯 C 终端版，不依赖 Qt。
demo0_camera: $(SOURCES) $(HEADERS) Makefile $(READY)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $(GST_INC) $$($(PKG_CONFIG) --cflags $(GST)) \
		$(SOURCES) $(LDFLAGS) -o $@ $(GST_EXTRA) $$($(PKG_CONFIG) --libs $(GST)) $(LDLIBS)

-include $(OBJECTS:.o=.d)
clean:
	$(RM) demo0_camera
	$(RM) -r build-make
