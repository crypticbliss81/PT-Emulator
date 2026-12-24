# Polyend Tracker Community Edition (CE) Centralized Version Configuration

EDITION_NAME := CE
VER_ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD_TAG    ?= $(shell git -C "$(VER_ROOT_DIR)" rev-parse --short=7 HEAD 2>/dev/null || date +"%Y%m%d")

# Original Tracker (MK66)
ORIGINAL_VER_MAJOR := 1
ORIGINAL_VER_MINOR := 2
ORIGINAL_VER_PATCH := 0
ORIGINAL_VER_BETA  := true

# Tracker+ (IMX)
PLUS_VER_MAJOR     := 1
PLUS_VER_MINOR     := 2
PLUS_VER_PATCH     := 0
PLUS_VER_BETA      := true

# Tracker Mini (IMX)
MINI_VER_MAJOR     := 1
MINI_VER_MINOR     := 2
MINI_VER_PATCH     := 0
MINI_VER_BETA      := true

ORIGINAL_BETA_SUFFIX := $(if $(filter true,$(ORIGINAL_VER_BETA)),b,)
PLUS_BETA_SUFFIX     := $(if $(filter true,$(PLUS_VER_BETA)),b,)
MINI_BETA_SUFFIX     := $(if $(filter true,$(MINI_VER_BETA)),b,)

ifeq ($(PRODUCT), MINI)
  FW_VER_1       := $(MINI_VER_MAJOR)
  FW_VER_2       := $(MINI_VER_MINOR)
  FW_VER_3       := $(MINI_VER_PATCH)
  FW_IS_BETA     := $(MINI_VER_BETA)
  FW_BETA_SUFFIX := $(MINI_BETA_SUFFIX)
else ifeq ($(PRODUCT), PLUS)
  FW_VER_1       := $(PLUS_VER_MAJOR)
  FW_VER_2       := $(PLUS_VER_MINOR)
  FW_VER_3       := $(PLUS_VER_PATCH)
  FW_IS_BETA     := $(PLUS_VER_BETA)
  FW_BETA_SUFFIX := $(PLUS_BETA_SUFFIX)
else
  FW_VER_1       := $(ORIGINAL_VER_MAJOR)
  FW_VER_2       := $(ORIGINAL_VER_MINOR)
  FW_VER_3       := $(ORIGINAL_VER_PATCH)
  FW_IS_BETA     := $(ORIGINAL_VER_BETA)
  FW_BETA_SUFFIX := $(ORIGINAL_BETA_SUFFIX)
endif

# Firmware/project header encoding: 1 = beta, 255 = official release
FW_BETA := $(if $(filter true,$(FW_IS_BETA)),1,255)

FW_VERSION_DEFINES := -DFW_EDITION_NAME=\"$(EDITION_NAME)\" \
                      -DFW_VER_MAJOR=$(FW_VER_1) \
                      -DFW_VER_MINOR=$(FW_VER_2) \
                      -DFW_VER_PATCH=$(FW_VER_3) \
                      -DFW_VER_BETA=$(FW_BETA)

BUILD_ID_STR           := $(BUILD_TAG)
DEFAULT_TARGET_POSTFIX := $(EDITION_NAME)_$(FW_VER_1).$(FW_VER_2).$(FW_VER_3)$(FW_BETA_SUFFIX)
