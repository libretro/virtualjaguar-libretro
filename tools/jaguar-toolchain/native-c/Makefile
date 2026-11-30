CROSS ?= m68k-elf-
PYTHON ?= python3
VJ ?= virtualjaguar
BUILD ?= ../../../build/jaguar-native-c
CFLAGS_68K := -m68000 -std=c89 -pedantic -Wall -Wextra -Os -ffreestanding \
	-fno-pic -fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables

.DEFAULT_GOAL := all
.PHONY: all run smoke review review-package review-smoke
.DELETE_ON_ERROR:

all: $(BUILD)/badge.abs

$(BUILD):
	mkdir -p "$@"

$(BUILD)/start.o: start.S | $(BUILD)
	$(CROSS)gcc -m68000 -c "$<" -o "$@"

$(BUILD)/badge.o: badge.c badge.inc | $(BUILD)
	$(CROSS)gcc $(CFLAGS_68K) -c "$<" -o "$@"

$(BUILD)/badge.elf: $(BUILD)/start.o $(BUILD)/badge.o jaguar.ld Makefile
	$(CROSS)ld --build-id=none -z noexecstack -T jaguar.ld -o "$@" $(filter %.o,$^)

$(BUILD)/badge.bin: $(BUILD)/badge.elf
	$(CROSS)objcopy -O binary -j .image "$<" "$@"

$(BUILD)/badge.abs: $(BUILD)/badge.bin $(BUILD)/badge.elf pack-abs.py
	$(PYTHON) pack-abs.py "$(CROSS)nm" "$(BUILD)/badge.elf" "$<" "$@"

review: $(BUILD)/orbital-qa.j64

$(BUILD)/orbital-qa.o: orbital-qa.c font.inc Makefile | $(BUILD)
	$(CROSS)gcc $(CFLAGS_68K) -c "$<" -o "$@"

$(BUILD)/orbital-qa.elf: $(BUILD)/start.o $(BUILD)/orbital-qa.o cartridge.ld Makefile
	$(CROSS)ld --build-id=none -z noexecstack -T cartridge.ld -o "$@" $(filter %.o,$^)

$(BUILD)/orbital-qa.j64: $(BUILD)/orbital-qa.elf
	$(CROSS)objcopy -O binary -j .image "$<" "$@"

review-package: $(BUILD)/orbital-qa-review.zip

$(BUILD)/orbital-qa-review.zip: $(BUILD)/orbital-qa.j64 reviewer-readme.txt pack-review.py Makefile
	$(PYTHON) pack-review.py "$@" "$<" reviewer-readme.txt

review-smoke: $(BUILD)/orbital-qa.j64
	data=$$(mktemp -d "$(abspath $(BUILD))/review-smoke.XXXXXX") || exit 1; \
	trap 'command rm -rf "$$data"' EXIT; \
	"$(VJ)" --headless --emu-thread off --frames 120 --state-roundtrip \
		--data-dir "$$data" --expect-hash 0c9c62d1 "$(BUILD)/orbital-qa.j64" \
		> "$$data/run.log" 2>&1 || { cat "$$data/run.log"; exit 1; }; \
	cat "$$data/run.log"; \
	grep -Fxq 'STATE roundtrip df6ea931 df6ea931' "$$data/run.log"

run: all
	"$(VJ)" "$(BUILD)/badge.abs"

smoke: all
	"$(VJ)" --headless --emu-thread off --frames 60 --break drawmark \
		--data-dir "$(abspath $(BUILD))/smoke-data" --expect-hash e6c98081 \
		--dump-frame "$(BUILD)/badge-frame" "$(BUILD)/badge.abs" \
		> "$(BUILD)/smoke.log" 2>&1 || { cat "$(BUILD)/smoke.log"; exit 1; }
	cat "$(BUILD)/smoke.log"
	grep -q '^\[debug\] halt: 68000 .* (breakpoint)' "$(BUILD)/smoke.log"
