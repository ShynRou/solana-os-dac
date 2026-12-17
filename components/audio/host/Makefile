# Host tests for the audio core (no ESP-IDF needed).
#   make test            build and run the tests
#   make golden          re-record golden.txt after an intended change
#   make loudness        full-volume level tests (-5 dBFS target), see test_loudness.c
#   make bench           cost per voice and memory figures, built without the sanitizers
#   make render          the event-script renderer: build/render <script> <out.wav>
#   make fixtures        regenerate fixtures/ with ffmpeg

CC ?= cc
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wshadow -D_DEFAULT_SOURCE -DAUD_TL_NODES=256
SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer
CORE := $(wildcard ../core/*.c)
HDRS := $(wildcard ../core/*.h) harness.h

all: build/run_tests build/render

build:
	mkdir -p build

build/run_tests: test_audio.c harness.c $(CORE) $(HDRS) | build
	$(CC) $(CFLAGS) $(SAN) -o $@ test_audio.c harness.c $(CORE) -lm -lpthread

build/bench: test_audio.c harness.c $(CORE) $(HDRS) | build
	$(CC) $(CFLAGS) -o $@ test_audio.c harness.c $(CORE) -lm -lpthread

bench: build/bench
	./build/bench | grep -E "^(cpu|ram):"

build/loudness: test_loudness.c harness.c $(CORE) $(HDRS) | build
	$(CC) $(CFLAGS) $(SAN) -o $@ test_loudness.c harness.c $(CORE) -lm -lpthread

# Loudness: a full-volume note must sit near -5 dBFS. Known failures are reported but do not fail the build
# until the engine is retuned (docs/audio-loudness-analysis.md); loudness-strict makes them fail.
loudness: build/loudness
	./build/loudness

loudness-strict: build/loudness
	./build/loudness --strict

build/render: render.c harness.c $(CORE) $(HDRS) | build
	$(CC) $(CFLAGS) -o $@ render.c harness.c $(CORE) -lm

test: build/run_tests
	./build/run_tests

golden: build/run_tests
	./build/run_tests --update-golden

render: build/render

fixtures:
	./make_fixtures.sh

clean:
	rm -rf build

# The recording service (audio.c) on pthreads, with a fake output port and card: rec/fake_rt.c.
#   make rectest         end-to-end tests of audio_record_* (ASan, UBSan)
#   make rectest-tsan    the same under ThreadSanitizer (the ring's two threads)
REC_SRC := rec/test_record.c rec/fake_rt.c ../audio.c $(CORE)
REC_INC := -Irec/fake -Irec -I../../../emulator/shim -I../../bsp/include -I../include -I../core
REC_CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -DAUD_TL_NODES=256 -Wl,--wrap=fwrite

build/rec_test: $(REC_SRC) $(HDRS) ../audio.c rec/fake_rt.h | build
	$(CC) $(REC_CFLAGS) $(SAN) $(REC_INC) -o $@ $(REC_SRC) -lm -lpthread

build/rec_test_tsan: $(REC_SRC) $(HDRS) ../audio.c rec/fake_rt.h | build
	$(CC) $(REC_CFLAGS) -fsanitize=thread $(REC_INC) -o $@ $(REC_SRC) -lm -lpthread

rectest: build/rec_test
	ASAN_OPTIONS=detect_leaks=0 ./build/rec_test

rectest-tsan: build/rec_test_tsan
	./build/rec_test_tsan

.PHONY: loudness loudness-strict all test golden render fixtures clean bench rectest rectest-tsan
