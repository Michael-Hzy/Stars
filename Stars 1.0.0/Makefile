CC = gcc
AS = nasm
LD = ld
OBJCOPY = objcopy

CFLAGS = -m32 -O2 -ffreestanding -fno-builtin -fno-pie -fno-stack-protector -Wall -Wextra -I. -Isubsystem
LDFLAGS = -m elf_i386 -T linker.ld

OBJS = stage2.o kernel.o sub_system_manager.o \
       setting/settings.o \
       subsystem/string.o subsystem/mm.o subsystem/sfs.o subsystem/mathlib.o subsystem/font_vec.o \
       subsystem/gfx.o subsystem/output.o subsystem/starfield.o \
       subsystem/jpeg.o subsystem/keyboard.o subsystem/shell.o \
       subsystem/idt/interrupts.o subsystem/idt/idt.o subsystem/rtc/rtc.o \
       subsystem/net/nic.o subsystem/net/e1000.o subsystem/net/rtl8139.o \
       subsystem/net/pcnet32.o subsystem/net/virtio_net.o \
       subsystem/net/vmxnet3.o subsystem/net/net.o

all: os.img

boot.bin: boot.asm
	$(AS) -f bin $< -o $@

stage2.o: stage2.asm
	$(AS) -f elf32 $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

subsystem/idt/interrupts.o: subsystem/idt/interrupts.asm
	$(AS) -f elf32 $< -o $@

kernel.o: kernel.c services.h subsystem/mm.h
subsystem/mm.o: subsystem/mm.c subsystem/mm.h subsystem/string.h subsystem/idt/idt.h
subsystem/sfs.o: subsystem/sfs.c subsystem/sfs.h subsystem/mm.h subsystem/string.h \
                 subsystem/output.h sub_system_manager.h
sub_system_manager.o: sub_system_manager.c services.h
setting/settings.o: setting/settings.c setting/settings.h sub_system_manager.h
subsystem/string.o: subsystem/string.c subsystem/string.h
subsystem/mathlib.o: subsystem/mathlib.c subsystem/mathlib.h
subsystem/gfx.o: subsystem/gfx.c subsystem/gfx.h subsystem/string.h
subsystem/font_vec.o: subsystem/font_vec.c subsystem/font_vec.h
subsystem/output.o: subsystem/output.c subsystem/output.h subsystem/gfx.h \
                    subsystem/font_vec.h subsystem/mathlib.h subsystem/string.h \
                    setting/settings.h sub_system_manager.h
subsystem/starfield.o: subsystem/starfield.c subsystem/gfx.h subsystem/mathlib.h \
                       subsystem/output.h subsystem/rtc/rtc.h subsystem/string.h \
                       subsystem/jpeg.h
subsystem/jpeg.o: subsystem/jpeg.c subsystem/string.h
subsystem/keyboard.o: subsystem/keyboard.c subsystem/keyboard.h subsystem/idt/idt.h sub_system_manager.h
subsystem/shell.o: subsystem/shell.c subsystem/shell.h subsystem/keyboard.h subsystem/output.h \
                   subsystem/string.h subsystem/rtc/rtc.h subsystem/idt/idt.h setting/settings.h sub_system_manager.h
subsystem/idt/idt.o: subsystem/idt/idt.c subsystem/idt/idt.h subsystem/output.h sub_system_manager.h
subsystem/rtc/rtc.o: subsystem/rtc/rtc.c subsystem/rtc/rtc.h subsystem/idt/idt.h \
                     subsystem/output.h subsystem/string.h setting/settings.h \
                     sub_system_manager.h
subsystem/net/nic.o: subsystem/net/nic.c subsystem/net/nic.h subsystem/string.h
subsystem/net/e1000.o: subsystem/net/e1000.c subsystem/net/nic.h subsystem/string.h
subsystem/net/rtl8139.o: subsystem/net/rtl8139.c subsystem/net/nic.h subsystem/string.h
subsystem/net/pcnet32.o: subsystem/net/pcnet32.c subsystem/net/nic.h subsystem/string.h
subsystem/net/virtio_net.o: subsystem/net/virtio_net.c subsystem/net/nic.h subsystem/string.h
subsystem/net/vmxnet3.o: subsystem/net/vmxnet3.c subsystem/net/nic.h subsystem/string.h
subsystem/net/net.o: subsystem/net/net.c subsystem/net/net.h subsystem/net/nic.h \
                     subsystem/rtc/rtc.h subsystem/keyboard.h subsystem/output.h \
                     subsystem/string.h sub_system_manager.h

stage2.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

stage2.bin: stage2.elf
	$(OBJCOPY) -O binary $< $@

os.img: boot.bin stage2.bin subsystem/galaxy.jpg
	dd if=/dev/zero of=os.img bs=512 count=2880 status=none
	dd if=boot.bin of=os.img bs=512 count=1 conv=notrunc status=none
	dd if=stage2.bin of=os.img bs=512 seek=1 conv=notrunc status=none
	dd if=subsystem/galaxy.jpg of=os.img bs=512 seek=257 conv=notrunc status=none

# Default QEMU gives 16 MiB VGA VRAM -> auto-probe picks 2560x1600.
# Use `make run4k` for more VRAM (4K/5K auto-probe; QEMU emulates
# large BARs as MMIO, so animation is slower there).
run: os.img
	qemu-system-i386 -vga std -fda os.img

run4k: os.img
	qemu-system-i386 -vga std -m 256 -global VGA.vgamem_mb=64 -fda os.img

clean:
	rm -f *.o *.bin *.elf *.img setting/*.o subsystem/*.o subsystem/idt/*.o \
	      subsystem/rtc/*.o subsystem/net/*.o
