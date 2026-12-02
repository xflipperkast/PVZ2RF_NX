.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error DEVKITPRO is not set. Export DEVKITPRO to your devkitPro installation)
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET      := pvz2_rf_nx
BUILD       := .cache/build-compact
RUNTIME     := .cache/runtime
SOURCES     := source source/port $(RUNTIME)/source $(addprefix $(RUNTIME)/source/,loader diagnostics android compat media)
INCLUDES    := include $(RUNTIME)/include $(RUNTIME)/source $(RUNTIME)/source/media
ROMFS       := .cache/embedded-romfs

APP_TITLE   := PvZ2 Reflourished
APP_AUTHOR  := xFlippy
APP_VERSION := 1.2.1
ICON        ?= icon.jpg
ENTRY_SOURCE ?= main.c
EXTRA_SOURCES ?=
EXTRA_CFILES ?=
EXCLUDE_CFILES ?=
NACP_DEPENDS ?=

ARCH        := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
DEFINES     += -DAPK64_HAVE_VORBIS -DAPK64_MESA_VERTEX_DIAGNOSTICS
CFLAGS      := -g -Oz -flto -Wall -Wextra -ffunction-sections -fdata-sections $(ARCH) $(DEFINES)
CFLAGS      += $(INCLUDE) -D__SWITCH__ `$(PREFIX)pkg-config --cflags freetype2`
CXXFLAGS    := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS     := -g $(ARCH)
LDFLAGS     := -specs=$(DEVKITPRO)/libnx/switch.specs -g -Oz -flto=auto $(ARCH) -Wl,--gc-sections -Wl,-Map,pvz2_rf_nx.map -Wl,--wrap=_malloc_r -Wl,--wrap=_free_r -Wl,--wrap=_realloc_r -Wl,--wrap=_calloc_r -Wl,--wrap=_memalign_r -Wl,--wrap=_malloc_usable_size_r -Wl,--wrap=__libnx_exception_entry
LDFLAGS     += -Wl,--wrap=nvc0_vertex_state_create
LDFLAGS     += -Wl,--wrap=diagAbortWithResult -Wl,--wrap=abort
LDFLAGS     += -Wl,--wrap=nwindowDequeueBuffer -Wl,--wrap=nwindowQueueBuffer
LDFLAGS     += -Wl,--wrap=nvMapCreate -Wl,--wrap=nvioctlNvhostAsGpu_MapBufferEx
LDFLAGS     += -Wl,--wrap=nwindowConfigureBuffer
LDFLAGS     += -Wl,--wrap=nvioctlChannel_KickoffPb -Wl,--wrap=nvioctlChannel_SubmitGpfifo
LDFLAGS     += -Wl,--wrap=viOpenDisplay -Wl,--wrap=viCloseDisplay
LDFLAGS     += -Wl,--wrap=clock_gettime -Wl,--wrap=clock_getres
LDFLAGS     += -Wl,--wrap=inflate
# Include fsdev's internal service submissions, not only APK64's direct FsFile calls.
# Wrap selected libnx filesystem service API entrypoints at the final static link.
FS_TRACE_SYMBOLS := fsFileRead fsFileWrite fsFileFlush fsFileGetSize fsFileSetSize fsFileClose \
                    fsFsOpenFile fsFsCreateFile fsFsDeleteFile fsFsRenameFile \
                    fsFsGetEntryType fsFsGetFileTimeStampRaw \
                    fsFsCreateDirectory fsFsDeleteDirectory fsFsDeleteDirectoryRecursively \
                    fsFsOpenDirectory fsDirRead fsDirClose fsFsCommit \
                    fsFsRenameDirectory fsFsCleanDirectoryRecursively fsFsGetFreeSpace fsFsGetTotalSpace \
                    fsFileOperateRange fsFsQueryEntry
LDFLAGS     += $(foreach symbol,$(FS_TRACE_SYMBOLS),-Wl,--wrap=$(symbol))
LIBS        := -Wl,--start-group -lEGL -lGLESv2 -lglapi -ldrm_nouveau -lvorbisfile -lvorbis -logg `$(PREFIX)pkg-config --libs freetype2` -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lwebp -lz -Wl,--end-group -lstdc++ -lnx -lm
LIBDIRS     := $(TOPDIR)/.cache/mesa-switch $(TOPDIR)/.cache/curl-switch $(PORTLIBS) $(LIBNX)
ifeq ($(wildcard $(TOPDIR)/.cache/mesa-switch/lib/libEGL.a),)
$(error Run bash tools/mesa/build_switch.sh first, or use bash build.sh switch, for the EGL surface backend)
endif

ifeq ($(wildcard $(TOPDIR)/.cache/curl-switch/lib/libcurl.a),)
$(error Run bash tools/libcurl/build_switch.sh first, or use bash build.sh switch, for the pinned Mbed TLS HTTP backend)
endif

ifeq ($(wildcard $(PORTLIBS)/include/vorbis/vorbisfile.h),)
$(error The port requires switch-libvorbis. Install it with: dkp-pacman -S switch-libvorbis)
endif

ifeq ($(wildcard $(PORTLIBS)/include/freetype2/ft2build.h),)
$(error APK64 0.0.15 Cocos text rasterization requires switch-freetype. Install it with: dkp-pacman -S switch-freetype)
endif

ifeq ($(wildcard $(PORTLIBS)/include/zlib.h),)
$(error APK64 0.0.15 Unity/Bionic zlib ABI requires switch-zlib. Install it with: dkp-pacman -S switch-zlib)
endif

ifeq ($(wildcard $(PORTLIBS)/include/webp/decode.h),)
$(error APK64 launcher icons require switch-libwebp. Install it with: dkp-pacman -S switch-libwebp)
endif

ifneq ($(notdir $(BUILD)),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES) $(EXTRA_SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES          := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
# Stage 10/11 visual labs are retained for reference/regression but are not
# linked into the 0.0.15 multi-package NRO. Their hardware backends remain.
CFILES          := $(filter-out main.c input_test.c audio_test.c framework_resources.c webview.c $(EXCLUDE_CFILES),$(CFILES)) $(ENTRY_SOURCE) $(EXTRA_CFILES)
CPPFILES        := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES          := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))

ifeq ($(strip $(CPPFILES)),)
export LD := $(CC)
else
export LD := $(CXX)
endif

export OFILES_SRC := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES     := $(OFILES_SRC)
export INCLUDE    := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                     $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                     -I$(CURDIR)/$(BUILD)
export LIBPATHS   := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export NROFLAGS   += --nacp=$(CURDIR)/$(TARGET).nacp
export ROMFS_FILES := $(shell find $(CURDIR)/$(ROMFS) -type f)
export NROFLAGS   += --romfsdir=$(CURDIR)/$(ROMFS)
ifneq ($(strip $(ICON)),)
export NRO_ICON  := $(abspath $(ICON))
export NROFLAGS   += --icon=$(NRO_ICON)
endif

.PHONY: all clean $(BUILD)
all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo "clean pvz2_rf_nx"
	@rm -rf $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf $(TARGET).map

else

DEPENDS := $(OFILES:.o=.d)

.PHONY: all
all: $(OUTPUT).nro

$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp $(NRO_ICON) $(ROMFS_FILES) $(TOPDIR)/Makefile
$(OUTPUT).nacp: $(TOPDIR)/Makefile $(NACP_DEPENDS)
$(OUTPUT).elf: $(OFILES) $(TOPDIR)/.cache/mesa-switch/lib/libEGL.a $(TOPDIR)/.cache/curl-switch/lib/libcurl.a $(TOPDIR)/Makefile

# Vendored SQLite amalgamation (third_party/sqlite): upstream code, built without project warnings.
sqlite_host.o: CFLAGS += -w
# Keep the assembly exception boundary and its strong libnx overrides intact.
crash_handler.o: CFLAGS += -fno-lto

.PHONY: check-fsdev-sdk
check-fsdev-sdk:
	@python3 $(TOPDIR)/tools/check_fsdev_sdk.py "$(DEVKITPRO)"
file_pin.o: | check-fsdev-sdk

-include $(DEPENDS)

endif
