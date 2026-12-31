# Host-side tests (Linux/macOS, plain cc). They exercise the portable parts: the .veg reader, the MP4 demuxer,
# the audio engine and the compositor's placement maths.  VITAHEADERS must point at vita-headers/include
# (for the struct definitions only):   make VITAHEADERS=$VITASDK/arm-vita-eabi/include
VITAHEADERS ?= $(VITASDK)/arm-vita-eabi/include
CFLAGS = -O2 -g -Wall -Wno-unused-parameter -Wno-unused-function -Wno-format-truncation -I../src

all: vegdump mp4test mixtest mixbench reverbtest pipetest stretchq

vegdump: vegdump.c ../src/veg.c
	$(CC) $(CFLAGS) $^ -lm -o $@
mp4test: mp4test.c ../src/mp4.c ../src/avi.c
	$(CC) $(CFLAGS) $^ -o $@
mixtest: mixtest.c ../src/mixer.c ../src/notes.c stretch.o
	$(CC) $(CFLAGS) -idirafter $(VITAHEADERS) $^ -lstdc++ -lm -o $@
mixbench: mixbench.c ../src/mixer.c ../src/notes.c stretch.o
	$(CC) $(CFLAGS) -D_GNU_SOURCE -idirafter $(VITAHEADERS) $^ -lstdc++ -lm -o $@
reverbtest: reverbtest.c ../src/mixer.c ../src/notes.c stretch.o
	$(CC) $(CFLAGS) -D_GNU_SOURCE -idirafter $(VITAHEADERS) $^ -lstdc++ -lm -o $@
pipetest: pipetest.c ../src/veg.c ../src/mixer.c ../src/scale.c ../src/notes.c stretch.o
	$(CC) $(CFLAGS) -D_GNU_SOURCE -idirafter $(VITAHEADERS) $^ -lstdc++ -lm -o $@

stretch.o: ../src/stretch.cpp
	$(CXX) -std=c++17 -O2 -ffast-math -fno-exceptions -fno-rtti -w -I../src -I../third_party/signalsmith -c $< -o $@

clean:
	rm -f vegdump mp4test mixtest mixbench reverbtest pipetest fxpreview stretchq mix.raw

stretchq: stretchq.c ../src/mixer.c ../src/notes.c stretch.o
	$(CC) $(CFLAGS) -idirafter $(VITAHEADERS) $^ -lstdc++ -lm -o $@

avitest: avitest.c ../src/avi.c ../src/mp4.c ../src/swvideo.c ../src/scale.c
	$(CC) $(CFLAGS) -idirafter $(VITAHEADERS) $^ -ljpeg -lm -o $@

texttest: texttest.c ../src/text.c ../src/veg.c
	$(CC) $(CFLAGS) $$(pkg-config --cflags freetype2) $^ -lfreetype -lm -o $@

aacpostest: aacpostest.c ../src/aacpos.h
	$(CC) $(CFLAGS) aacpostest.c -o $@

opustest: opustest.c ../src/opusdec.c ../src/mp4.c ../src/avi.c
	$(CC) $(CFLAGS) $^ -lopus -lm -o $@

framesel: framesel.c ../src/framesel.c ../src/veg.c
	$(CC) $(CFLAGS) $^ -lm -o $@
