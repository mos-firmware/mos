# Screenshot a running esp-emu session over its GDB stub.
#
# This is a TEMPLATE. tools/emu/run.sh substitutes the @...@ placeholders and
# feeds the result to `riscv32-esp-elf-gdb -x`. To run it by hand, replace them
# yourself:
#
#   @ELF@    os/build/int8/mos_core.elf           (needs DWARF, not stripped)
#   @PORT@   gdb stub port passed to esp-emu        (--gdb PORT)
#   @OUT@    where to write the raw 1bpp dump       (e.g. /tmp/fb.bin)
#   @BYTES@  107008 = 88 (stride) * 1216 (height)   (MOS_FB_STRIDE * UI height)
#
# The breakpoint is on the first refresh: by then the shell has drawn the home
# screen into s_fb.bits (mos_hal_epd.c), which is exactly what the panel gets.
# Start the emulator with --gdb PORT --gdb-halt so it cannot get past the first
# flush before this script attaches.
set pagination off
set confirm off
set print elements 0
file @ELF@
target remote :@PORT@
break mos_epd_flush
continue
printf "screenshot: flush mode=%d, ui canvas at %p\n", mode, s_fb.bits
dump binary memory @OUT@ s_fb.bits s_fb.bits+@BYTES@
detach
quit
