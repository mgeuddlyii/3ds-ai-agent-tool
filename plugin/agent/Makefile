# Makefile —— agent 插件（AI 操控员）
#
# 结构照 translate/Makefile：不走 3dsx.specs（会和自定义 ld 打架），
# 只 -nostartfiles + 自己的 agent.ld；入口 _start 在 boot.s，必须落在
# 0x07000100（Luma 硬编码跳转目标）。

ifeq ($(strip $(DEVKITPRO)),)
  export DEVKITPRO := E:/devkitPro
endif
ifeq ($(strip $(DEVKITARM)),)
  export DEVKITARM := $(DEVKITPRO)/devkitARM
endif

PREFIX  := $(DEVKITARM)/bin/arm-none-eabi-
CC      := $(PREFIX)gcc
LD      := $(PREFIX)gcc
G3XTOOL := $(DEVKITPRO)/tools/bin/3gxtool.exe

ARCH    := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS  := $(ARCH) -O2 -Wall -Wextra -std=gnu11 \
           -ffunction-sections -fdata-sections -fno-strict-aliasing \
           -I$(DEVKITPRO)/libctru/include \
           -I$(DEVKITPRO)/portlibs/3ds/include
ASFLAGS := $(ARCH) -I$(DEVKITPRO)/libctru/include
LDFLAGS := -nostartfiles \
           -L$(DEVKITPRO)/libctru/lib \
           -L$(DEVKITPRO)/portlibs/3ds/lib \
           -T agent.ld $(ARCH) -O2 \
           -Wl,--gc-sections -Wl,-Map,agent.map
LIBS    := -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lctru -lm

TARGET  := agent
BUILD   := build

SRCS_C  := main.c png.c lcd.c overlay.c font16.c
SRCS_S  := boot.s
OBJS    := $(addprefix $(BUILD)/,$(SRCS_C:.c=.o)) $(addprefix $(BUILD)/,$(SRCS_S:.s=.o))
HDRS    := $(wildcard *.h)

.PHONY: all clean

all: $(TARGET).3gx

$(BUILD):
	@mkdir -p $(BUILD)

# 头文件挂依赖：改 .h 必须触发重编（translate 踩过：不重编但产物照出，像改动没生效）
$(BUILD)/%.o: %.c $(HDRS) | $(BUILD)
	@echo "  CC   $<"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/%.o: %.s $(HDRS) | $(BUILD)
	@echo "  AS   $<"
	@$(CC) $(ASFLAGS) -c $< -o $@

-include $(OBJS:.o=.d)

$(TARGET).elf: $(OBJS) agent.ld
	@echo "  LD   $@"
	@$(LD) $(OBJS) $(LDFLAGS) $(LIBS) -o $@

$(TARGET).3gx: $(TARGET).elf agent.plgInfo
	@echo "  3GX  $@"
	@$(G3XTOOL) -s $< agent.plgInfo $@
	@ls -la $@

clean:
	@rm -rf $(BUILD) $(TARGET).elf $(TARGET).3gx $(TARGET).map
