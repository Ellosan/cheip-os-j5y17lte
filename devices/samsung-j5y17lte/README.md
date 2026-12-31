# Samsung Galaxy J5 (2017), SM-J530F

Exynos 7870, 2 GB RAM, 16 GB eMMC, 720x1280 AMOLED. Samsung's bootloader
(S-Boot) starts the images directly; they are installed from TWRP.

**State: runs on an SM-J530F from a microSD card**, with step 12: screen, touch,
Wi-Fi, the interface on the GPU, and the SIM registered on Vodafone GR's 4G.
What the table below adds was written from Samsung's published kernel source and
the running stock system; what has not been tried on the phone yet is listed
under "Not tried yet".

## Test order

The kernel is built once, with thirteen device trees. Each adds one part to the one
before, so a boot that fails points at one change:

| Step | Boot image | Adds | Check |
| --- | --- | --- | --- |
| 1 | `1-boot` | start, screen, buttons, touch, vibration, eMMC, Wi-Fi, USB network | `ssh cheip@172.16.42.1`, `evtest` |
| 2 | `2-sdcard` | microSD | `lsblk` shows `mmcblk2` |
| 3 | `3-battery` | battery level (S2MU005 fuel gauge) | `cat /sys/class/power_supply/*/capacity` |
| 4 | `4-bluetooth` | Bluetooth (BCM4345C0) | `bluetoothctl show` |
| 5 | `5-sensors` | accelerometer, gyroscope, compass | `cat /sys/bus/iio/devices/*/name` |
| 6 | `6-display` | the panel's own driver: brightness, screen off | `echo 50 > /sys/class/backlight/*/brightness` |
| 7 | `7-charging` | charging with battery temperature control; the battery screen when charging while off | `grep . /sys/class/power_supply/s2mu005-charger/*` |
| 8 | `8-camera` | rear camera (IMX258), focus, torch | `cam -l` |
| 9 | `9-nfc` | NFC chip | `ls /sys/class/nfc` |
| 10 | `10-sound` | earpiece, headphones, microphones | `speaker-test -c2 -t sine -l1`, `arecord -d 5 -f S16_LE -r 48000 -c 2 t.wav`; `i2cdetect` on bus 13860000 shows the speaker's amplifier |
| 11 | `11-speaker` | loudspeaker (NXP TFA989x), start at low volume | `speaker-test -c2 -t sine -l1` |
| 12 | `12-modem` | the modem: SIM PIN, mobile data on LTE (IPv4 and IPv6), SMS and calls, first SIM only | `rc-service j5-modemd status`, `mmcli -m any` |
| 13 | `13-speed` | CPU up to 1586 MHz and GPU up to 1001 MHz (before: 902 and 343 MHz, fixed), slower when idle or warm | `cat /sys/devices/system/cpu/cpufreq/policy*/scaling_cur_freq`, `cat /sys/class/devfreq/*gpu/cur_freq` |

1. Back up Boot, System, EFS and Data in TWRP, to the SD card or a PC.
2. Install `j5-console-recovery.zip` from TWRP. It replaces the Android
   **system** partition and **BOOT**; both come back from the backup.
3. For the next steps: TWRP, Install, Install Image, pick the
   `j5-console-<step>-boot.img`, choose **Boot**. One step per restart.
4. Then the same with the `j5-cheip-*` images.

The password in these images (`147147`) is public: change it with `passwd`.
Remote login (SSH) takes a password only over the USB cable.
After a crash, TWRP or the next boot may have the kernel's last messages in
`/sys/fs/pstore`.

## This port's own drivers

In `kernel/drivers/`, written from Samsung's published source; the kernel
changes they need are the `000*.patch` files. `j5y17lte-drivers.yml` compiles
only these, in a few minutes.

- **Screen:** the S6E8AA5X01 panel with this phone's start sequence.
- **Sound:** the COD3026X codec and the phone's sound card.
- **Charging:** the stock current and voltage limits. It reads the battery's
  thermistor and stops outside the safe range, or when it cannot read it. Watch
  the first charge: battery not hot, `status` and `temp` plausible.

- **Light and proximity:** the TMD3725, read on demand. During a call through
  the earpiece it turns the screen off at the ear.

## Calls, not tried on a phone yet

Calls go out over 2G and 3G: `j5-modemd` places them, `/run/j5-calls` is its
door for Cheip OS, and "Voice Call Switch" of the sound card connects the modem
to the earpiece, loudspeaker or headset. The messages and gains are those of
this phone's own Android. `tests/test-modemd.py` checks the service without a
phone, but nobody has heard a call yet. 112 and 911 always go out as emergency
calls, on any network and without a SIM or its PIN; without a network of its
own also 100, 108, 166 and 199.

**Do not rely on this phone for emergencies** until normal calls have worked on
it, both ways, with sound. Do not test by calling 112.

## What was wrong before

- **Touch:** the kernel's J5 device tree had the touchscreen on the I2C
  controller at 0x13850000. Samsung's source and the live phone have it at
  0x13890000 (`i2c6`).
- **Bootloader:** Linux 7.3's device tree lacked the `model_info` values that
  S-Boot chooses a device tree by. `check-boot.py` compares them with stock.

## Not tried yet

Step 13, calls, SMS, mobile data, camera, NFC, sound and Bluetooth on the phone.
Battery life and heat over a day.

## Not done

- **Loudspeaker protection:** NXP's program limits the speaker by its temperature and
  travel. Without it the volume stops 6 dB below full scale. The amplifier's
  exact model and address are not confirmed.
- **Front camera:** no Linux driver for the S5K3M3.
- **NFC in Cheip OS:** there is no NFC app; only command line tools use it.
  Whether this chip answers the kernel's S3FWRN5 driver is not known.
- **Touch keys and grip sensor:** not described.
- **MMS, RCS, VoLTE, second SIM:** not done.
- **Bluetooth firmware:** `BCM4345C0.hcd` is not redistributable. It is copied
  from the phone's own backup to `/lib/firmware/brcm/`.
