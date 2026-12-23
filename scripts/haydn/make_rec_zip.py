#!/usr/bin/env python3
"""Build a recovery-flashable one-click installer zip for Haydn 6.18.

Usage: python make_rec_zip.py <boot.img> <vendor_boot.img> <out.zip> [version]
"""
import hashlib
import io
import os
from pathlib import Path
import stat
import sys
import zipfile

UPDATE_BINARY_TEMPLATE = r'''#!/sbin/sh
# Haydn 6.18 recovery one-click installer
# Flashes boot.img + vendor_boot.img to the active slot.
OUTFD=$2
ZIPFILE=$3
TMP=/tmp/haydn_install
BOOT_SHA="__BOOT_SHA__"
VENDOR_SHA="__VENDOR_SHA__"

ui_print() {
  until [ ! "$1" ]; do
    echo "ui_print $1
      ui_print" >> /proc/self/fd/$OUTFD;
    shift;
  done;
}

abort() {
  ui_print "  [!] $1";
  ui_print "  [!] 安装已中止";
  exit 1;
}

set_progress() { echo "progress $1 $2" >> /proc/self/fd/$OUTFD; }

ui_print "========================================"
ui_print " Haydn (Redmi K40 Pro / K40 Pro+ / Mi 11i)"
ui_print " Linux 6.18.65 82mod + KernelSU"
ui_print " Recovery 一键安装包"
ui_print "========================================"
set_progress 0.05 0

# --- detect active slot ---
slot=$(getprop ro.boot.slot_suffix 2>/dev/null)
[ -n "$slot" ] || slot=$(grep -o 'androidboot.slot_suffix=[^ ]*' /proc/cmdline 2>/dev/null | cut -d= -f2)
if [ -z "$slot" ]; then
  slot=$(getprop ro.boot.slot 2>/dev/null)
  [ -n "$slot" ] && slot="_$slot"
fi
case "$slot" in
  _a|_b) ;;
  *) abort "无法确定当前槽位 (slot='$slot')" ;;
esac
ui_print "- 当前槽位: $slot"

# --- locate block device directory ---
BLOCKDIR=""
for d in /dev/block/bootdevice/by-name /dev/block/by-name /dev/block/platform/*/by-name /dev/block/platform/*/*/by-name; do
  if [ -e "$d/boot$slot" ] && [ -e "$d/vendor_boot$slot" ]; then
    BLOCKDIR="$d"
    break
  fi
done
[ -n "$BLOCKDIR" ] || abort "找不到 boot$slot / vendor_boot$slot 分区节点"
BOOT_DEV="$BLOCKDIR/boot$slot"
VENDOR_DEV="$BLOCKDIR/vendor_boot$slot"
ui_print "- 分区路径: $BOOT_DEV / $VENDOR_DEV"

# --- extract images from zip ---
rm -rf "$TMP"
mkdir -p "$TMP" || abort "无法创建临时目录 $TMP"
unzip -o "$ZIPFILE" boot.img -d "$TMP" >/dev/null 2>&1 || abort "解压 boot.img 失败 (unzip)"
unzip -o "$ZIPFILE" vendor_boot.img -d "$TMP" >/dev/null 2>&1 || abort "解压 vendor_boot.img 失败 (unzip)"
[ -f "$TMP/boot.img" ] && [ -f "$TMP/vendor_boot.img" ] || abort "镜像文件缺失"

# --- verify package image hashes ---
ui_print "- 校验安装包内镜像..."
sum=$(sha256sum "$TMP/boot.img" | awk '{print $1}')
[ "$sum" = "$BOOT_SHA" ] || abort "boot.img SHA256 不匹配"
sum=$(sha256sum "$TMP/vendor_boot.img" | awk '{print $1}')
[ "$sum" = "$VENDOR_SHA" ] || abort "vendor_boot.img SHA256 不匹配"
ui_print "  boot.img        OK"
ui_print "  vendor_boot.img OK"
set_progress 0.2 0

# --- backup current partitions to /sdcard ---
BK="/sdcard/HaydnBackup_$(date +%Y%m%d_%H%M%S)"
if mkdir -p "$BK" 2>/dev/null; then
  ui_print "- 备份当前分区到 $BK"
  if dd if="$BOOT_DEV" of="$BK/boot$slot.img" bs=4096 2>/dev/null && \
     dd if="$VENDOR_DEV" of="$BK/vendor_boot$slot.img" bs=4096 2>/dev/null; then
    sync
    ui_print "  备份完成"
  else
    ui_print "  [!] 备份失败，继续刷入"
    rm -rf "$BK"
    BK="(无)"
  fi
else
  ui_print "- [!] /sdcard 不可写，跳过备份"
  BK="(无)"
fi
set_progress 0.45 0

# --- flash boot ---
ui_print "- 刷入 boot.img -> boot$slot"
dd if="$TMP/boot.img" of="$BOOT_DEV" bs=4096 2>/dev/null || abort "写入 boot$slot 失败"
sync
set_progress 0.7 0

# --- flash vendor_boot ---
ui_print "- 刷入 vendor_boot.img -> vendor_boot$slot"
dd if="$TMP/vendor_boot.img" of="$VENDOR_DEV" bs=4096 2>/dev/null || abort "写入 vendor_boot$slot 失败"
sync
set_progress 0.9 0

# --- readback verification ---
ui_print "- 回读校验分区..."
verify_part() {
  dev=$1; expected=$2; magic=$3; label=$4
  sum=$(sha256sum "$dev" 2>/dev/null | awk '{print $1}')
  if [ -n "$sum" ]; then
    if [ "$sum" = "$expected" ]; then
      ui_print "  $label OK"
      return 0
    fi
    ui_print "  [!] $label 回读校验不匹配: $sum"
    return 1
  fi
  got=$(dd if="$dev" bs=1 count=${#magic} 2>/dev/null)
  if [ "$got" = "$magic" ]; then
    ui_print "  $label 头部校验 OK"
    return 0
  fi
  ui_print "  [!] $label 回读校验失败"
  return 1
}
if ! verify_part "$BOOT_DEV" "$BOOT_SHA" "ANDROID!" "boot$slot"; then
  ui_print "  [!] 请勿重启，重新刷入或 fastboot 恢复备份"
  exit 1
fi
if ! verify_part "$VENDOR_DEV" "$VENDOR_SHA" "VNDRBOOT" "vendor_boot$slot"; then
  ui_print "  [!] 请勿重启，重新刷入或 fastboot 恢复备份"
  exit 1
fi

# --- SUSFS KernelSU module bundled in this installer ---
SUSFS_MOD="susfs_guard_lkm-module-haydn-arm64.zip"
SUSFS_STAGED="$TMP/$SUSFS_MOD"
if unzip -o "$ZIPFILE" "$SUSFS_MOD" -d "$TMP" >/dev/null 2>&1 && [ -f "$SUSFS_STAGED" ]; then
  SUSFS_INSTALLED=0
  if [ -d /data/adb/modules ] && [ -w /data/adb/modules ]; then
    MODDIR=/data/adb/modules/susfs_guard_lkm
    rm -rf "$MODDIR"
    if mkdir -p "$MODDIR" && unzip -o "$SUSFS_STAGED" -d "$MODDIR" >/dev/null 2>&1; then
      chmod 0755 "$MODDIR/post-fs-data.sh" "$MODDIR/early-dispatch.sh" "$MODDIR/load.sh" "$MODDIR/uninstall.sh" "$MODDIR/bin/susfs_insmod" 2>/dev/null
      chmod 0644 "$MODDIR/module.prop" "$MODDIR/kmi.sh" "$MODDIR/kmis" "$MODDIR"/lib/*.ko 2>/dev/null
      touch "$MODDIR/skip_mount"
      if mkdir -p /data/adb/post-fs-data.d 2>/dev/null && cp "$MODDIR/early-dispatch.sh" /data/adb/post-fs-data.d/00-susfs-guard-lkm.sh 2>/dev/null; then
        chmod 0755 /data/adb/post-fs-data.d/00-susfs-guard-lkm.sh
      fi
      SUSFS_INSTALLED=1
    fi
  fi
  if [ "$SUSFS_INSTALLED" = 1 ]; then
    ui_print "- SUSFS 模块已安装到 /data/adb/modules/susfs_guard_lkm"
    ui_print "  重启后由 KernelSU 自动加载"
  else
    if cp "$SUSFS_STAGED" "/sdcard/$SUSFS_MOD" 2>/dev/null; then
      ui_print "- SUSFS 模块已复制到 /sdcard/$SUSFS_MOD"
      ui_print "  重启后在 SukiSU 管理器中刷入该模块并再次重启"
    else
      ui_print "- [!] 无法写入 /data 或 /sdcard，请手动提取安装包内 $SUSFS_MOD"
    fi
  fi
else
  ui_print "- [!] 安装包内未找到 $SUSFS_MOD"
fi

rm -rf "$TMP"
set_progress 1.0 0
ui_print "========================================"
ui_print " 安装完成！请重启系统。"
ui_print " 备份目录: $BK"
ui_print " 注意: 首次开机可能较慢，请耐心等待。"
ui_print "========================================"
exit 0
'''


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def add_entry(zf, name, data, mode=0o644):
    zi = zipfile.ZipInfo(name, date_time=(2026, 12, 18, 0, 0, 0))
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = (stat.S_IFREG | mode) << 16
    zf.writestr(zi, data)


def build_susfs_module(ko_path):
    """Build the KernelSU module zip carrying the haydn SUSFS guard LKM."""
    scripts = Path(__file__).resolve().parent / 'susfs_module'
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for name in ('module.prop', 'post-fs-data.sh', 'early-dispatch.sh',
                     'kmi.sh', 'customize.sh', 'load.sh', 'uninstall.sh', 'kmis'):
            mode = 0o755 if name.endswith('.sh') else 0o644
            zi = zipfile.ZipInfo(name, date_time=(2026, 12, 18, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = (stat.S_IFREG | mode) << 16
            zf.writestr(zi, (scripts / name).read_bytes())
        zi = zipfile.ZipInfo('bin/susfs_insmod', date_time=(2026, 12, 18, 0, 0, 0))
        zi.compress_type = zipfile.ZIP_DEFLATED
        zi.external_attr = (stat.S_IFREG | 0o755) << 16
        zf.writestr(zi, (scripts / 'bin' / 'susfs_insmod').read_bytes())
        zi = zipfile.ZipInfo('lib/susfs_guard_lkm-android17-6.18.ko',
                             date_time=(2026, 12, 18, 0, 0, 0))
        zi.compress_type = zipfile.ZIP_DEFLATED
        zi.external_attr = (stat.S_IFREG | 0o644) << 16
        zf.writestr(zi, ko_path.read_bytes())
    return buf.getvalue()


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 1
    boot, vendor, out = sys.argv[1], sys.argv[2], sys.argv[3]
    version = sys.argv[4] if len(sys.argv) > 4 else '6.18.65-82mod'
    boot_sha = sha256(boot)
    vendor_sha = sha256(vendor)
    print('boot.img', os.path.getsize(boot), boot_sha)
    print('vendor_boot.img', os.path.getsize(vendor), vendor_sha)
    ko_candidates = [
        Path(boot).resolve().parent.parent / 'susfs' / 'susfs_guard_lkm.ko',
        Path(__file__).resolve().parents[2] / 'out' / 'susfs' / 'susfs_guard_lkm.ko',
    ]
    susfs_ko = next((p for p in ko_candidates if p.is_file()), None)
    susfs_mod = build_susfs_module(susfs_ko) if susfs_ko else None
    if susfs_mod:
        print('susfs_guard_lkm.ko', os.path.getsize(susfs_ko), sha256(susfs_ko))
        print('susfs KSU module', len(susfs_mod), hashlib.sha256(susfs_mod).hexdigest())
    else:
        print('WARNING: susfs_guard_lkm.ko not found; installer will not bundle SUSFS module')

    script = (UPDATE_BINARY_TEMPLATE
              .replace('__BOOT_SHA__', boot_sha)
              .replace('__VENDOR_SHA__', vendor_sha))
    updater = '# Haydn %s recovery installer (update-binary is a shell script)\n' % version

    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        add_entry(zf, 'META-INF/com/google/android/update-binary', script.encode('utf-8'), 0o755)
        add_entry(zf, 'META-INF/com/google/android/updater-script', updater.encode('utf-8'), 0o644)
        for name, path in (('boot.img', boot), ('vendor_boot.img', vendor)):
            zi = zipfile.ZipInfo(name, date_time=(2026, 12, 18, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = (stat.S_IFREG | 0o644) << 16
            with open(path, 'rb') as f, zf.open(zi, 'w') as w:
                for chunk in iter(lambda: f.read(1 << 20), b''):
                    w.write(chunk)
        if susfs_mod:
            zi = zipfile.ZipInfo('susfs_guard_lkm-module-haydn-arm64.zip',
                                 date_time=(2026, 12, 18, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = (stat.S_IFREG | 0o644) << 16
            zf.writestr(zi, susfs_mod)

    print('wrote', out, os.path.getsize(out), sha256(out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
