# ESP32SerialConsole firmware - convenience targets.
#
# Building, testing and flashing all run through this Makefile; ESP-IDF and
# the test harnesses do the work.
#
# Prerequisites:
#   - ESP-IDF 5.x: set IDF_PATH (and IDF_TOOLS_PATH when the tools live
#     outside ~/.espressif); the esp32 toolchain installed.
#   - 'qemu' / 'test-qemu': python $IDF_PATH/tools/idf_tools.py install
#     qemu-xtensa (see test/qemu/conftest.py for the libslirp note).
#   - 'test-host': system g++ (C++20) and cmake.
#
# Variables:
#   BUILD_DIR   build directory            (default: build)
#   FLASH_PORT  serial port for flash/monitor (default: /dev/ttyUSB0)

ifeq ($(IDF_PATH),)
$(error IDF_PATH is not set - point it at your ESP-IDF checkout)
endif

BUILD_DIR  ?= build
FLASH_PORT ?= /dev/ttyUSB0

IDF_RUN = bash -c 'source "$(IDF_PATH)/export.sh" >/dev/null 2>&1 && idf.py -B "$(BUILD_DIR)" $(1)'

.PHONY: all build test test-host test-qemu flash monitor flash-monitor qemu clean size

all: build

## Build the firmware (idf.py build).
build:
	@$(call IDF_RUN,build)

## Host unit tests (Catch2, pure cores; no ESP-IDF).
test-host:
	cmake -S test/host -B test/host/build -DCMAKE_BUILD_TYPE=Debug
	cmake --build test/host/build -j4
	./test/host/build/host_tests

## Fast test gate: host unit tests.
test: test-host

## QEMU smoke tests (builds the test images itself; see test/qemu/).
test-qemu:
	python3 -m pytest test/qemu -v

## Flash the board via the PROG header (3.3 V adapter) and start the monitor.
flash-monitor:
	@$(call IDF_RUN,-p $(FLASH_PORT) flash monitor)

## Flash only.
flash:
	@$(call IDF_RUN,-p $(FLASH_PORT) flash)

## Monitor only.
monitor:
	@$(call IDF_RUN,-p $(FLASH_PORT) monitor)

## Run the firmware under QEMU (OpenCores Ethernet, SSH on host port 2222).
qemu:
	@$(call IDF_RUN,qemu --qemu-extra-args "-nic user,model=open_eth,hostfwd=tcp::2222-:22")

## Image sizes.
size:
	@$(call IDF_RUN,size components)

## Remove build artifacts (keeps the QEMU test keys in test/qemu/run/).
clean:
	rm -rf $(BUILD_DIR) test/host/build test/qemu/build