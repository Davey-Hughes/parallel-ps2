#!/bin/sh
# Called by build.sh after the existing Save API fixture.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
driver=$1
core=$2
work=$3

trace()
{
	trace_file=$1
	shift
	timeout 300 strace -f -y -s 512 \
		-e trace=%file,fchdir,write,writev,pwrite64,pwritev,pwritev2,ftruncate,fallocate,fsync,fdatasync,fchmod,fchown,fsetxattr,fremovexattr,copy_file_range,splice,sendfile,mmap,mmap2 \
		-o "$trace_file" "$@"
}

audit()
{
	awk -v key="$1" -v phase="$1" -v mode="$2" -v root="$root" \
		-v cache="$root/$1" -v cwd="$3" -v diagnostic="$4" \
		-f "$DIR/cache-audit.awk" "$5"
}

root="$work/calibration"
mkdir -p "$root/probe" "$root/prior"
${CC:-cc} -std=gnu89 -Wall -Wextra -Werror=declaration-after-statement \
	-o "$work/audit-probe" "$DIR/audit-probe.c"
cp -a "$root" "$work/calibration-before"
(
	cd "$root"
	trace "$work/probe.trace" "$work/audit-probe"
) >"$work/probe.log" 2>&1
audit probe lifecycle-probe "$root" "$work/probe.log" "$work/probe.trace"
diff -r "$work/calibration-before" "$root"
(
	cd "$root"
	trace "$work/fchdir.trace" "$work/audit-probe" fchdir
) >"$work/fchdir.log" 2>&1
if audit probe lifecycle-probe "$root" "$work/fchdir.log" "$work/fchdir.trace" >"$work/fchdir.audit"; then
	echo "FAIL: audit missed successful fchdir"
	exit 1
fi
grep 'cwd changed during audit: fchdir(' "$work/fchdir.audit"
diff -r "$work/calibration-before" "$root"

root="$work/lifecycle"
mkdir "$work/vfs-probe"
for dir in cwd home config cache data state tmp saves content; do
	mkdir -p "$root/$dir"
done
"$driver" "$core" "$root" --prepare-lifecycle
cp -a "$root" "$work/lifecycle-before"
(
	cd "$root/cwd"
	export HOME="$root/home" XDG_CONFIG_HOME="$root/config" XDG_CACHE_HOME="$root/cache"
	export XDG_DATA_HOME="$root/data" XDG_STATE_HOME="$root/state"
	export TMPDIR="$root/tmp" TEMP="$root/tmp" TMP="$root/tmp"
	"$driver" "$core" "$work/vfs-probe" --probe-vfs >"$work/vfs.log" 2>&1
	trace "$work/lifecycle.trace" "$driver" "$core" "$root" --lifecycle
) >"$work/lifecycle.log" 2>&1 || { cat "$work/vfs.log" "$work/lifecycle.log"; exit 1; }
cat "$work/vfs.log" "$work/lifecycle.log"

status=0
for phase in failed-secondary boot-primary-first boot-secondary boot-primary-again \
	failed-read-only boot-legacy boot-read-only failed-unknown boot-unknown boot-primary-last; do
	case "$phase" in
		boot-primary-*|boot-legacy)
			audit "$phase" lifecycle-primary "$root/$phase/cwd" "$work/lifecycle.log" "$work/lifecycle.trace" || status=1
			# Check the positive output here, then omit these writable
			# subtrees from the byte-and-directory comparison.
			for card in Mcd001.ps2 Mcd002.ps2; do
				[ "$(wc -c <"$root/$phase/pcsx2/memcards/$card")" -eq 8650752 ] || status=1
			done
			;;
		*)
			audit "$phase" lifecycle-protected "$root/$phase/cwd" "$work/lifecycle.log" "$work/lifecycle.trace" || status=1
			case "$phase" in
				boot-*)
					awk -v phase="$phase" -v path="$root/$phase/pcsx2/bios/saveapi.nvm" '
						/ openat\(/ && index($0, "\"" path "\"") && /O_RDONLY/ { reads++ }
						END {
							printf "audit %s: NVRAM read opens %u (expected 1 across boot and reset)\n", phase, reads
							exit reads != 1
						}
					' "$work/lifecycle.trace" || status=1
					;;
			esac
			;;
	esac
done
diff -r -x 'boot-primary-*' -x boot-legacy "$work/lifecycle-before" "$root" || status=1
exit "$status"
