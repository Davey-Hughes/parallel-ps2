#!/bin/sh
# Real renderer cache I/O through vknegotiate's synthetic BIOS frontend.
# Set LRPS2_CORE and LRPS2_SAVEAPI_INCLUDE to a Save API build and header.
# Linux strace also sees native VFS mutations which bypass the frontend.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$DIR/../.." && pwd)
INC=${LRPS2_SAVEAPI_INCLUDE:-"$ROOT/libretro/libretro-common/include"}
CORE=${LRPS2_CORE:-"$ROOT/pcsx2_libretro.so"}
case "$CORE" in /*) ;; *) CORE="$PWD/$CORE" ;; esac
WORK=${LRPS2_CACHE_WORK:-$(mktemp -d)}
if [ -z "${LRPS2_CACHE_WORK:-}" ]; then
	trap 'rm -rf "${WORK:?}"' EXIT
fi
WORK=$(CDPATH= cd -- "$WORK" && pwd -P)
grep -q '^#define RETRO_ENVIRONMENT_GET_SAVE_FRONTEND_INTERFACE ' "$INC/libretro.h"

trace_command()
{
	limit=$1
	trace_file=$2
	shift 2
	timeout "$limit" strace -f -y -s 512 \
		-e trace=%file,fchdir,write,writev,pwrite64,pwritev,pwritev2,ftruncate,fallocate,fsync,fdatasync,fchmod,fchown,fsetxattr,fremovexattr,copy_file_range,splice,sendfile,mmap,mmap2 \
		-o "$trace_file" "$@"
}

audit_trace()
{
	awk -v key="$1" -v root="$WORK" -v cache="$2" -v cwd="$3" \
		-v diagnostic="$4" -v mode="$5" -f "$DIR/cache-audit.awk" "$6"
}

# A failed mkdir on the cache root, a failed rmdir, and successful
# create/remove pairs outside the cache. None leaves a changed file.
probe="$WORK/audit-probe"
mkdir -p "$probe/cache" "$probe/tmp"
(
	cd "$probe"
	trace_command 30 "$WORK/audit-probe.trace" sh -ec '
		printf "saveapi cache audit begin\n"
		if mkdir "$1/cache" 2>/dev/null; then exit 1; fi
		mkdir transient
		rmdir transient
		if rmdir missing 2>/dev/null; then exit 1; fi
		: > tmp/disposable
		rm tmp/disposable
	' probe "$probe"
) >"$WORK/audit-probe.log" 2>&1
audit_trace audit-probe "$probe/cache" "$probe" "$WORK/audit-probe.log" probe "$WORK/audit-probe.trace"

${CC:-cc} -std=c99 -pedantic -Wall -O2 ${CFLAGS:-} -I "$INC" \
	-isystem "$ROOT/3rdparty/vulkan-headers/include" \
	-o "$WORK/vknegotiate" "$ROOT/tests/vknegotiate/main.c" -ldl -lpthread
${CC:-cc} -std=c89 -pedantic -Wall -Wno-long-long -O2 ${CFLAGS:-} -I "$INC" \
	-o "$WORK/swdraw" "$ROOT/tests/swdraw/main.c" -ldl
"$WORK/swdraw" --bios "$WORK/field.bin" scan_field >/dev/null
"$WORK/swdraw" --bios "$WORK/line.bin" aa1_line >/dev/null

export MESA_SHADER_CACHE_DISABLE=true
fail=0
for backend in vk pgs sw; do
	case "$backend" in
		vk) renderer=Vulkan; bios=field; files="vulkan_pipelines.bin vulkan_pipeline_list.bin vulkan_shaders.idx" ;;
		pgs) renderer=paraLLEl-GS; bios=field; files="pgs_pipeline_cache.bin pgs_pipeline_list.bin" ;;
		sw) renderer="Software (HW)"; bios=line; files="" ;;
	esac
	for lane in primary missing warm corrupt; do
		key="$backend-$lane"
		system="$WORK/$key"
		cache="$system/pcsx2/cache"
		mkdir -p "$cache" "$system/pcsx2/bios" "$system/tmp"
		for dir in home config cache data state saves content; do
			mkdir -p "$system/$dir"
		done
		instance=secondary
		options=
		if [ "$lane" = primary ]; then
			instance=primary
		elif [ "$lane" = warm ]; then
			cp "$WORK/$backend-primary/pcsx2/cache/"* "$cache/"
		elif [ "$lane" = corrupt ]; then
			options=pcsx2_disable_shader_cache=disabled
			for name in $files; do
				printf 'invalid %s\n' "$name" >"$cache/$name"
			done
			if [ "$backend" = sw ]; then
				# Seed the tier file(s) the primary control really used.
				for primary in "$WORK/$backend-primary/pcsx2/cache/"sw_draw_keys_*.bin; do
					[ -f "$primary" ] || exit 1
					printf 'invalid scanline keys\n' >"$cache/${primary##*/}"
				done
			fi
		fi
		# vknegotiate installs this fixture before the audit marker.
		cp "$WORK/$bios.bin" "$system/pcsx2/bios/lrps2_vknegotiate.bin"
		cp -R "$system" "$WORK/$key-before"
		trace="$WORK/$key.trace"
		log="$WORK/$key.log"
		if ! (
			cd "$system"
			export TMPDIR="$system/tmp" TMP="$system/tmp" TEMP="$system/tmp"
			export HOME="$system/home" XDG_CONFIG_HOME="$system/config" XDG_CACHE_HOME="$system/cache"
			export XDG_DATA_HOME="$system/data" XDG_STATE_HOME="$system/state"
			export VN_SAVE_INSTANCE="$instance" VN_RENDERER="$renderer" LRPS2_BIOS="$WORK/$bios.bin"
			export VN_OPTIONS="$options" VN_OPTIONS_AT='16:pcsx2_disable_shader_cache=disabled;pcsx2_deinterlace_mode=Bob BFF'
			export VN_VERBOSE=1 VN_FRAMES=45 VN_HASH_IMAGE=1 VN_COUNT_PIPELINES=1 VN_IDLE_BIOS=1
			trace_command 300 "$trace" "$WORK/vknegotiate" "$CORE" "$system" v2
		) >"$log" 2>&1 ||
			! grep -q "Save API instance: $instance" "$log" ||
			! grep -q 'options refreshed at run 16' "$log" ||
			! grep -q 'image: .*hash ' "$log" ||
			! grep -q 'savestate round trip:' "$log" ||
			! grep -q 'Save API audit: context destroyed' "$log" ||
			! grep -q '^vknegotiate v2: ok' "$log"; then
			cat "$log"
			echo "FAIL: $key did not boot, draw and close through Save API"
			exit 1
		fi
		if ! audit_trace "$key" "$cache" "$system" "$log" "$instance" "$trace"; then
			fail=1
		fi
		if [ "$lane" = primary ]; then
			case "$backend" in
				vk) [ -s "$cache/vulkan_pipelines.bin" ] && [ -s "$cache/vulkan_pipeline_list.bin" ] ;;
				pgs) [ -s "$cache/pgs_pipeline_cache.bin" ] && [ -s "$cache/pgs_pipeline_list.bin" ] ;;
				sw) find "$cache" -name 'sw_draw_keys_*.bin' -size +0c | grep -q . ;;
			esac || { echo "FAIL: $key did not emit its caches"; fail=1; }
		elif ! diff -r "$WORK/$key-before" "$system"; then
			fail=1
		fi
		picture=$(sed -n 's/.*image: .*hash //p' "$log")
		if [ "$lane" = primary ]; then
			primary_picture=$picture
		elif [ "$picture" != "$primary_picture" ]; then
			echo "FAIL: $key presented $picture, primary presented $primary_picture"
			fail=1
		fi
	done
done
exit "$fail"
