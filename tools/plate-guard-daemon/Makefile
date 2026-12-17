CXX ?= g++
NCNN_DIR ?= /opt/ncnn
CXXFLAGS ?= -std=c++17 -O2 -fno-tree-vectorize -Wall -Wextra -pthread -Isrc -I$(NCNN_DIR)/include
NCNN_LIBS ?= $(NCNN_DIR)/lib/libncnn.a
LDFLAGS ?= -Wl,--dynamic-linker=/lib/ld-linux-x86-64.so.2 -static-libstdc++ -static-libgcc -pthread -ldl -lm
TEST_LDFLAGS ?= -static-libstdc++ -static-libgcc -pthread -ldl -lm

SRCS = src/main.cpp src/rtp_h264.cpp src/h264_meta.cpp src/avb_source.cpp \
       src/msdk_decoder.cpp src/png_writer.cpp src/diag_capture.cpp \
       src/preview_writer.cpp src/ipc_server.cpp \
       src/alpr_preproc.cpp src/alpr_detector.cpp

TEST_SRCS = test/test_daemon.cpp src/rtp_h264.cpp src/h264_meta.cpp \
            src/png_writer.cpp src/diag_capture.cpp src/preview_writer.cpp \
            src/alpr_preproc.cpp src/alpr_detector.cpp

all: build/plate-guard-daemon

build/plate-guard-daemon: $(SRCS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $(SRCS) $(NCNN_LIBS) $(LDFLAGS)

build/test_daemon: $(TEST_SRCS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $(TEST_SRCS) $(NCNN_LIBS) $(TEST_LDFLAGS)

test: build/test_daemon build/plate-guard-daemon
	./build/test_daemon
	@if [ -e /lib/ld-linux-x86-64.so.2 ]; then ./build/plate-guard-daemon --self-test --models-dir prebuilt/models; else /lib64/ld-linux-x86-64.so.2 ./build/plate-guard-daemon --self-test --models-dir prebuilt/models; fi

clean:
	rm -rf build

.PHONY: all test clean
