#---------------------------------------------------------------------------------
# twitch-3ds — gestionnaire de stream Twitch pour (New) 3DS
# Nécessite devkitARM + libctru + citro2d (image Docker devkitpro/devkitarm).
#---------------------------------------------------------------------------------
ifeq ($(strip $(DEVKITARM)),)
$(error "DEVKITARM n'est pas défini. Utilise l'image devkitpro/devkitarm.")
endif

include $(DEVKITARM)/3ds_rules

TARGET          := twitch-3ds
BUILD           := build
SOURCES         := source

APP_TITLE       := Twitch 3DS
APP_DESCRIPTION := Chat et actions rapides Twitch
APP_AUTHOR      := Tsaef

LIBCTRU         ?= $(DEVKITPRO)/libctru
PORTLIBS        ?= $(DEVKITPRO)/portlibs/3ds
TOOLS           := $(DEVKITPRO)/tools/bin
BUILD_ID        ?= $(shell echo $${GITHUB_SHA:-local} | cut -c1-7)

ARCH     := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS   := -g -Wall -O2 -std=gnu11 -mword-relocations -ffunction-sections $(ARCH) \
            -D__3DS__ -DBUILD_ID=\"$(BUILD_ID)\" -I$(PORTLIBS)/include -I$(LIBCTRU)/include
LDFLAGS  := -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(BUILD)/$(TARGET).map
LIBS     := -L$(PORTLIBS)/lib -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lcitro2d -lcitro3d \
            -L$(LIBCTRU)/lib -lctru -lm

CFILES   := $(wildcard $(SOURCES)/*.c)
OBJS     := $(patsubst %.c,$(BUILD)/%.o,$(notdir $(CFILES))) $(BUILD)/cacert.o
HEADERS  := $(wildcard $(SOURCES)/*.h)
vpath %.c $(SOURCES)

.PHONY: all cia clean

all: $(TARGET).3dsx

$(BUILD):
	@mkdir -p $@

$(BUILD)/%.o: %.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# Certificats racine pour HTTPS (liste de Mozilla publiée par curl.se), embarqués
# dans l'exécutable : symboles cacert_pem / cacert_pem_size.
data/cacert.pem:
	@mkdir -p data
	curl -fsSL -o $@ https://curl.se/ca/cacert.pem

$(BUILD)/cacert.o: data/cacert.pem | $(BUILD)
	$(TOOLS)/bin2s -a 4 $< | $(AS) -o $@

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(CC) $(LDFLAGS) $^ $(LIBS) -o $@

$(BUILD)/$(TARGET).smdh: assets/icon.png | $(BUILD)
	$(TOOLS)/smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" \
		assets/icon.png $@

$(TARGET).3dsx: $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).smdh
	$(TOOLS)/3dsxtool $< $@ --smdh=$(BUILD)/$(TARGET).smdh

# .cia : makerom et bannertool doivent être dans le PATH (la CI les télécharge).
# Bannière du menu HOME : image 256x128 + son (assets/), posés par bannertool sur
# son modèle plat standard.
cia: $(TARGET).cia
$(BUILD)/banner.bnr: assets/banner.png assets/banner.wav | $(BUILD)
	bannertool makebanner -i assets/banner.png -a assets/banner.wav -o $@

$(TARGET).cia: $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).smdh $(BUILD)/banner.bnr cia/app.rsf
	makerom -f cia -o $@ -target t -exefslogo -elf $< -rsf cia/app.rsf -icon $(BUILD)/$(TARGET).smdh \
		-banner $(BUILD)/banner.bnr

clean:
	rm -rf $(BUILD) $(TARGET).3dsx $(TARGET).cia
