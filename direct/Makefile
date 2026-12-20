PS5_PAYLOAD_SDK ?= $(HOME)/ps5-payload-sdk
NDK ?= $(HOME)/Android/Sdk/ndk/27.2.12479018
ANDROID_CC ?= $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
ANDROID_STRIP ?= $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
PROSPERO_CC ?= $(PS5_PAYLOAD_SDK)/bin/prospero-clang

CAP_ROOT := third_party/prospero_capture
CAP_SRCS := $(CAP_ROOT)/src/platform/ps5/capture.c \
            $(CAP_ROOT)/src/platform/ps5/ra_resolve.c \
            $(CAP_ROOT)/src/platform/ps5/diag.c \
            $(CAP_ROOT)/src/platform/ps5/pad.c \
            $(CAP_ROOT)/src/platform/ps5/profile_seat.c \
            $(CAP_ROOT)/src/platform/ps5/console_users.c \
            $(CAP_ROOT)/src/platform/ps5/user_service.c
CAP_INCS := -I. -I../ps5 -I$(CAP_ROOT)/src -I$(CAP_ROOT)/src/platform/ps5

all: test_direct_proto ps5_direct_disp.elf tablet/ps5disp_direct_daemon-aarch64

test_direct_proto: test_direct_proto.c ps5disp_direct_proto.h
	cc -O2 -g -Wall -Wextra -Werror -std=c11 -fsanitize=address,undefined -o $@ test_direct_proto.c
	./$@

ps5_direct_disp.elf: ps5_direct_disp.c ps5disp_direct_proto.h ../ps5/ps5_usb.c ../ps5/ps5_usb.h $(CAP_SRCS)
	$(PROSPERO_CC) -O2 -g -Wall -Wextra -std=c11 $(CAP_INCS) -o $@ ps5_direct_disp.c ../ps5/ps5_usb.c $(CAP_SRCS) -lSceUserService -lpthread

tablet/ps5disp_direct_daemon-aarch64: tablet/ps5disp_direct_daemon.c tablet/dualsense_hidraw.c tablet/dualsense_hidraw.h ps5disp_direct_proto.h ../tablet/ffs_gadget.c ../tablet/ffs_aio.c ../common/ps5disp_crc32.c
	$(ANDROID_CC) -O2 -g -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -I. -I../tablet -I../common -o $@ tablet/ps5disp_direct_daemon.c tablet/dualsense_hidraw.c ../tablet/ffs_gadget.c ../tablet/ffs_aio.c ../common/ps5disp_crc32.c
	$(ANDROID_STRIP) --strip-unneeded $@

clean:
	rm -f test_direct_proto ps5_direct_disp.elf tablet/ps5disp_direct_daemon-aarch64

.PHONY: all clean
