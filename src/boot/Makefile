# Velocity Boot (boot.h): an EFI program, built with gnu-efi (Debian's: os/debian/build.sh boot)
#   make O=DIR    DIR/velocityboot.efi
O ?= .
EFIINC ?= /usr/include/efi
EFILIB ?= /usr/lib
CC ?= gcc
SRCS := main.c env.c gfx.c keys.c startup.c disk.c
OBJS := $(SRCS:%.c=$(O)/%.o) $(O)/art.o
# (no floating point and no red zone: an EFI program shares the firmware's stack and state)
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -I$(EFIINC) -I$(EFIINC)/x86_64 -DGNU_EFI_USE_MS_ABI \
	-fpic -fshort-wchar -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
	-mno-red-zone -mgeneral-regs-only -maccumulate-outgoing-args -fno-asynchronous-unwind-tables -fno-unwind-tables
LDFLAGS := -nostdlib -znocombreloc -T efi.lds -shared -Bsymbolic -L$(EFILIB)

$(O)/velocityboot.efi: $(O)/velocityboot.so
	objcopy -j .text -j .sdata -j .data -j .rodata -j .dynamic -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* \
		-j .reloc --target efi-app-x86_64 --subsystem=10 --file-alignment 0x1000 --section-alignment 0x1000 $< $@

$(O)/velocityboot.so: $(OBJS)
	ld $(LDFLAGS) $(EFILIB)/crt0-efi-x86_64.o $(OBJS) -o $@ -lefi -lgnuefi

$(O)/%.o: %.c boot.h art_types.h art.h | $(O)
	$(CC) $(CFLAGS) -c $< -o $@

$(O)/art.o: art.S art.bin | $(O)
	$(CC) -c $< -o $@

$(O):
	mkdir -p $@

.PHONY: clean
clean:
	rm -f $(O)/*.o $(O)/velocityboot.so $(O)/velocityboot.efi
