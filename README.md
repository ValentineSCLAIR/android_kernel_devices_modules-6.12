# InverseCrown 6.12 for TECNO POVA 5

Linux 6.12 kernel modules and device tree for the TECNO POVA 5 (LH7n, Helio G99), made for OEM ports. Needs the stock Android 12 vendor with the 64-bit v3avpud.

Still a work in progress, so keep a backup.

**Works:** display, touch, GPU, Wi-Fi, Bluetooth, GPS, calls, sound, cameras, video, fingerprint, sensors, SD card, USB, deep sleep, OrangeFox

**Not yet:** fast charging, Widevine L1, SELinux enforcing, 32-bit ROMs. Mobile data can still crash on LTE. NFC and OTG are untested.

## Building

You need the GKI 6.12 common kernel. The steps are in `.github/workflows`, start with `lh7n-build.yml`. Don't ship the `lh7n-*` test modules from `bringup` in a ROM.

## Credits

[mt6789-transsion](https://github.com/mt6789-transsion), [vlxlxlv](https://github.com/vlxlxlv/kernel-skills), OnePlus, MediaTek, Motorola, Transsion, Xiaomi and Al Viro.

GPL-2.0
