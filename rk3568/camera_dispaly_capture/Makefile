# ===========================================================================
# Makefile —— 编译 v4l2_min（两个源文件）
#
#   make            编译，生成 v4l2_min
#   make run        编译并运行
#   make run DEV=/dev/video11   指定设备
#   make clean      删除生成的文件
#
# 在 RK3568 板子上原生编译：什么都不用改。
# 交叉编译：make CC=aarch64-linux-gnu-gcc
# ===========================================================================

CC       = gcc
CFLAGS   = -O2 -Wall -Wextra
LDFLAGS  =

TARGET   = v4l2_min
SOURCES  = v4l2_min.c gst_convert.c
HEADERS  = gst_convert.h
DEV     ?= /dev/video0

$(TARGET): $(SOURCES) $(HEADERS)
	$(CC) $(CFLAGS) -o $(TARGET) $(SOURCES) $(LDFLAGS)

all: $(TARGET)

run: $(TARGET)
	./$(TARGET) $(DEV)

clean:
	rm -f $(TARGET)

.PHONY: all run clean