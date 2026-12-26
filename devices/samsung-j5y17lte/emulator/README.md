# Galaxy J5 (2017) emulator

A QEMU machine, `galaxy-j5-2017`, that starts the phone's real `boot.img`
files the way S-Boot does, and a Windows package around it to rehearse the
installation. `windows/READ ME FIRST.txt` is the user's guide.

| Path | What |
| --- | --- |
| `qemu/exynos7870_j5.c` | the board: Exynos 7870, eMMC and microSD, touch, buttons, power chip, clock with alarm, battery gauge, the display path (DECON, its IOMMU, DSIM, the S6E8AA5X01 panel), and a small S-Boot (GPT, DTBH, reboot reasons) |
| `qemu/galaxy-j5.patch` | the rest, against QEMU 10.1.0: the build entry, fast card transfers and erase, a window that fits the PC's screen |
| `shrp/` | SHRP's own programs on the J5's Linux 7.3 kernel (`shrp4emu.py`) |
| `mkdisk.py` | a new phone's eMMC, with the J5's partition names |
| `windows/` | the control window |
| `images.txt` | the workflow run with the images the package carries |

SHRP's own 3.18 kernel stops at once here: it needs Samsung's voltage tables
and many more registers. SHRP's programs are unchanged. They must not find
`/dev/dri`: the phone's kernel has none, and SHRP frees memory twice on the
way back from there to the framebuffer.

Not modelled: charging, cameras, sound, radios, modem, NFC, sensors, the GPU,
the other end of USB. The registers there only keep what is written to them.
