#!/bin/bash
# Builds the Wi-Fi, Bluetooth and GPS drivers from MediaTek's separate module tree.
# Run next to dm/ (this repository), common/ and out/, with $MK set.
# Extra make arguments are passed on to every module. Results: pkg/conn-modules, conn.log
set -u
URL=https://github.com/mt6789-transsion/android_vendor_mediatek_kernel_modules-6.12
SHA=311196bfcac18197a9f2a71379953d59774841bb
V=$PWD/vendor/mediatek/kernel_modules
C=$V/connectivity
DM=$PWD/dm
MI=$DM/drivers/misc/mediatek

git init -q "$V" && git -C "$V" fetch -q --depth 1 "$URL" "$SHA" && git -C "$V" checkout -q FETCH_HEAD || exit 1
# class_create() lost its module argument in 6.4
sed -i 's/class_create(THIS_MODULE, "wmtWifi")/class_create("wmtWifi")/' "$C/wlan/adaptor/wmt_cdev_wifi.c"
# The Wi-Fi driver takes the firmware's shared memory from wmt_drv when it
# loads, but wmt_drv only knows it once Android has set up the chip. Without it
# the firmware is not loaded completely and crashes. Take it when Wi-Fi starts.
python3 - "$C/wlan/core/gen4m/os/linux/hif/axi/axi.c" <<'EOF' || exit 1
import sys
p = sys.argv[1]
s = open(p).read()
a = "int32_t glBusFuncOn(void)\n{\n"
assert s.count(a) == 1
b = """#if (CFG_MTK_ANDROID_WMT == 1)
	struct mt66xx_chip_info *prChipInfo = NULL;

	glGetChipInfo((void **)&prChipInfo);
	if (prChipInfo && prChipInfo->pdev && !prChipInfo->rEmiInfo.initialized &&
	    emi_mem_init(prChipInfo, prChipInfo->pdev))
		DBGLOG(INIT, ERROR, "no shared memory for the firmware\\n");
#endif
"""
open(p, "w").write(s.replace(a, a + b))
EOF

# The access point may send a deauth for another station to a group address, and
# the driver took it for its own and disconnected
git -C "$V" apply "$DM/.github/patches/wlan-deauth-address.patch" || exit 1

# Two callbacks take an enum where their pointer types have a UINT32. The kernel's
# control flow check (kCFI) stops the phone when they are called.
python3 - "$C/common/common_main" <<'EOF' || exit 1
import sys
def edit(f, *pairs):
    p = sys.argv[1] + "/" + f
    s = open(p, newline="").read()
    for a, b in pairs:
        assert s.count(a) == 1, (f, a)
        s = s.replace(a, b)
    open(p, "w", newline="").write(s)
a = "mtk_wcn_wmt_func_ctrl_for_plat(UINT32 on, ENUM_WMTDRV_TYPE_T type)"
b = "mtk_wcn_wmt_func_ctrl_for_plat(UINT32 on, UINT32 type)"
edit("core/wmt_exp.c", (a, b))
edit("include/wmt_exp.h", (a, b))
a = "INT32 wmt_lib_trigger_assert(ENUM_WMTDRV_TYPE_T type, UINT32 reason)"
w = "INT32 wmt_lib_trigger_assert_for_plat(UINT32 type, UINT32 reason)"
edit("core/include/wmt_lib.h", ("extern " + a + ";", "extern " + a + ";\nextern " + w + ";"))
edit("core/wmt_lib.c", (a, w + "\n{\n\treturn wmt_lib_trigger_assert((ENUM_WMTDRV_TYPE_T)type, reason);\n}\n\n" + a))
edit("linux/wmt_dev.c", ("trigger_assert_cb(wmt_lib_trigger_assert)", "trigger_assert_cb(wmt_lib_trigger_assert_for_plat)"))
EOF

# gps_pwr tells the GPS service about a low battery through MediaTek's power
# throttling, which wmt_drv does not use here. Answer "battery is fine".
G=$C/gps/gps_pwr
cat > "$G/level.c" <<'EOF'
#include <linux/types.h>
#include <conn_power_throttling.h>

int conn_pwr_drv_pre_on(enum conn_pwr_drv_type type, enum conn_pwr_low_battery_level *level)
{
	*level = CONN_PWR_THR_LV_0;
	return 0;
}

int conn_pwr_drv_post_off(enum conn_pwr_drv_type type)
{
	return 0;
}

int conn_pwr_register_event_cb(enum conn_pwr_drv_type type, CONN_PWR_EVENT_CB cb)
{
	return 0;
}
EOF
cat > "$G/Kbuild" <<'EOF'
obj-m := gps_pwr.o
gps_pwr-y := gpspwr.o level.o
ccflags-y += -I$(DEVICE_MODULES_PATH)/drivers/misc/mediatek/connectivity/power_throttling
EOF

# The tree is built without our Kconfig, so name the drivers we have. Without
# these it silently leaves out modem coexistence, the screen state and the
# firmware logs, all of which the stock modules have.
FLAGS="-DCONFIG_MTK_ECCCI_DRIVER=1 -DCONFIG_DEVICE_MODULES_DRM_MEDIATEK=1
 -DCONFIG_MTK_DVFSRC=1 -DCONFIG_MTK_DVFSRC_HELPER=1 -DCONFIG_MTK_CONNSYS_DEDICATED_LOG_PATH=1
 -I$DM/include -I$MI/include -I$MI/include/mt-plat -I$MI/eccci -I$MI/eccci/inc
 -I$DM/drivers/gpu/drm/mediatek/mediatek_v2"
FLAGS=$(echo $FLAGS)

SYMS=
[ -f "$DM/Module.symvers" ] && SYMS=$DM/Module.symvers
ARGS=("$@")
rc=0
: > conn.log
conn() {
	local m=$1; shift
	echo "== $m"
	$MK CC="ccache clang" -k M="$C/$m" DEVICE_MODULES_PATH="$DM" KBUILD_EXTRA_SYMBOLS="$SYMS" \
		KCFLAGS="$FLAGS" CONFIG_MTK_CONNSYS_DEDICATED_LOG_PATH=y "${ARGS[@]}" "$@" modules > conn.tmp 2>&1 || rc=1
	sed -i "s#$PWD/##g" conn.tmp
	cat conn.tmp >> conn.log
	grep -E 'error:|No rule|\*\*\*|implicit-function|int-conversion' conn.tmp | sort | uniq -c | sort -rn | head -40
	grep -oE '"[^"]+" \[.*undefined!' conn.tmp | cut -d'"' -f2 | sort -u | tr '\n' ' '
	[ -f "$C/$m/Module.symvers" ] && SYMS="$SYMS $C/$m/Module.symvers"
	find "$C/$m" -name '*.ko' -printf '%f %s bytes\n'
}
conn common
conn wlan/adaptor CONNAC_VER=1_0 MODULE_NAME=wmt_chrdev_wifi
conn wlan/core/gen4m SEGMENT=SP MODULE_NAME=wlan_drv_gen4m_6789
conn bt/mt66xx/wmt BT_PLATFORM=connac1x
conn gps/gps_stp
conn gps/gps_pwr
mkdir -p pkg/conn-modules
find "$C" -name '*.ko' -exec cp -t pkg/conn-modules {} +
llvm-strip --strip-debug pkg/conn-modules/*.ko
exit $rc
