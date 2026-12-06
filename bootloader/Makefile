# ExHacked-Word Bootloader Makefile (CASIO EX-word DY890 / i.MX 7ULP A7)
#
# Builds bare-metal ARM32 binaries linked at 0x63700080 using either Apple clang
# (macOS, zero external linker required via elf2bin.py) or arm-linux-gnueabihf-gcc.
#
# Examples:
#   make boot.bin
#   make updadn                        # Plaintext UPDADN_Z.BIN (~16 KB, no keys needed!)
#   make exupdate FIRMWARE=../dataout.img
#   make dumper.bin

CC      ?= clang
CFLAGS  ?= --target=armv7a-none-eabi -mcpu=cortex-a7 -marm -Os -ffreestanding \
           -fno-builtin -fno-stack-protector -fno-pic -fno-pie -Wall -Wextra
BASE    ?= 0x63700080
FIRMWARE ?= ../dataout.img
OUT     ?= ../EXUPDATE.bin
UPDADN_OUT ?= ../UPDADN_Z.BIN

.PHONY: all clean updadn exupdate

all: boot.bin

boot.o: boot.c
	$(CC) $(CFLAGS) -c -o $@ $<

boot.bin: boot.o elf2bin.py
	python3 elf2bin.py $< --base $(BASE) -o $@

dumper.o: dumper.c
	$(CC) $(CFLAGS) -c -o $@ $<

dumper.bin: dumper.o elf2bin.py
	python3 elf2bin.py $< --base $(BASE) -o $@

updadn: boot.bin pack_updadn.py
	python3 pack_updadn.py --code boot.bin -o "$(UPDADN_OUT)"

exupdate: boot.bin pack_exupdate.py
	python3 pack_exupdate.py --firmware "$(FIRMWARE)" --code boot.bin -o "$(OUT)"

clean:
	rm -f boot.o boot.bin dumper.o dumper.bin
