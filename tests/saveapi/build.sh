#!/bin/sh
# Run the Save API fixture against a built core. LRPS2_SAVEAPI_INCLUDE
# points to the trial header's directory; the synced header has no API.
# LRPS2_SAVEAPI_TRACE can retain the Linux syscall audit after the run.
# LRPS2_SAVEAPI_LIFECYCLE_WORK retains the lifecycle traces and fixtures
# in a new directory.
# LRPS2_SAVEAPI_RENDERER_CACHE=1 also exercises the Vulkan renderer caches.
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
case "$CORE" in /*) ;; *) CORE="$PWD/$CORE" ;; esac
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
	echo "FAIL: strace is required to audit native mutation attempts"
	exit 1
fi

TRACE=${LRPS2_SAVEAPI_TRACE:-"$SCRATCH/syscalls.log"}
case "$TRACE" in /*) ;; *) TRACE="$PWD/$TRACE" ;; esac
mkdir "$SCRATCH/fixtures"
for dir in cwd tmp home config cache data state; do
	mkdir "$SCRATCH/fixtures/$dir"
done
work="$SCRATCH/fixtures"
test_status=0
(
	cd "$work/cwd"
	export HOME="$work/home" XDG_CONFIG_HOME="$work/config" XDG_CACHE_HOME="$work/cache"
	export XDG_DATA_HOME="$work/data" XDG_STATE_HOME="$work/state"
	export TMPDIR="$work/tmp" TEMP="$work/tmp" TMP="$work/tmp"
	timeout 300 strace -f -y -s 1024 -e trace=%file,fchdir,write,pwrite64,ftruncate,fallocate -o "$TRACE" \
		"$SCRATCH/saveapi" "$CORE" "$work"
) || test_status=$?

# Hybrid VFS resolves native paths without frontend callbacks. Count every
# mkdir (including failures) during each failed-load case, then correlate
# the first write attempt with the frontend's GET marker.
audit_status=0
for mode in primary secondary read-only unknown legacy; do
	case "$mode" in
		primary|legacy) allow=1 ;;
		*)              allow=0 ;;
	esac
	awk -v mode="$mode" -v root="$work/$mode" -v allow="$allow" '
		/ write\(1[<,]/ && index($0, "\"saveapi BEGIN " mode "\\n\"") { begin = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi GET " mode "\\n\"") { get = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi END " mode "\\n\"") { end = NR }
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

# Follow the firmware writers through normal boot and unload. Include
# failed mutations and temporary paths, not just files left on disk.
for mode in boot-primary-first boot-secondary boot-primary-again; do
	case "$mode" in
		boot-secondary) allow=0 ;;
		*)              allow=1 ;;
	esac
	awk -v mode="$mode" -v scratch="$work/" -v root="$work/$mode/pcsx2/bios/saveapi." -v allow="$allow" '
		/ write\(1[<,]/ && index($0, "\"saveapi BEGIN " mode "\\n\"") { begin = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi END " mode "\\n\"") { end = NR }
		begin && !end {
			open = $0 ~ / (open|openat)\(/
			write_open = open && $0 ~ /O_(CREAT|TRUNC|WRONLY|RDWR)/
			mutates = write_open || $0 ~ / (creat|rename|renameat|renameat2|unlink|unlinkat|truncate)\(/
			is_write = $0 ~ / (write|pwrite64)\(/
			# For writes, inspect the descriptor annotation, never the data.
			path = is_write ? substr($0, 1, index($0, ",") - 1) : $0
			if (mutates || is_write) {
				if (index(path, root "mec")) mec++
				if (index(path, root "nvm")) nvm++
			}
			if (index(path, scratch) && index(path, "/pcsx2/bios/saveapi.flash")) {
				if (index(path, root "flash")) {
					if (mutates || is_write) flash++
					if (open && !write_open && /O_RDONLY/) read_here++
				} else {
					if (mutates || is_write) other_write++
					if (open && !write_open && /O_RDONLY/) other_read++
				}
			}
		}
		END {
			printf "audit %s: flash read opens current %u other %u; mutation attempts MEC %u NVRAM %u flash current %u other %u\n",
				mode, read_here, other_read, mec, nvm, flash, other_write
			if (!begin || !end || !read_here || other_read || other_write ||
			    (allow ? !mec || !nvm : mec || nvm || flash || read_here != 1))
				exit 1
		}
	' "$TRACE" || audit_status=1
done

# Both mounted paths remain core-owned even when the frontend keeps only
# one item. Non-primary loads describe both paths, but open them read-only.
for mode in cards-partial cards-partial-secondary cards-partial-readonly cards-partial-unknown; do
	case "$mode" in
		cards-partial) access=O_RDWR ;;
		*)             access=O_RDONLY ;;
	esac
	awk -v mode="$mode" -v root="$work/$mode/pcsx2/memcards/" -v access="$access" '
		/ write\(1[<,]/ && index($0, "\"saveapi BEGIN " mode "\\n\"") { begin = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi LOADED " mode "\\n\"") { loaded = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi END " mode "\\n\"") { end = NR }
		begin && !end && (index($0, "\"" root "Mcd00") || index($0, "<" root "Mcd00")) {
			if (!loaded && $0 ~ / (open|openat)\(/ && index($0, access)) {
				if (index($0, root "Mcd001.ps2\""))
					first++
				if (index($0, root "Mcd002.ps2\""))
					second++
			}
			if (access == "O_RDONLY" &&
			    ($0 ~ / (write|pwrite64|creat|rename|renameat|renameat2|unlink|unlinkat|truncate)\(/ ||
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

if [ "${LRPS2_SAVEAPI_CARD_OPS:-}" = 1 ]; then
	awk -v path="$work/cards-multitap/pcsx2/memcards/Mcd-Multitap1-Slot02.ps2" '
		/ write\(1[<,]/ && index($0, "\"saveapi BEGIN cards-multitap\\n\"") { begin = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi LOADED cards-multitap\\n\"") { loaded = NR }
		begin && !loaded && / (open|openat)\(/ && /O_RDWR/ && index($0, "\"" path "\"") { opened++ }
		END {
			printf "audit cards-multitap: optional file mounted with %u writable open(s)\n", opened
			if (!begin || !loaded || !opened)
				exit 1
		}
	' "$TRACE" || audit_status=1
fi
for mode in hdd-missing-primary hdd-missing-secondary hdd-existing-secondary hdd-python2-secondary hdd-runtime-secondary; do
	awk -v mode="$mode" -v path="$work/$mode/pcsx2/DEV9hdd.raw" '
		/ write\(1[<,]/ && index($0, "\"saveapi BEGIN " mode "\\n\"") { begin = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi LOADED " mode "\\n\"") { loaded = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi REOPEN " mode "\\n\"") { reopen = NR }
		/ write\(1[<,]/ && index($0, "\"saveapi END " mode "\\n\"") { end = NR }
		begin && !end && (index($0, "\"" path "\"") || index($0, "<" path ">")) {
			if ($0 ~ / (open|openat)\(/ && /O_RDONLY/ && / = [0-9]+</) {
				if (!loaded) boot_reads++
				if (reopen) reopen_reads++
			}
			if ($0 ~ / (write|pwrite64|creat|truncate|ftruncate|fallocate|unlink|unlinkat|rename|renameat|renameat2)\(/ ||
			    ($0 ~ / (open|openat)\(/ && /O_(CREAT|TRUNC|WRONLY|RDWR)/)) {
				mutations++
				if (reopen) reopen_mutations++
			}
		}
		END {
			printf "audit %s: boot read opens %u, runtime read opens %u, mutation attempts %u (runtime %u)\n",
				mode, boot_reads, reopen_reads, mutations, reopen_mutations
			if (!begin || !loaded || !end)
				exit 1
			if (mode == "hdd-missing-primary")
				exit !mutations
			if (mode == "hdd-missing-secondary")
				exit !!mutations
			if (mode == "hdd-runtime-secondary")
				exit !reopen || mutations
			if (mode == "hdd-existing-secondary")
				exit !boot_reads || !reopen_reads || mutations
			exit !boot_reads || mutations
		}
	' "$TRACE" || audit_status=1
done

[ "$test_status" -eq 0 ] && [ "$audit_status" -eq 0 ] || exit 1
LIFECYCLE=${LRPS2_SAVEAPI_LIFECYCLE_WORK:-"$SCRATCH/lifecycle-work"}
mkdir "$LIFECYCLE"
LIFECYCLE=$(CDPATH= cd -- "$LIFECYCLE" && pwd -P)
sh "$DIR/lifecycle.sh" "$SCRATCH/saveapi" "$CORE" "$LIFECYCLE"
if [ "${LRPS2_SAVEAPI_RENDERER_CACHE:-}" = 1 ]; then
	sh "$DIR/cache.sh"
fi
