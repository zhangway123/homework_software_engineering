# ReturnService 单元测试（GTest）
#
# 用法（在 software/tests 目录执行）：
#   make test       编译并运行全部用例
#   make coverage   带 --coverage 重新编译、运行并输出 gcov 行/分支覆盖率
#   make clean      清理测试构建产物
#
# 依赖：MinGW/MSYS2 g++ 14+，以及已构建的 GoogleTest 1.14.0 静态库
#   GTEST_DIR 默认指向 ../../.tools/googletest-1.14.0-src，
#   其中 lib/libgtest.a、lib/libgtest_main.a 由 googletest 源码编译得到。

CXX      ?= g++
ROOT     := ..
GTEST_DIR ?= $(abspath $(ROOT)/../.tools/googletest-1.14.0-src)
GTEST_INC := $(GTEST_DIR)/googletest/include
GTEST_LIB := $(GTEST_DIR)/lib

CPPFLAGS := -I$(ROOT)/src -I$(GTEST_INC)
CXXFLAGS ?= -std=c++17 -Wall -Wextra -g -O0
# 仅编译 ReturnService.cpp，不依赖 WebUI 的 ws2_32，可在 Windows 与 Linux 共用
LDLIBS   := -L$(GTEST_LIB) -lgtest_main -lgtest

BUILD    := build
OBJ      := $(BUILD)/obj
BIN      := $(BUILD)/return_service_test.exe
SRC      := $(ROOT)/src/service/ReturnService.cpp
TEST_SRC := return_service_test.cpp

COV_DIR  := $(BUILD)/cov
COV_BIN  := $(BUILD)/return_service_test_cov.exe

# 集成测试：链接全部服务模块（不含 WebUI/main，保持跨平台）
INT_SRCS := $(wildcard $(ROOT)/src/service/*.cpp) $(ROOT)/src/common/Password.cpp
INT_BIN  := $(BUILD)/integration_test.exe

# 崩溃复现：float-cast-overflow 陷阱构建（Windows 本地目标，不进入 Linux CI）
SAN_DIR  := $(BUILD)/san
SAN_BIN  := $(SAN_DIR)/app_float_trap.exe
SAN_SRCS := $(wildcard $(ROOT)/src/*.cpp) $(wildcard $(ROOT)/src/common/*.cpp) \
            $(wildcard $(ROOT)/src/service/*.cpp) $(wildcard $(ROOT)/src/ui/*.cpp)

# MinGW g++ 在缺少 TMP/TEMP 时会尝试写入 C:\WINDOWS 而失败（与主 Makefile 一致）
ifeq ($(strip $(TMP)),)
TMP := $(CURDIR)/build/tmp
NEED_TMP_DIR := build/tmp
endif
ifeq ($(strip $(TEMP)),)
TEMP := $(CURDIR)/build/tmp
NEED_TMP_DIR := build/tmp
endif
export TMP TEMP

.PHONY: all test integration coverage clean sanitize-build crash-repro

all: test

$(OBJ)/ReturnService.o: $(SRC)
	@mkdir -p $(OBJ) $(NEED_TMP_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(OBJ)/return_service_test.o: $(TEST_SRC)
	@mkdir -p $(OBJ) $(NEED_TMP_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(BIN): $(OBJ)/ReturnService.o $(OBJ)/return_service_test.o
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDLIBS)

test: $(BIN)
	./$(BIN) --gtest_color=no

$(INT_BIN): integration_test.cpp $(INT_SRCS)
	@mkdir -p $(BUILD) $(NEED_TMP_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) integration_test.cpp $(INT_SRCS) -o $@ $(LDLIBS)

integration: $(INT_BIN)
	./$(INT_BIN) --gtest_color=no

$(SAN_BIN): $(SAN_SRCS)
	@mkdir -p $(SAN_DIR) $(NEED_TMP_DIR)
	$(CXX) $(CXXFLAGS) -I$(ROOT)/src -fsanitize=float-cast-overflow \
	  -fsanitize-undefined-trap-on-error $(SAN_SRCS) -o $@ -lws2_32

sanitize-build: $(SAN_BIN)

crash-repro: $(SAN_BIN)
	python crash_repro.py --exe $(SAN_BIN)

$(COV_DIR)/ReturnService.o: $(SRC)
	@mkdir -p $(COV_DIR) $(NEED_TMP_DIR)
	$(CXX) $(CXXFLAGS) --coverage $(CPPFLAGS) -c $< -o $@

$(COV_DIR)/return_service_test.o: $(TEST_SRC)
	@mkdir -p $(COV_DIR) $(NEED_TMP_DIR)
	$(CXX) $(CXXFLAGS) --coverage $(CPPFLAGS) -c $< -o $@

$(COV_BIN): $(COV_DIR)/ReturnService.o $(COV_DIR)/return_service_test.o
	$(CXX) $(CXXFLAGS) --coverage $^ -o $@ $(LDLIBS)

coverage: $(COV_BIN)
	./$(COV_BIN) --gtest_color=no
	gcov -b -c -o $(COV_DIR) $(COV_DIR)/ReturnService.o

clean:
	rm -rf $(BUILD)
