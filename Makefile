CC   = riscv64-unknown-elf-gcc
LD   = riscv64-unknown-elf-ld
OBJCOPY = riscv64-unknown-elf-objcopy

CFLAGS = -Wall -Werror -O -std=gnu99 -mcmodel=medany -ffreestanding \
         -nostdlib -fno-common -ggdb -march=rv64gc -fno-stack-protector -fno-pie -I .
LDFLAGS = -z max-page-size=4096

QEMU = qemu-system-riscv64

K=kernel
U=user

OBJS = \
	$K/entry.o \
	$K/start.o \
	$K/console.o \
	$K/printk.o \
	$K/uart.o \
	$K/kalloc.o \
	$K/spinlock.o \
	$K/string.o \
	$K/main.o \
	$K/vm.o \
	$K/proc.o \
	$K/swtch.o \
	$K/trampoline.o \
	$K/trap.o \
	$K/syscall.o \
	$K/sysproc.o \
	$K/bio.o \
	$K/fs.o \
	$K/log.o \
	$K/crash.o \
	$K/sleeplock.o \
	$K/file.o \
	$K/exec.o \
	$K/sysfile.o \
	$K/kernelvec.o \
	$K/plic.o \
	$K/virtio_disk.o

$K/kernel: $(OBJS) $K/kernel.ld
	$(LD) $(LDFLAGS) -T $K/kernel.ld -o $@ $(OBJS)

$K/%.o: $K/%.c
	$(CC) $(CFLAGS) -I kernel -c -o $@ $<

$K/%.o: $K/%.S
	$(CC) $(CFLAGS) -I kernel -c -o $@ $<

ULIB = $U/ulib.o $U/usys.o $U/printf.o $U/common.o

_%: %.o $(ULIB) $U/user.ld
	$(LD) $(LDFLAGS) -T $U/user.ld -o $@ $< $(ULIB)
	$(OBJCOPY) -S $@

$U/usys.S: $U/usys.pl
	perl $U/usys.pl > $U/usys.S

$U/usys.o : $U/usys.S
	$(CC) $(CFLAGS) -I . -c -o $@ $<

mkfs/mkfs: mkfs/mkfs.c $K/fs.h $K/param.h
	gcc -Wno-unknown-attributes -I . -o $@ $<

.PRECIOUS: %.o

UPROGS = init sh hi spin badecall bufstorm badaccess memcap
UPROGS += bench lottery_test stride_test mlfq_test alt
UPROGS += zerocopy cowpair echo cowtest
UPROGS += fsstress cat crashtest fstest

fs.img: mkfs/mkfs $(patsubst %,$U/_%,$(UPROGS))
	./mkfs/mkfs fs.img $(patsubst %,$U/_%,$(UPROGS))

ifndef CPUS
CPUS := 1
endif

QEMUOPTS = -machine virt -bios none -kernel $K/kernel -m 128M -smp $(CPUS) -nographic
QEMUOPTS += -global virtio-mmio.force-legacy=false
QEMUOPTS += -drive file=fs.img,if=none,format=raw,id=x0
QEMUOPTS += -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0

qemu: $K/kernel fs.img
	$(QEMU) $(QEMUOPTS)

clean:
	rm -f */*.o \
	$K/kernel fs.img mkfs/mkfs $U/usys.S $(patsubst %,$U/_%,$(UPROGS))
