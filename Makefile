.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET		:=	pvz2_rf_nx
APP_TITLE	:=	Plants vs. Zombies 2: Reflourished
APP_AUTHOR	:=	Flippy
APP_VERSION	:=	1.0.0
BUILD		:=	build
SOURCES		:=	source source/hooks source/third_party
DATA		:=
INCLUDES	:=	source/third_party
RELEASE_DIR	:=	release/$(TARGET)
REFLOURISHED_APK	:=	pvz2ref.apk
ICON		:=	icon.jpg

ARCH	:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS	:=	-Wall -O3 -ffunction-sections \
			$(ARCH) $(DEFINES)

CFLAGS	+=	$(INCLUDE) -D__SWITCH__

CXXFLAGS	:= $(CFLAGS)

ASFLAGS	:=	$(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) -Wl,-Map,$(notdir $*.map) \
			-Wl,--gc-sections -Wl,--wrap=getaddrinfo -Wl,--wrap=freeaddrinfo

LIBS	:= -lSDL2 -lGLESv2 -lEGL -lglapi -ldrm_nouveau -lcurl -lmbedcrypto -lz -lnx -lm

LIBDIRS	:= $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	main.c fatal_error.c android_imports.c jni_runtime.c bionic_libc.c \
			installer.c install_trace.c music_mixer.c crash_handler.c obb_archive.c opensles_audio.c android_os_shims.c switch_platform.c pvz2_runtime.c shared_object_loader.c runtime_support.c software_keyboard.c zstddeclib.c
CPPFILES	:=
SFILES		:=	audio_hooks.s runtime_hooks.s setjmp_compat.s
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

export LD	:=	$(CXX)

export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))
export OFILES_SRC	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES 	:=	$(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN	:=	$(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifeq ($(strip $(ICON)),)
	ifneq ($(wildcard $(TOPDIR)/icon.jpg),)
		export APP_ICON := $(TOPDIR)/icon.jpg
	else ifneq ($(wildcard $(TOPDIR)/icon_256.png),)
		export APP_ICON := $(TOPDIR)/icon_256.png
	else ifneq ($(wildcard $(TOPDIR)/icon.png),)
		export APP_ICON := $(TOPDIR)/icon.png
	else
		icons := $(wildcard *.jpg)
		ifneq (,$(findstring $(TARGET).jpg,$(icons)))
			export APP_ICON := $(TOPDIR)/$(TARGET).jpg
		else
			ifneq (,$(findstring icon.jpg,$(icons)))
				export APP_ICON := $(TOPDIR)/icon.jpg
			endif
		endif
	endif
else
	export APP_ICON := $(TOPDIR)/$(ICON)
endif

ifeq ($(strip $(NO_ICON)),)
	export NROFLAGS += --icon=$(APP_ICON)
endif

ifeq ($(strip $(NO_NACP)),)
	export NROFLAGS += --nacp=$(CURDIR)/$(TARGET).nacp
endif

ifneq ($(APP_TITLEID),)
	export NACPFLAGS += --titleid=$(APP_TITLEID)
endif

ifneq ($(ROMFS),)
	export NROFLAGS += --romfsdir=$(CURDIR)/$(ROMFS)
endif

.PHONY: $(BUILD) clean all release

all: $(BUILD) release

release: $(BUILD)
	@mkdir -p $(RELEASE_DIR)
	@cp $(TARGET).nro $(RELEASE_DIR)/$(TARGET).nro
	@if [ -f "$(REFLOURISHED_APK)" ]; then \
		cp "$(REFLOURISHED_APK)" "$(RELEASE_DIR)/pvz2ref.apk"; \
		echo "release: included pvz2ref.apk"; \
	else \
		echo "release: pvz2ref.apk not present in project root; skipping optional APK copy"; \
	fi
	@if [ -f "$(TARGET).elf" ]; then cp "$(TARGET).elf" "$(RELEASE_DIR)/$(TARGET).elf"; fi
	@if [ -f "$(BUILD)/$(TARGET).map" ]; then cp "$(BUILD)/$(TARGET).map" "$(RELEASE_DIR)/$(TARGET).map"; fi
	@echo "updated $(RELEASE_DIR)/$(TARGET).nro and available optional release files"

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else
.PHONY:	all

DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).nro

$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)

$(OFILES_SRC)	: $(HFILES_BIN)

%.bin.o	%_bin.h :	%.bin
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

endif
