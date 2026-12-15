PS5_PAYLOAD_SDK ?= $(HOME)/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

# Payload Manager keeps the first upload of a name, so bump BUILD per test.
# PREVIEW=0 builds the separate variant without the Twitch preview:
# twitch-ng-nopreview<BUILD>.elf, reporting version "<VERSION>-nopreview".
BUILD ?= 1
PREVIEW ?= 1
ifeq ($(PREVIEW),0)
ELF := twitch-ng-nopreview$(BUILD).elf
GEN := gen/nopreview
EMBED_FLAGS := --no-preview
VARIANT_CFLAGS := -DNO_PREVIEW
else
ELF := twitch-ng$(BUILD).elf
GEN := gen/preview
endif
COMMON := ../common
CJSON := ../third_party/cjson
PREFIX := ../third_party/prefix
RNN := ../third_party/rnnoise
RNN_MODEL := ../third_party/rnnoise-model
CFLAGS := -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function -Wno-unreachable-code-generic-assoc -O2 \
          -I$(COMMON) -I$(CJSON) -I$(PREFIX)/include -I$(GEN) -I. -I$(RNN)/include $(VARIANT_CFLAGS) \
          -DRNNOISE_MODEL='"$(abspath $(RNN_MODEL)/rnnoise_small.bin)"'
LDLIBS := $(PREFIX)/lib/libfaac.a -lpthread -lkernel_sys -lSceSystemService
SRCS := main.c $(COMMON)/streamer.c $(COMMON)/stream_avcap.c $(COMMON)/avcap_legacy4.c $(COMMON)/log.c $(COMMON)/av_mux.c \
        $(COMMON)/flv.c $(COMMON)/rtmp.c $(COMMON)/tls.c $(COMMON)/stream_out.c $(COMMON)/aac_enc.c \
        $(COMMON)/vault.c $(COMMON)/https.c $(COMMON)/http_server.c $(COMMON)/twitch_api.c \
        $(COMMON)/game_detect.c $(COMMON)/focus.c $(COMMON)/net_resolve.c $(COMMON)/mic_mix.c $(CJSON)/cJSON.c \
        scenes.c $(COMMON)/scene_enc.c $(COMMON)/h264_fade.c $(COMMON)/rnnoise_model.c \
        $(COMMON)/diag.c $(COMMON)/diag_sys.c

# RNNoise (mic noise removal): upstream code as is, so its own warnings are not errors
RNN_SRCS := $(addprefix $(RNN)/src/,denoise.c rnn.c pitch.c kiss_fft.c celt_lpc.c nnet.c nnet_default.c \
            parse_lpcnet_weights.c rnnoise_tables.c) $(RNN_MODEL)/rnnoise_data.c
RNN_OBJS := $(patsubst %.c,$(GEN)/rnnoise/%.o,$(notdir $(RNN_SRCS)))

all: $(ELF)

$(GEN)/web_index.h: web/index.html ../tools/embed_html.py
	mkdir -p $(GEN)
	python3 ../tools/embed_html.py $(EMBED_FLAGS) $< $@

$(GEN)/rnnoise/%.o: $(RNN)/src/%.c
	mkdir -p $(dir $@)
	$(CC) -O2 -w -DUSE_WEIGHTS_FILE -I$(RNN)/include -I$(RNN)/src -I$(RNN_MODEL) -c $< -o $@

$(GEN)/rnnoise/rnnoise_data.o: $(RNN_MODEL)/rnnoise_data.c
	mkdir -p $(dir $@)
	$(CC) -O2 -w -DUSE_WEIGHTS_FILE -I$(RNN)/include -I$(RNN)/src -I$(RNN_MODEL) -c $< -o $@

$(ELF): $(SRCS) $(RNN_OBJS) $(RNN_MODEL)/rnnoise_small.bin $(GEN)/web_index.h $(wildcard $(COMMON)/*.h)
	$(CXX) $(CFLAGS) -x c $(SRCS) -x none $(RNN_OBJS) -o $@ $(LDLIBS)
	$(STRIP) $@

clean:
	rm -rf twitch-ng*.elf web_index.h gen
