CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -O2 -g
CPPFLAGS ?= -Isrc
LDLIBS  ?= -lpthread

BUILD := build

STATIC := $(BUILD)/libredzone.a
SHARED := $(BUILD)/libredzone.so

.PHONY: all lib shared examples test clean

all: lib shared examples

lib: $(STATIC)
shared: $(SHARED)
examples: $(BUILD)/overflow_demo

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/redzone.o: src/redzone.c src/redzone.h | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(BUILD)/redzone.pic.o: src/redzone.c src/redzone.h | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -DRZ_PRELOAD -fPIC -c $< -o $@

$(STATIC): $(BUILD)/redzone.o
	ar rcs $@ $^

$(SHARED): $(BUILD)/redzone.pic.o
	$(CC) $(CFLAGS) -shared -o $@ $^ -ldl -lpthread

$(BUILD)/overflow_demo: examples/overflow_demo.c $(STATIC) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(STATIC) $(LDLIBS) -o $@

$(BUILD)/test_redzone: tests/test_redzone.c $(STATIC) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(STATIC) $(LDLIBS) -o $@

test: $(BUILD)/test_redzone
	$(BUILD)/test_redzone

clean:
	rm -rf $(BUILD)
