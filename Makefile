# Switch homebrew build (devkitA64 + libnx). Run inside the devkitpro/devkita64 image or a local devkitPro install:
#   make                       -> ngb-switch.nro (hello-world), ngb-diag.nro (console diagnostics, src/switch/diag)
#                                 and ngb-sched.nro (scheduler replay check and bench)
#   make APP=ngb-switch        -> only the hello-world NRO
#   make APP=ngb-diag          -> only the diagnostics NRO
#   make APP=ngb-sched         -> only the scheduler self-test/bench NRO (src/switch/sched + src/sched, ADR 0014)
#   make ngb-vkprobe           -> Vulkan capability probe (src/switch/vkprobe). Needs the NXVK toolchain image
#                                 (docker/Dockerfile); not part of the default goal, the plain devkitA64 image has no Vulkan
#   make clean                 -> cleans every app
# Known limitation: a repo path containing spaces breaks the VPATH/recursive-make logic (and devkitPro's rules);
# build from a path without spaces (docs/BUILDING.md).
# Based on the standard libnx application template (switchbrew/switch-examples, templates/application/Makefile,
# commit d6db1e45), which is under the Creative Commons Public Domain Mark; about a third of its lines are shared
# with that template (docs/ATTRIBUTION.md). The two-app driver, flags and paths are ours. Host tests use CMakeLists.txt.
.SUFFIXES:

# No APP given: build every app by re-invoking make once per app (APP on the command line also reaches the
# recursive make inside the build directory through MAKEFLAGS).
ifeq ($(origin APP),undefined)
.PHONY: all clean ngb-switch ngb-diag ngb-sched ngb-vkprobe
all: ngb-switch ngb-diag ngb-sched
ngb-switch ngb-diag ngb-sched ngb-vkprobe:
	@$(MAKE) --no-print-directory APP=$@
clean:
	@$(MAKE) --no-print-directory APP=ngb-switch clean
	@$(MAKE) --no-print-directory APP=ngb-diag clean
	@$(MAKE) --no-print-directory APP=ngb-sched clean
	@$(MAKE) --no-print-directory APP=ngb-vkprobe clean
else

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

# switch_rules and the recursive make are not space-safe; fail early with a pointer instead of obscure errors.
ifneq ($(word 2,$(CURDIR)),)
$(error "Path contains spaces: $(CURDIR). Use scripts/build-switch-docker.sh or scripts/build-switch.sh (both handle it), see docs/BUILDING.md")
endif
TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

ifeq ($(APP),ngb-switch)
TARGET      := ngb-switch
BUILD       := build-switch
SOURCES     := src/switch src/core
INCLUDES    := src/core/include
APP_TITLE   := ngb-switch
else ifeq ($(APP),ngb-diag)
TARGET      := ngb-diag
BUILD       := build-diag
SOURCES     := src/switch/diag src/switch/backend src/platform src/core
INCLUDES    := src/core/include src/platform src/switch/backend src/switch/diag
APP_TITLE   := ngb-diag
else ifeq ($(APP),ngb-sched)
TARGET      := ngb-sched
BUILD       := build-sched
SOURCES     := src/switch/sched src/sched src/core
INCLUDES    := src/core/include src/sched
APP_TITLE   := ngb-sched
else ifeq ($(APP),ngb-vkprobe)
TARGET      := ngb-vkprobe
BUILD       := build-vkprobe
SOURCES     := src/switch/vkprobe
INCLUDES    :=
APP_TITLE   := ngb-vkprobe
else
$(error Unknown APP '$(APP)': use ngb-switch, ngb-diag, ngb-sched or ngb-vkprobe)
endif

APP_AUTHOR  := ngb-switch contributors
APP_VERSION := 0.0.1

ARCH     := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS   := -g -Wall -O2 -ffunction-sections $(ARCH) $(DEFINES)
CFLAGS   += $(INCLUDE) -D__SWITCH__
CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++17
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS     := -lnx
ifeq ($(APP),ngb-vkprobe)
# NXVK is a static Vulkan ICD with no loader: link it as its nxvk.pc says (whole-archive libnvk, then its support group).
NXVK_PC := $(PORTLIBS)/lib/pkgconfig/nxvk.pc
ifeq ($(wildcard $(NXVK_PC))$(filter clean,$(MAKECMDGOALS)),)
$(error ngb-vkprobe needs NXVK in $(PORTLIBS); build in the toolchain image from docker/Dockerfile (docs/BUILDING.md))
endif
CFLAGS   += -Wextra -Werror -fdata-sections
LIBS     := $(shell sed -n 's|^Libs: ||p' $(NXVK_PC) 2>/dev/null | sed 's|$${libdir}|$(PORTLIBS)/lib|g') -lnx -lstdc++ -lm
endif
LIBDIRS  := $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT := $(CURDIR)/$(TARGET)
export TOPDIR := $(CURDIR)
export VPATH  := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES   := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
export LD := $(CXX)
export OFILES := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o)
export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON := $(LIBNX)/default_icon.jpg
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else

.PHONY: all
DEPENDS := $(OFILES:.o=.d)
all: $(OUTPUT).nro
$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf: $(OFILES)
-include $(DEPENDS)

endif

endif # APP selected
