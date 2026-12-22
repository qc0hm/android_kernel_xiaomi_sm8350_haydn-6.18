#!/system/bin/sh
# Crystal HybridSwap / LZ4KD / LZ4KDS / SDDC test script
# Run on the phone as root:
#   su -c 'sh /data/local/tmp/test_crystal_zram.sh'
# Optional full writeback test:
#   su -c 'TEST_WRITEBACK=1 sh /data/local/tmp/test_crystal_zram.sh'
#
# The script does NOT touch zram0 (the active Android swap). It creates a
# temporary zram device via /sys/class/zram-control/hot_add, tests algorithms
# there, then removes it. Output is printed and also saved to
# /data/local/tmp/crystal_zram_test.log

LOG=/data/local/tmp/crystal_zram_test.log
TMP=/data/local/tmp/crystal_zram_test
ID=""
LOOP=""

say() {
	printf '%s\n' "$*"
	printf '%s\n' "$*" >> "$LOG"
}

show_file() {
	say "--- $1 ---"
	if [ -r "$1" ]; then
		while IFS= read -r line; do
			printf '%s\n' "$line"
			printf '%s\n' "$line" >> "$LOG"
		done < "$1"
	else
		say "(not found)"
	fi
}

show_head() {
	n=$2
	say "--- $1 (first $n lines) ---"
	if [ -r "$1" ]; then
		i=0
		while IFS= read -r line; do
			[ "$i" -ge "$n" ] && break
			printf '%s\n' "$line"
			printf '%s\n' "$line" >> "$LOG"
			i=$((i + 1))
		done < "$1"
	else
		say "(not found)"
	fi
}

cleanup() {
	if [ -n "$LOOP" ]; then
		losetup -d "$LOOP" 2>/dev/null
		LOOP=""
	fi
	if [ -n "$ID" ] && [ -e /sys/class/zram-control/hot_remove ]; then
		echo "$ID" > /sys/class/zram-control/hot_remove 2>/dev/null
		ID=""
	fi
	rm -rf "$TMP" 2>/dev/null
}
trap cleanup EXIT INT TERM

if [ "$(id -u)" != "0" ]; then
	echo "Please run as root: su -c 'sh /data/local/tmp/test_crystal_zram.sh'"
	exit 1
fi

: > "$LOG"
mkdir -p "$TMP"

say "============================================================"
say " Crystal HybridSwap zram test"
say "============================================================"
say "date: $(date 2>/dev/null)"
say "kernel: $(uname -a)"
say "cmdline: $(cat /proc/cmdline 2>/dev/null)"
say ""

# ------------------------------------------------------------
# 1. basic driver / zram0 inspection (read only)
# ------------------------------------------------------------
say "========== 1. Driver / active zram0 =========="
say "crystal debugfs:"
if [ -d /sys/kernel/debug/crystal_hybridswap ]; then
	say "  [OK] /sys/kernel/debug/crystal_hybridswap"
else
	mount -t debugfs none /sys/kernel/debug 2>/dev/null
	if [ -d /sys/kernel/debug/crystal_hybridswap ]; then
		say "  [OK] /sys/kernel/debug/crystal_hybridswap (debugfs mounted)"
	else
		say "  [--] /sys/kernel/debug/crystal_hybridswap not mounted/present"
	fi
fi
if [ -r /sys/kernel/debug/crystal_hybridswap/stats ]; then
	show_head /sys/kernel/debug/crystal_hybridswap/stats 25
fi

if [ -d /sys/block/zram0 ]; then
	show_file /sys/block/zram0/comp_algorithm
	show_file /proc/swaps
	show_file /sys/block/zram0/mm_stat
	show_file /sys/block/zram0/sddc_stat
	show_file /sys/block/zram0/hybridswap_enable
	show_file /sys/block/zram0/bd_stat
	show_file /sys/block/zram0/zms_stat
else
	say "zram0 not present"
fi

dmesg 2>/dev/null | grep -iE 'crystal|zram|sddc|lz4kd' | tail -30 > "$TMP/dmesg.txt"
show_file "$TMP/dmesg.txt"
say ""

# ------------------------------------------------------------
# 2. Create temporary zram device
# ------------------------------------------------------------
say "========== 2. Create temporary zram device =========="
if [ ! -e /sys/class/zram-control/hot_add ]; then
	say "[FAIL] /sys/class/zram-control/hot_add missing"
	exit 1
fi
ID=$(cat /sys/class/zram-control/hot_add 2>/dev/null)
if [ -z "$ID" ]; then
	say "[FAIL] hot_add returned no device id"
	exit 1
fi
say "created zram$ID"

DEV=/sys/block/zram$ID
BLK=/dev/block/zram$ID
[ -e "$BLK" ] || BLK=/dev/zram$ID
if [ ! -e "$BLK" ]; then
	devnum=$(cat "$DEV/dev" 2>/dev/null)
	if [ -n "$devnum" ]; then
		maj=${devnum%%:*}
		min=${devnum##*:}
		mknod "$BLK" b "$maj" "$min" 2>/dev/null
	fi
fi
if [ ! -e "$BLK" ]; then
	say "[FAIL] block device node for zram$ID not found"
	exit 1
fi
say "sysfs: $DEV"
say "block: $BLK"
show_file "$DEV/comp_algorithm"

say "feature attributes on test zram:"
for f in comp_algorithm disksize reset mm_stat sddc_stat io_stat debug_stat \
	 bd_stat zms_stat writeback_cold_stat hybridswap_enable hybridswap_vmstat \
	 hybridswap_crystal_stat hybridswap_report; do
	if [ -e "$DEV/$f" ]; then
		say "  [OK] $f"
	else
		say "  [--] $f"
	fi
done
say ""

# ------------------------------------------------------------
# 3. Generate 1 MiB of similar, compressible pages
# ------------------------------------------------------------
say "========== 3. Generate test data =========="
BASE=""
for p in /system/build.prop /vendor/build.prop /product/build.prop; do
	if [ -s "$p" ]; then
		BASE="$p"
		break
	fi
done
if [ -n "$BASE" ]; then
	dd if="$BASE" of="$TMP/base" bs=4096 count=1 conv=sync 2>/dev/null
	say "base page from $BASE"
else
	i=0
	: > "$TMP/base.text"
	while [ $i -lt 80 ]; do
		printf 'crystal hybridswap zram lz4kd lz4kds sddc test page data line\n' >> "$TMP/base.text"
		i=$((i + 1))
	done
	dd if="$TMP/base.text" of="$TMP/base" bs=4096 count=1 conv=sync 2>/dev/null
	say "base page generated from text"
fi

: > "$TMP/test.bin"
i=0
while [ $i -lt 256 ]; do
	printf 'P%07d' "$i" > "$TMP/marker"
	cat "$TMP/marker" > "$TMP/page"
	if ! tail -c +9 "$TMP/base" >> "$TMP/page" 2>/dev/null; then
		dd if="$TMP/base" bs=1 skip=8 count=4088 >> "$TMP/page" 2>/dev/null
	fi
	cat "$TMP/page" >> "$TMP/test.bin"
	i=$((i + 1))
done
say "test.bin size: $(wc -c < "$TMP/test.bin" 2>/dev/null) bytes (expected 1048576)"
say ""

# ------------------------------------------------------------
# 4. Benchmark all available algorithms
# ------------------------------------------------------------
say "========== 4. Algorithm benchmark (1 MiB, similar pages) =========="
ALGS="lzo lzo-rle lz4 lz4hc zstd lz4kd lz4kds deflate 842"
for alg in $ALGS; do
	echo 1 > "$DEV/reset" 2>/dev/null
	if ! echo "$alg" > "$DEV/comp_algorithm" 2>/dev/null; then
		say "$alg: [SKIP] not available"
		continue
	fi
	echo 268435456 > "$DEV/disksize" 2>/dev/null

	dd if="$TMP/test.bin" of="$BLK" bs=4096 conv=fsync 2>/dev/null
	sleep 1

	if [ -r "$DEV/mm_stat" ]; then
		read orig comp rest < "$DEV/mm_stat"
		ratio="?"
		if [ -n "$comp" ] && [ "$comp" -gt 0 ] 2>/dev/null; then
			ratio=$((orig * 100 / comp))
		fi
		if [ "$ratio" = "?" ]; then
			say "$alg: orig=$orig comp=$comp ratio=?"
		else
			say "$alg: orig=$orig comp=$comp ratio=$((ratio / 100)).$((ratio % 100))x"
		fi
	else
		say "$alg: mm_stat missing"
	fi

	dd if="$BLK" of="$TMP/readback.bin" bs=4096 count=256 2>/dev/null
	if cmp -s "$TMP/test.bin" "$TMP/readback.bin"; then
		say "  readback: OK"
	else
		say "  readback: FAIL"
	fi
done
say ""

# ------------------------------------------------------------
# 5. LZ4KDS + SDDC check
# ------------------------------------------------------------
say "========== 5. LZ4KDS + SDDC check =========="
echo 1 > "$DEV/reset" 2>/dev/null
if echo lz4kds > "$DEV/comp_algorithm" 2>/dev/null; then
	echo 268435456 > "$DEV/disksize" 2>/dev/null
	dd if="$TMP/test.bin" of="$BLK" bs=4096 conv=fsync 2>/dev/null
	sleep 3

	show_file "$DEV/sddc_stat"
	read orig comp rest < "$DEV/mm_stat"
	ratio="?"
	if [ -n "$comp" ] && [ "$comp" -gt 0 ] 2>/dev/null; then
		ratio=$((orig * 100 / comp))
	fi
	if [ "$ratio" = "?" ]; then
		say "lz4kds mm_stat: orig=$orig comp=$comp ratio=?"
	else
		say "lz4kds mm_stat: orig=$orig comp=$comp ratio=$((ratio / 100)).$((ratio % 100))x"
	fi

	sddc=$(cat "$DEV/sddc_stat" 2>/dev/null)
	for key in enabled observed indexed worker_runs aliases deltas saved_bytes decode_failures; do
		val=$(printf '%s\n' "$sddc" | sed -n "s/^$key: //p" | head -n 1)
		say "  sddc.$key = ${val:-?}"
	done

	dd if="$BLK" of="$TMP/readback.bin" bs=4096 count=256 2>/dev/null
	if cmp -s "$TMP/test.bin" "$TMP/readback.bin"; then
		say "lz4kds readback: OK"
	else
		say "lz4kds readback: FAIL (known LZ4KDS readback issue may exist)"
	fi
else
	say "[SKIP] lz4kds algorithm not available"
fi
say ""

# ------------------------------------------------------------
# 6. Optional ZMS / writeback test
# ------------------------------------------------------------
if [ "${TEST_WRITEBACK:-0}" = "1" ]; then
	say "========== 6. Optional ZMS/writeback test =========="
	IMG=/data/local/tmp/crystal_zram_backing.img
	rm -f "$IMG"
	dd if=/dev/zero of="$IMG" bs=1M count=64 2>/dev/null
	LOOP=$(losetup -f --show "$IMG" 2>/dev/null)
	if [ -z "$LOOP" ]; then
		say "[SKIP] losetup failed"
	else
		say "backing loop: $LOOP"
		if echo "$LOOP" > "$DEV/backing_dev" 2>/dev/null; then
			show_file "$DEV/bd_stat"
			echo all > "$DEV/idle" 2>/dev/null
			echo all > "$DEV/writeback" 2>/dev/null
			sleep 3
			show_file "$DEV/zms_stat"
			show_file "$DEV/bd_stat"
			show_file "$DEV/mm_stat"
		else
			say "[FAIL] backing_dev bind failed"
		fi
		losetup -d "$LOOP" 2>/dev/null
		LOOP=""
		rm -f "$IMG"
	fi
	say ""
fi

say "========== 6. hybridswap sysfs snapshot =========="
show_file "$DEV/hybridswap_enable"
show_file "$DEV/hybridswap_vmstat"
show_file "$DEV/io_stat"
show_file "$DEV/debug_stat"
say ""

say "============================================================"
say " Test finished"
say " Full log saved to: $LOG"
say "============================================================"
