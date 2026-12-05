#---------------------------------------------------------------------------------
# ezf2tool - based on the devkitPro arm9 template
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

include $(DEVKITARM)/ds_rules

TARGET		:= ezf2tool
BUILD		:= build
SOURCES		:= source
DATA		:=
INCLUDES	:= include

GAME_TITLE	:= EZF2 Tool
GAME_SUBTITLE1	:= EZ-Flash II explorer
GAME_SUBTITLE2	:= homebrew

ARCH		:= -marm -mthumb-interwork -march=armv5te -mtune=arm946e-s

CFLAGS		:= -g -Wall -O2 -ffunction-sections -fdata-sections $(ARCH)
CFLAGS		+= $(INCLUDE) -DARM9
CXXFLAGS	:= $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS		:= -g $(ARCH)
LDFLAGS		= -specs=ds_arm9.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

# Older libnds needs libfat; libnds 2.x provides fatInitDefault() itself.
ifneq ($(wildcard $(DEVKITPRO)/libnds/lib/libfat.a),)
LIBS		:= -lfat -lnds9
else
LIBS		:= -lnds9
endif

LIBDIRS		:= $(LIBNDS)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:= $(CURDIR)/$(TARGET)
export VPATH	:= $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
		   $(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR	:= $(CURDIR)/$(BUILD)

CFILES		:= $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:= $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:= $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES	:= $(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

export LD	:= $(CC)

export OFILES_BIN	:= $(addsuffix .o,$(BINFILES))
export OFILES_SOURCES	:= $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES		:= $(OFILES_BIN) $(OFILES_SOURCES)
export HFILES		:= $(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE	:= $(foreach dir,$(INCLUDES),-iquote $(CURDIR)/$(dir)) \
		   $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
		   -I$(CURDIR)/$(BUILD)
export LIBPATHS	:= $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean

$(BUILD):
	@mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).elf $(TARGET).nds

else

$(OUTPUT).nds	: $(OUTPUT).elf
$(OUTPUT).elf	: $(OFILES)

$(OFILES_SOURCES) : $(HFILES)

-include $(DEPSDIR)/*.d

endif
