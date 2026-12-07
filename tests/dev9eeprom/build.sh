#!/bin/sh
# The real DEV9 and ATA units built as C89: EEPROM mappings, flash
# persistence and the SPEED FIFO on HDD reopen. Built with the address
# and undefined sanitizers where the compiler has them. CI's SANFLAGS,
# or SANITIZER, pass through.
set -e
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$DIR/../.." && pwd)
CC=${CC:-cc}
SANFLAGS="${SANFLAGS:-}"
[ -n "$SANITIZER" ] && SANFLAGS="-fsanitize=$SANITIZER"
EXE=""
RUN=""
LDSTATIC=""
THREADS="-pthread"
case "$(uname -s 2>/dev/null)" in
  MINGW*|MSYS*|CYGWIN*) EXE=.exe; THREADS="" ;;
esac
case "$("$CC" -dumpmachine 2>/dev/null)" in
  *mingw*)
    EXE=.exe
    LDSTATIC=-static
    THREADS=""
    [ "$(uname -s 2>/dev/null)" = Linux ] && RUN="${WINE:-wine}"
    ;;
  aarch64*)
    [ "$(uname -m 2>/dev/null)" != aarch64 ] && RUN="${QEMU:-qemu-aarch64} -L /usr/aarch64-linux-gnu"
    ;;
esac
# The sanitizers where the toolchain links them: not mingw, not a cross
# build run under qemu.
if [ -z "$SANFLAGS" ] && [ -z "$RUN" ] && [ -z "$EXE" ] &&
   echo 'int main(void){return 0;}' | "$CC" -x c -fsanitize=address,undefined -o "$DIR/.san" - 2>/dev/null; then
	SANFLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all"
fi
rm -f "$DIR/.san"
LC="$ROOT/libretro/libretro-common"
P="$ROOT/pcsx2"
A="$P/DEV9/ATA"
INC="-I $ROOT -I $P -I $ROOT/common -I $LC/include"
SRC="$DIR/main.c $P/DEV9/flash.c $P/DEV9/smap.c \
  $A/ATA_State.c $A/ATA_Transfer.c $A/ATA_Info.c $A/HddImage.c \
  $A/Commands/ATA_Command.c $A/Commands/ATA_CmdDMA.c $A/Commands/ATA_CmdExecuteDeviceDiag.c \
  $A/Commands/ATA_CmdNoData.c $A/Commands/ATA_CmdPIOData.c $A/Commands/ATA_CmdSMART.c $A/Commands/ATA_SCE.c \
  $LC/rthreads/rthreads.c $LC/rthreads/retro_eventcount.c $LC/rthreads/retro_procbarrier.c \
  $LC/formats/chd/rchd.c $LC/encodings/encoding_crc32.c $LC/encodings/encoding_huffman.c \
  $LC/encodings/encoding_deflate.c $LC/features/features_cpu.c \
  $LC/file/file_path.c $LC/file/file_path_io.c $LC/compat/compat_strl.c $LC/compat/fopen_utf8.c \
  $LC/encodings/encoding_utf.c $LC/string/stdstring.c $LC/string/rstrtod.c $LC/time/rtime.c \
  $LC/streams/file_stream.c $LC/vfs/vfs_implementation.c"
"$CC" -std=gnu89 -O1 -g -Wall -Werror=declaration-after-statement -D_GNU_SOURCE \
	-DHAVE_THREADS -DHAVE_RCHD_DEFLATE $SANFLAGS $INC $LDSTATIC \
	-o "$DIR/dev9eeprom_test$EXE" $SRC $THREADS
cd "$DIR"
rm -rf dev9eeprom_work
$RUN "./dev9eeprom_test$EXE"
rm -rf dev9eeprom_work
