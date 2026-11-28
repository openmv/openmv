# SPDX-License-Identifier: MIT
#
# Copyright (C) 2026 OpenMV, LLC.
#
# x-io Technologies Fusion (AHRS) Makefile.

ifeq ($(MICROPY_PY_FUSION), 1)
FUSION_DIR = lib/fusion/Fusion

FUSION_SRC_C += \
    FusionAhrs.c \
    FusionBias.c \

CFLAGS += -I$(TOP_DIR)/$(FUSION_DIR)

# Normalize with sqrtf(), the fast inverse square root leaves the rotation scaled by
# up to about 0.1%, which moves far points by millimeters every frame.
CFLAGS += -DFUSION_USE_NORMAL_SQRT

OMV_FIRM_OBJ += $(addprefix $(BUILD)/$(FUSION_DIR)/, $(FUSION_SRC_C:.c=.o))
endif
