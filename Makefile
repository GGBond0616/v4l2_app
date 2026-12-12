CC = gcc
CFLAGS = -Wall -Wextra -O2

BUILD = build-make
TARGET = $(BUILD)/uvc_to_jpg
SRC = uvc_to_jpg.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC) Makefile | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)