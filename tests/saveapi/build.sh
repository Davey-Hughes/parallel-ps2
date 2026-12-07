#!/bin/sh
# Run the Save API fixture against a built core. LRPS2_SAVEAPI_INCLUDE
# points to the trial header's directory; the synced header has no API.
# LRPS2_SAVEAPI_TRACE can retain the Linux syscall audit after the run.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$DIR/../.." && pwd)
INC=${LRPS2_SAVEAPI_INCLUDE:-"$ROOT/libretro/libretro-common/include"}
if ! grep -q '^#define RETRO_ENVIRONMENT_GET_SAVE_FRONTEND_INTERFACE ' "$INC/libretro.h"; then
	if [ -n "${LRPS2_SAVEAPI_INCLUDE:-}" ]; then
		echo "FAIL: no Save API in $INC/libretro.h"
		exit 1
	fi
	echo "skip: Save API header unavailable (set LRPS2_SAVEAPI_INCLUDE)"
	exit 0
fi

OS=$(uname -s)
case "$OS" in
	MINGW*|MSYS*|CYGWIN*) LIBS="";  SUFFIX=dll ;;
	Darwin)               LIBS="";  SUFFIX=dylib ;;
	*)                    LIBS="-ldl"; SUFFIX=so ;;
esac
CORE=${LRPS2_CORE:-"$ROOT/pcsx2_libretro.$SUFFIX"}
SCRATCH=$(mktemp -d)
SCRATCH=$(CDPATH= cd -- "$SCRATCH" && pwd -P)
trap 'rm -rf "${SCRATCH:?}"' EXIT
${CC:-cc} -std=c89 -pedantic -Wall -Wextra -Wno-long-long -O2 ${CFLAGS:-} \
	-I "$INC" -o "$SCRATCH/saveapi" "$DIR/main.c" $LIBS

if [ ! -f "$CORE" ]; then
	if [ -n "${LRPS2_CORE:-}" ]; then
		echo "FAIL: core not found at $CORE"
		exit 1
	fi
	echo "skip: no core at $CORE (set LRPS2_CORE)"
	exit 0
fi
if [ "$OS" != Linux ]; then
	echo "skip: native syscall audit requires Linux strace"
	exit 0
fi
if ! command -v strace >/dev/null; then
	echo "FAIL: strace is required to audit attempted native mkdir"
	exit 1
fi

TRACE=${LRPS2_SAVEAPI_TRACE:-"$SCRATCH/syscalls.log"}
test_status=0
timeout 300 strace -f -s 128 -e trace=%file,write -o "$TRACE" \
	"$SCRATCH/saveapi" "$CORE" "$SCRATCH" || test_status=$?

# Hybrid VFS resolves native paths without frontend callbacks. Count every
# mkdir (including failures) during each failed-load case, then correlate
# the first write attempt with the frontend's GET marker.
audit_status=0
for mode in primary secondary read-only unknown legacy; do
	case "$mode" in
		primary|legacy) allow=1 ;;
		*)              allow=0 ;;
	esac
	awk -v mode="$mode" -v root="$SCRATCH/$mode" -v allow="$allow" '
		index($0, "write(1, \"saveapi BEGIN " mode "\\n\"") { begin = NR }
		index($0, "write(1, \"saveapi GET " mode "\\n\"") { get = NR }
		index($0, "write(1, \"saveapi END " mode "\\n\"") { end = NR }
		$0 ~ / (mkdir|mkdirat)\(/ {
			if (!begin && index($0, "\"" root "\""))
				system_dir = NR
			if (begin && !end) {
				mkdirs++
				if (!first)
					first = NR
			}
		}
		index($0, "\"" root "/") || index($0, "\"" root "\"") {
			if (begin && !end && !first &&
			    ($0 ~ / (creat|rename|renameat|renameat2|unlink|unlinkat|rmdir|truncate|link|linkat|symlink|symlinkat)\(/ ||
			     ($0 ~ / (open|openat)\(/ && $0 ~ /O_(CREAT|TRUNC|WRONLY|RDWR)/)))
				first = NR
		}
		END {
			printf "audit %s: GET line %u, first mutation line %u, native mkdir attempts %u\n",
				mode, get, first, mkdirs
			if (!system_dir || !begin || !end || system_dir >= begin ||
			    !get || get <= begin || get >= end || (first && first <= get) ||
			    (allow && (!mkdirs || !first)) || (!allow && mkdirs)) {
				print "FAIL " mode ": startup syscall audit"
				exit 1
			}
		}
	' "$TRACE" || audit_status=1
done

# Both mounted paths remain core-owned even when the frontend keeps only
# one item. A new secondary load mounts the same setup read-only and
# submits no items, as checked by the C fixture.
for mode in cards-partial cards-partial-secondary; do
	case "$mode" in
		cards-partial) access=O_RDWR ;;
		*)             access=O_RDONLY ;;
	esac
	awk -v mode="$mode" -v root="$SCRATCH/$mode/pcsx2/memcards/" -v access="$access" '
		index($0, "write(1, \"saveapi BEGIN " mode "\\n\"") { begin = NR }
		index($0, "write(1, \"saveapi LOADED " mode "\\n\"") { loaded = NR }
		index($0, "write(1, \"saveapi END " mode "\\n\"") { end = NR }
		begin && !end && index($0, "\"" root "Mcd00") {
			if (!loaded && $0 ~ / (open|openat)\(/ && index($0, access)) {
				if (index($0, root "Mcd001.ps2\""))
					first++
				if (index($0, root "Mcd002.ps2\""))
					second++
			}
			if (access == "O_RDONLY" &&
			    ($0 ~ / (creat|rename|renameat|renameat2|unlink|unlinkat|truncate)\(/ ||
			    ($0 ~ / (open|openat)\(/ && $0 ~ /O_(CREAT|TRUNC|WRONLY|RDWR)/)))
				mutations++
		}
		END {
			printf "audit %s: %s card1 %u, card2 %u, disallowed mutations %u\n",
				mode, access, first, second, mutations
			if (!begin || !loaded || !end || !first || !second || mutations)
				exit 1
		}
	' "$TRACE" || audit_status=1
done
[ "$test_status" -eq 0 ] && [ "$audit_status" -eq 0 ]
