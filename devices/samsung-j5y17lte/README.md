# Samsung Galaxy J5 (2017), SM-J530F

Exynos 7870, 2 GB RAM, 16 GB eMMC, 720x1280 AMOLED. Samsung's bootloader
(S-Boot) starts the images directly; they are installed from TWRP.

**State: builds, never started on a phone.** Everything below comes from
Samsung's published kernel source and the running stock system, not from tests.

## Test order

The kernel is built once, with five device trees. Each adds one part to the one
before, so a boot that fails points at one change:

| Step | Boot image | Adds | Check |
| --- | --- | --- | --- |
| 1 | `1-boot` | start, screen, buttons, touch, vibration, eMMC, Wi-Fi, USB network | `ssh cheip@172.16.42.1`, `evtest` |
| 2 | `2-sdcard` | microSD | `lsblk` shows `mmcblk2` |
| 3 | `3-battery` | battery level (S2MU005 fuel gauge) | `cat /sys/class/power_supply/*/capacity` |
| 4 | `4-bluetooth` | Bluetooth (BCM4345C0) | `bluetoothctl show` |
| 5 | `5-sensors` | accelerometer, gyroscope, compass | `cat /sys/bus/iio/devices/*/name` |

1. Back up Boot, System, EFS and Data in TWRP, to the SD card or a PC.
2. Install `j5-console-recovery.zip` from TWRP. It replaces the Android
   **system** partition and **BOOT**; both come back from the backup.
3. For the next steps: TWRP, Install, Install Image, pick the
   `j5-console-<step>-boot.img`, choose **Boot**. One step per restart.
4. Then the same with the `j5-cheip-*` images.

The password in these images (`147147`) is public: change it with `passwd`.
After a crash, TWRP or the next boot may have the kernel's last messages in
`/sys/fs/pstore`.

## What was wrong before

- **Touch:** the kernel's J5 device tree had the touchscreen on the I2C
  controller at 0x13850000. Samsung's source and the live phone have it at
  0x13890000 (`i2c6`).
- **Bootloader:** Linux 7.3's device tree lacked the `model_info` values that
  S-Boot chooses a device tree by. `check-boot.py` compares them with stock.

## Not done

- **Charging control:** the S2MU005 charger driver sets no current or voltage
  limit and does not watch the battery's temperature. Left out until it does.
- **Brightness and screen off:** the screen is the bootloader's framebuffer. The
  S6E8AA5X01 panel needs this phone's own start sequence in a driver.
- **CPU and GPU speed:** they stay at the bootloader's clocks. The tablet
  port's voltages belong to another chip.
- **Sound:** no Linux driver for the COD3026X codec.
- **Cameras:** the rear IMX258 has a driver, not connected; the front S5K3M3 none.
- **NFC, touch keys, light, proximity and grip sensors:** not described.
- **Calls, SMS, mobile data:** no Linux driver for the Shannon SS315 modem.
- **Bluetooth firmware:** `BCM4345C0.hcd` is not redistributable. It is copied
  from the phone's own backup to `/lib/firmware/brcm/`.
