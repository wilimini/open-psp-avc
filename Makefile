PSPDEV ?= /opt/pspdev
PSPSDK  = $(PSPDEV)/psp/sdk
CC      = $(PSPDEV)/bin/psp-gcc
AR      = $(PSPDEV)/bin/psp-ar
FIXUP   = $(PSPDEV)/bin/psp-fixup-imports
PRXGEN  = $(PSPDEV)/bin/psp-prxgen
BUILD_EXPORTS = $(PSPDEV)/bin/psp-build-exports

PPA_HP  ?= /home/liu/pmplayer-advance-hp

CFLAGS  = -O2 -G0 -Wall -Wextra -Wno-unused-parameter -std=gnu99 \
          -ffunction-sections -fdata-sections \
          -fno-tree-loop-distribute-patterns -fno-builtin \
          -D_PSP_FW_VERSION=660 -D__PSP__ \
          -Iinclude -Isrc -Ibuild/me_inc -I$(PSPSDK)/include \
          -I$(PPA_HP)/hp_decoder/decoder/me \
          -I$(PPA_HP)/third_party/psp-media-engine-custom-core

LDFLAGS = -G0 -nostdlib -L$(PSPSDK)/lib \
          -Wl,-q,-T$(PSPSDK)/lib/linkfile.prx -Wl,-zmax-page-size=128 \
          -Wl,--gc-sections -Wl,-u,__library_exports

LIBS    = -lpsppower -lpspkernel -lpspsdk -lpspmodinfo -lgcc

LIB_SRCS = src/avc_edram.c src/avc_bs.c src/avc_headers.c \
           src/avc_dpb.c src/avc_slice_hw.c src/open_avc.c
LIB_OBJS = $(patsubst src/%.c,build/%.o,$(LIB_SRCS))

ME_RT_OBJS = build/custom_core_runtime.o build/me-lib.o build/syscon_avc_stub.o

all: build/libopen_psp_avc.a build/hw_verify.prx

build:
	mkdir -p build/me_inc
	ln -sfn "$(abspath $(PPA_HP)/third_party/psp-media-engine-custom-core)" build/me_inc/me-core-mapper

build/%.o: src/%.c include/open_avc.h src/avc_asic.h src/avc_internal.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/libopen_psp_avc.a: $(LIB_OBJS)
	$(AR) rcs $@ $^

build/custom_core_runtime.o: $(PPA_HP)/hp_decoder/decoder/me/custom_core_runtime.c | build
	$(CC) $(CFLAGS) -c $< -o $@

build/me-lib.o: $(PPA_HP)/third_party/psp-media-engine-custom-core/me-lib.c | build
	$(CC) $(CFLAGS) -c $< -o $@

build/syscon_avc_stub.o: $(PPA_HP)/hp_decoder/decoder/me/syscon_avc_stub.S | build
	$(CC) $(CFLAGS) -c $< -o $@

build/hw_verify_exports.c: tests/hw_verify.exp | build
	$(BUILD_EXPORTS) -b $< > $@

build/hw_verify_exports.o: build/hw_verify_exports.c
	$(CC) $(CFLAGS) -c $< -o $@

build/hw_verify.o: tests/hw_verify.c include/open_avc.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/hw_verify.elf: build/hw_verify.o build/hw_verify_exports.o build/libopen_psp_avc.a $(ME_RT_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LIBS) -o $@

build/hw_verify.prx: build/hw_verify.elf
	$(FIXUP) $<
	$(PRXGEN) $< $@

test:
	gcc -O2 -Wall -Wextra -Wno-int-to-pointer-cast -Iinclude -Isrc \
		tests/host_dpb_test.c src/avc_dpb.c src/avc_edram.c -o /tmp/open_avc_host_test
	/tmp/open_avc_host_test
	rm -f /tmp/open_avc_host_test

clean:
	rm -rf build

.PHONY: all test clean
