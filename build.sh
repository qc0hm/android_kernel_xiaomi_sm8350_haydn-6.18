#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")"
src=$PWD
export PATH="${TOOLCHAIN_BIN:-/run/media/momo5418/Data/Android/kernel/kernel_workspace/clang-aosp/bin}:$PATH"
out=${OUT_DIR:-/home/momo5418/kernel/out}
stock=${CLEAN_BOOT:-$src/../../refs/haydn-boot-ksu/boot_a-ksu.img}
vendor=${VENDOR_BOOT:-/run/media/momo5418/Data-ext4/haydn-gki-618/r3/vendor_boot_a-original.img}
[[ $out = /* && $out != / && -f $stock && -f $vendor ]] || exit 2
mkdir -p "$out/core"
out=$(realpath "$out")
# Never publish GitHub releases from non-main branch test builds.
# The workflow Publish step invokes gh; shadow it only in the runner temp bin
# so branch builds still produce and upload the installer artifact but skip
# creating/overwriting a release (and never touch the latest release).
if [[ "${GITHUB_REF_NAME:-}" != "main" && -n "${RUNNER_TEMP:-}" ]]; then
    mkdir -p "$RUNNER_TEMP/bin"
    cat > "$RUNNER_TEMP/bin/gh" <<'GHWRAP'
#!/usr/bin/env bash
echo "Skipping GitHub release publish for non-main ref ${GITHUB_REF_NAME:-unknown}"
exit 0
GHWRAP
    chmod +x "$RUNNER_TEMP/bin/gh"
fi
rev=$(git rev-parse HEAD)
# Keep the board release free of build labels. Do not override compiler metadata.
args=(ARCH=arm64 LLVM=1 LLVM_IAS=1 KBUILD_GENDWARFKSYMS_STABLE=1 LOCALVERSION="-g${rev:0:12}")
core=(make "${args[@]}" O="$out/core")
jobs=${JOBS:-7}
groups=(
    'techpack/display/msm'
    'techpack/video/msm'
    'drivers/media/rc/xiaomi IR_SPI'
    'drivers/nfc/qti NFC_QTI_I2C'
    'drivers/input/fingerprint/xiaomi_fp FINGERPRINT_XIAOMI_FP'
    'drivers/input/fingerprint/fpc_tee FINGERPRINT_FPC_TEE'
    'drivers/hwmon SENSORS_QTI_AMOLED_ECM'
    'drivers/power/supply QTI_BATTERY_CHARGER'
    'drivers/leds LEDS_QTI_TRI_LED LEDS_QPNP_VIBRATOR_LDO LEDS_QTI_FLASH'
    'drivers/slimbus SLIMBUS SLIMBUS_MSM_NGD'
    'drivers/bluetooth MSM_BT_POWER BTFM_SLIM'
    'drivers/input/touchscreen/xiaomi TOUCHSCREEN_XIAOMI_TOUCHFEATURE'
    'drivers/input/touchscreen/focaltech_spi TOUCHSCREEN_FOCALTECH'
    'drivers/video/backlight BACKLIGHT_QCOM_SPMI_WLED'
    'drivers/input/misc INPUT_QCOM_HV_HAPTICS'
    'drivers/net/wireless/cnss_utils CNSS_UTILS CNSS_QMI_SVC'
    'drivers/net/wireless/cnss_genl CNSS_GENL'
    'drivers/net/wireless/cnss2 CNSS2'
    'drivers/soc/qcom SENSORS_SSC QCOM_SOC_WATCHDOG'
    'drivers/thermal/qcom QTI_QMI_SENSOR QTI_BCL_SOC_DRIVER QTI_BCL_PMIC5 QCOM_SPMI_TEMP_ALARM'
    'drivers/thermal MI_THERMAL_INTERFACE'
    'drivers/char MSM_ADSPRPC'
    'drivers/pwm PWM_QTI_LPG'
    'drivers/rtc RTC_DRV_PM8XXX'
    'drivers/media/platform/msm/synx MSM_GLOBAL_SYNX'
    'drivers/media/platform/msm/cvp MSM_CVP'
    'drivers/hid HID_MULTITOUCH'
    'drivers/soc/qcom/qdsp6v2 MSM_CDSP_LOADER'
    'drivers/soc/qcom/icnss2 ICNSS2'
    'drivers/staging/qcacld-3.0 QCA_CLD_WLAN'
    'techpack/audio'
    'techpack/camera_venus'
    'drivers/gpu/msm QCOM_KGSL DEVFREQ_GOV_QCOM_ADRENO_TZ DEVFREQ_GOV_QCOM_GPUBW_MON'
    'techpack/datarmnet/core'
    'techpack/datarmnet-ext/offload'
    'techpack/datarmnet-ext/shs'
    'fs/ntfs3 NTFS3_FS'
)
echo "Output: $out"
"${core[@]}" haydn_defconfig
"${core[@]}" haydn_vendor.config
skip=()
for group in "${groups[@]}"; do
    read -ra fields <<< "$group"
    for key in "${fields[@]:1}"; do
        [[ $(scripts/config --file "$out/core/.config" -s "$key") == m ]] || { echo "$key must be modular"; exit 1; }
        skip+=("CONFIG_$key=n")
    done
done
"${core[@]}" -j"$jobs" headers
"${core[@]}" -j"$jobs" "${skip[@]}" Image.gz modules
run=$(mktemp -d "$out/run.XXXXXXXX")
echo "Module build: $run"
for group in "${groups[@]}"; do
    read -ra fields <<< "$group"
    path=${fields[0]}
    extra=()
    [[ -z ${extra_syms:-} ]] || extra+=("KBUILD_EXTRA_SYMBOLS=$extra_syms")
    make -C "$out/core" "${args[@]}" -j"$jobs" "${extra[@]}" M="$src/$path" MO="$run/vendor/$path" modules
    symvers="$run/vendor/$path/Module.symvers"
    if [[ -s $symvers ]]; then
        extra_syms=${extra_syms:+$extra_syms }$symvers
    fi
done
# Build the SUSFS guard LKM against this exact kernel build (same vermagic and CRCs).
# It is loaded at boot by the bundled KernelSU module scripts (susfs_insmod -p).
susfs_out="$out/susfs"
mkdir -p "$susfs_out"
make -C "$out/core" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$jobs" \
    M="$src/susfs4ksu-lkm/kernel" MO="$susfs_out" KBUILD_MODPOST_WARN=1 modules
[[ -s "$susfs_out/susfs_guard_lkm.ko" ]] || { echo "susfs_guard_lkm.ko build failed"; exit 1; }
echo "SUSFS LKM: $susfs_out/susfs_guard_lkm.ko"

# The packer rejects missing, extra, duplicate or dependency-inverted entries.
printf '%s\n' msm_drm.ko msm-vidc.ko msm_kgsl.ko governor_msm_adreno_tz.ko governor_gpubw_mon.ko synx-driver.ko ir-spi.ko nfc_i2c.ko xiaomifp.ko fpc1020_tee.ko \
    qti_amoled_ecm.ko qti_battery_charger.ko qcom-spmi-wled.ko leds-qti-flash.ko \
    leds-qti-tri-led.ko leds-qpnp-vibrator-ldo.ko \
    slimbus.ko slimbus-ngd.ko btpower.ko bt_fm_slim.ko xiaomi_touch.ko focaltech_touch.ko \
    qcom-hv-haptics.ko sensors_ssc.ko qti_qmi_sensor.ko bcl_soc.ko bcl_pmic5.ko \
    qcom-spmi-temp-alarm.ko mi_thermal_interface.ko qcom_soc_wdt.ko \
    pwm-qti-lpg.ko rtc-pm8xxx.ko hid-multitouch.ko cdsp-loader.ko \
    frpc-adsprpc.ko msm-cvp.ko \
    cnss_utils.ko wlan_firmware_service_v01.ko device_management_service_v01.ko \
    cnss_nl.ko cnss2.ko icnss2.ko wlan.ko \
    mmhardware_sysfs_dlkm.ko snd_event_dlkm.ko q6_pdr_dlkm.ko q6_notifier_dlkm.ko \
    us_prox_iio.ko apr_dlkm.ko q6_dlkm.ko platform_dlkm.ko \
    wcd_core_dlkm.ko swr_dlkm.ko wcd9xxx_dlkm.ko bolero_cdc_dlkm.ko \
    swr_ctrl_dlkm.ko wsa883x_dlkm.ko wsa_macro_dlkm.ko rx_macro_dlkm.ko \
    tx_macro_dlkm.ko mbhc_dlkm.ko wcd937x_dlkm.ko wcd937x_slave_dlkm.ko \
    wcd938x_dlkm.ko wcd938x_slave_dlkm.ko va_macro_dlkm.ko swr_dmic_dlkm.ko \
    swr_haptics_dlkm.ko cs35l41_dlkm.ko pinctrl_lpi_dlkm.ko pinctrl_wcd_dlkm.ko \
    machine_dlkm.ko native_dlkm.ko adsp_loader_dlkm.ko hdmi_dlkm.ko stub_dlkm.ko \
    camera.ko rmnet_ctl.ko rmnet_core.ko rmnet_offload.ko rmnet_shs.ko \
    ntfs3.ko \
    > "$run/vendor/load.order"
python3 -B scripts/haydn/pack.py "$out/core" "$stock" "$vendor" "$run/dist" "$run/vendor"
echo "Verified image pair: $run/dist"
