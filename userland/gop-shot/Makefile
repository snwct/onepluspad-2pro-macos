# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb, adapted for XN242.
OUT ?= build
CC ?= clang
CFLAGS += -std=c11 -Wall -Wextra -Werror
all: $(OUT)/gop-shot
$(OUT)/gop-shot: gop-shot.c UbwcDecode.m Pixels.h GopShot.h
	mkdir -p "$(OUT)"
	$(CC) $(CFLAGS) -D_DARWIN_C_SOURCE -O2 -arch arm64 -mmacosx-version-min=13.0 -c gop-shot.c -o "$(OUT)/gop-shot.o"
	$(CC) -Wall -Wextra -Werror -fobjc-arc -O2 -arch arm64 -mmacosx-version-min=13.0 -c UbwcDecode.m -o "$(OUT)/UbwcDecode.o"
	$(CC) -arch arm64 -mmacosx-version-min=13.0 "$(OUT)/gop-shot.o" "$(OUT)/UbwcDecode.o" -framework CoreFoundation -framework CoreGraphics -framework Foundation -framework IOSurface -framework ImageIO -framework Metal -lobjc -o "$@"
