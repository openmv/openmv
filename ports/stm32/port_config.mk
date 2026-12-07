# SPDX-License-Identifier: MIT
#
# Copyright (C) 2013-2024 OpenMV, LLC.
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
# THE SOFTWARE.

# Set startup and system files for CMSIS Makefile.
SYSTEM      ?= st/system_stm32
LDSCRIPT    ?= stm
STARTUP     ?= st/startup_$(shell echo $(MCU) | tr '[:upper:]' '[:lower:]')
MCU_SERIES  := $(shell echo $(MCU) | cut -c6-7 | tr '[:upper:]' '[:lower:]')
MCU_SERIES_UPPER := $(shell echo $(MCU_SERIES) | tr '[:lower:]' '[:upper:]')
MCU_LOWER   := $(shell echo $(MCU) | tr '[:upper:]' '[:lower:]')
HAL_DIR     := lib/stm32/$(MCU_SERIES)
CMSIS_INC   := st

STLDR_DIR = $(SDK_DIR)/stcubeprog/bin/ExternalLoader/

ifeq ($(MCU_SERIES),$(filter $(MCU_SERIES),n6))
STEDGEAI_ARGS ?= --stedge-args "--target stm32n6"
endif

ROMFS_IMAGE := $(FW_DIR)/romfs.stamp
ROMFS_CONFIG := $(OMV_BOARD_CONFIG_DIR)/romfs_config.json

# Compiler Flags
CFLAGS += -std=gnu11 \
          -Wall \
          -Werror \
          -Warray-bounds \
          -nostartfiles \
          -fdata-sections \
          -ffunction-sections \
          -fno-inline-small-functions \
          -fsingle-precision-constant \
          -Wdouble-promotion \
          -mthumb \
          -mcpu=$(CPU) \
          -mtune=$(CPU) \
          -mfpu=$(FPU) \
          -mfloat-abi=hard

CFLAGS += -D$(MCU) \
          -D$(TARGET) \
          -D__VFP_FP__ \
          -DUSE_FULL_LL_DRIVER \
          -DHSE_VALUE=$(OMV_HSE_VALUE)\
          -DOMV_CPU_FREQ_HZ=$(CPU_FREQ_HZ) \
          -DOMV_VTOR_BASE=$(OMV_FIRM_ADDR) \
          -DCMSIS_MCU_H='<$(MCU_LOWER).h>' \
          -DOMV_NOSYS_STUBS_ENABLE=1 \
          -DCFG_TUD_TASK_QUEUE_SZ=128 \
          -DSTM32_HAL_H='<stm32$(MCU_SERIES)xx_hal.h>' \
          $(OMV_BOARD_CFLAGS)

# Linker Flags
LDFLAGS = -mthumb \
          -mcpu=$(CPU) \
          -mfpu=$(FPU) \
          -mfloat-abi=hard \
          -mabi=aapcs-linux \
          -Wl,--print-memory-usage \
          -Wl,--gc-sections \
          -Wl,-T$(BUILD)/$(LDSCRIPT).lds \
          -Wl,-Map=$(BUILD)/$(FIRMWARE).map

ifeq ($(OMV_USB_STACK_TINYUSB), 1)
LDFLAGS += -Wl,--wrap=mp_hal_stdio_poll \
           -Wl,--wrap=mp_hal_stdout_tx_strn
else
LDFLAGS += -Wl,--wrap=usbd_cdc_control \
           -Wl,--wrap=usbd_cdc_receive \
           -Wl,--wrap=mp_os_dupterm_rx_chr \
           -Wl,--wrap=mp_hal_stdout_tx_strn
endif

# The Cortex-M7 data cache needs DMA regions aligned to their size for the MPU.
ifeq ($(CPU),cortex-m7)
LDSCRIPT_FLAGS += -DOMV_DMA_MPU_ALIGN
endif

ifneq ($(OMV_RAMFUNC_OBJS),)
LDSCRIPT_FLAGS += -DOMV_RAMFUNC_EXC="$(addprefix *,$(OMV_RAMFUNC_OBJS))"
LDSCRIPT_FLAGS += -DOMV_RAMFUNC_INC="$(foreach obj,$(OMV_RAMFUNC_OBJS),*$(obj)(.text.* .rodata.*);)"
endif


OMV_CFLAGS += -I$(TOP_DIR)
OMV_CFLAGS += -I$(TOP_DIR)/modules
OMV_CFLAGS += -I$(TOP_DIR)/$(LIBPDM_DIR)
OMV_CFLAGS += -I$(TOP_DIR)/$(NEMA_DIR)/include
OMV_CFLAGS += -I$(OMV_BOARD_CONFIG_DIR)

MPY_CFLAGS += -DMICROPY_VFS_FAT=1
MPY_CFLAGS += -DMICROPY_STREAMS_POSIX_API=1

MPY_CFLAGS += -I$(MP_BOARD_CONFIG_DIR)
MPY_CFLAGS += -I$(TOP_DIR)/$(MICROPY_DIR)/ports/stm32
MPY_CFLAGS += -I$(TOP_DIR)/$(MICROPY_DIR)/ports/stm32/tinyusb_port
MPY_CFLAGS += -I$(TOP_DIR)/$(MICROPY_DIR)/ports/stm32/usbdev/core/inc
MPY_CFLAGS += -I$(TOP_DIR)/$(MICROPY_DIR)/ports/stm32/usbdev/class/inc

MPY_MKARGS += CFLAGS_EXTRA="-std=gnu11"
MPY_MKARGS += STM32LIB_CMSIS_DIR=$(TOP_DIR)/$(CMSIS_DIR)
MPY_MKARGS += STM32LIB_HAL_DIR=$(TOP_DIR)/$(HAL_DIR)

CFLAGS += $(HAL_CFLAGS) $(MPY_CFLAGS) $(OMV_CFLAGS)

MPY_LIB_EXCLUDE = ! -name 'resethandler*' ! -name 'powerctrlboot.*' ! -name 'ulpi.*'

# Firmware objects from .mk files.
include lib/cmsis/cmsis.mk
include lib/stm32/stm32.mk
include common/common.mk
include protocol/protocol.mk
include drivers/drivers.mk
include lib/imlib/imlib.mk
include lib/apriltag/apriltag.mk
include lib/fusion.mk
include lib/tflm/tflm.mk
include lib/stai/stai.mk
include ports/ports.mk
include common/micropy.mk

# Libraries
ifeq ($(MICROPY_PY_AUDIO), 1)
LIBS += $(TOP_DIR)/$(LIBPDM_DIR)/libPDMFilter_CM7_GCC_wc32.a
endif

ifeq ($(MCU_SERIES),$(filter $(MCU_SERIES),n6))
LIBS += $(TOP_DIR)/$(NEMA_DIR)/lib/libnemagfx-$(CPU)+fp.a
endif

ifeq ($(MICROPY_PY_ML_TFLM), 1)
# TFLM_PROFILE=1 links the library variant that keeps the per-op profiler hooks.
ifeq ($(TFLM_PROFILE), 1)
LIBS += $(TOP_DIR)/$(TENSORFLOW_DIR)/libtflm/lib/libtflm-$(CPU)+fp-release_with_logs.a
else
LIBS += $(TOP_DIR)/$(TENSORFLOW_DIR)/libtflm/lib/libtflm-$(CPU)+fp-release.a
endif
endif

ifeq ($(CUBEAI), 1)
include $(TOP_DIR)/$(CUBEAI_DIR)/cube.mk
endif

###################################################
all: $(ROMFS_IMAGE)
ifeq ($(OMV_ENABLE_BL), 1)
	$(SIZE) $(FW_DIR)/$(BOOTLOADER).elf
endif
	$(SIZE) $(FW_DIR)/$(FIRMWARE).elf

# This target builds the firmware.
$(FIRMWARE): $(OMV_FIRM_OBJ)
	$(ECHO) "GEN linker script"
	$(PYTHON) $(TOOLS_DIR)/$(GENLINK) --board $(TARGET) \
        --ldscript ports/$(PORT)/$(LDSCRIPT).ld.S -- $(LDSCRIPT_FLAGS) > $(BUILD)/$(LDSCRIPT).lds
	$(CC) $(LDFLAGS) $(OMV_FIRM_OBJ) -o $(FW_DIR)/$(FIRMWARE).elf $(LIBS) -lm
	$(OBJCOPY) -Obinary $(FW_DIR)/$(FIRMWARE).elf $(FW_DIR)/$(FIRMWARE).bin
ifeq ($(OMV_ENABLE_BL), 1)
	# Pad the bootloader binary with 0xFF up to the firmware start.
	$(OBJCOPY) -I binary -O binary --pad-to $$(($(OMV_FIRM_ADDR) - $(OMV_FIRM_BASE))) \
        --gap-fill 0xFF $(FW_DIR)/$(BOOTLOADER).bin $(FW_DIR)/$(BOOTLOADER)_padded.bin
	$(CAT) $(FW_DIR)/$(BOOTLOADER)_padded.bin $(FW_DIR)/$(FIRMWARE).bin > $(FW_DIR)/openmv.bin
	$(RM) $(FW_DIR)/$(BOOTLOADER)_padded.bin
endif

# This target builds the bootloader.
$(BOOTLOADER): | FIRM_DIRS
ifeq ($(OMV_ENABLE_BL), 1)
	$(MAKE) -C $(TOP_DIR)/$(BOOT_DIR) BUILD=$(BUILD)/$(BOOT_DIR)
ifeq ($(OMV_SIGN_BOOT), 1)
	STM32_SigningTool_CLI -bin $(FW_DIR)/$(BOOTLOADER).bin -s -nk -t fsbl \
        -of $(OMV_SIGN_FLAGS) -hv $(OMV_SIGN_HDRV) -align -o $(FW_DIR)/$(BOOTLOADER).bin
	chmod +rw $(FW_DIR)/$(BOOTLOADER).bin
endif
endif

$(ROMFS_IMAGE): $(ROMFS_CONFIG) | $(FIRMWARE) $(BOOTLOADER)
	$(ECHO) "GEN romfs image"
	$(PYTHON) $(TOOLS_DIR)/$(MKROMFS) \
        --top-dir $(TOP_DIR) \
        --out-dir $(FW_DIR) \
        --build-dir $(BUILD)/lib/models \
        $(STEDGEAI_ARGS) --config $(ROMFS_CONFIG)
	touch $@

deploy: $(ROMFS_IMAGE)
	STM32_Programmer_CLI -c port=SWD mode=HOTPLUG ap=1 \
        -el $(SDK_DIR)/stcubeprog/bin/ExternalLoader/$(OMV_PROG_STLDR) \
        -w $(FW_DIR)/openmv.bin $(OMV_FIRM_BASE) -hardRst

include common/mkrules.mk
