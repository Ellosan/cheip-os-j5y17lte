/*
 * Samsung Galaxy J5 (2017), SM-J530F: Exynos 7870.
 *
 * Runs the phone's own BOOT and RECOVERY images unchanged. The board does what
 * S-Boot does (reads the partition table and the Android boot image from the
 * eMMC, picks the device tree by the board's values) and models the parts the
 * kernels need. The rest of the I/O space keeps what is written to it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "system/rtc.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/boards.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/arm/boot.h"
#include "hw/arm/exynos4210.h"
#include "hw/i2c/i2c.h"
#include "hw/sd/sd.h"
#include "hw/loader.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/device_tree.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "ui/console.h"
#include "ui/input.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"
#include "qom/object.h"
#include <libfdt.h>

#define J5_CPUS        8
#define J5_SPIS        480
#define IO_BASE        0x10000000
#define IO_SIZE        0x05000000
#define PMU_BASE       0x10480000
#define GIC_BASE       0x104e0000
#define ALIVE_BASE     0x139f0000
#define FB_BASE        0x67000000
#define FB_W           720
#define FB_H           1280

/* PMU registers and the values of the reboot reason (Samsung's) */
#define PMU_SWRESET    0x400
#define PMU_INFORM3    0x80c
#define PMU_PS_HOLD    0x330c
#define REBOOT_DOWNLOAD 0x12345671
#define REBOOT_RECOVERY 0x12345674

#define KERNEL_ADDR    0x40080000
#define RAMDISK_ADDR   0x42000000
#define RAMDISK_MAX    (0x46e00000 - RAMDISK_ADDR)
#define DTB_ADDR       0x4a000000
#define DTB_MAX        0x00200000

/* ---- DesignWare storage controller, Samsung's 64 bit version ---- */

#define TYPE_J5_DWMMC "j5-dwmmc"
OBJECT_DECLARE_SIMPLE_TYPE(DwMmcState, J5_DWMMC)

enum {
    R_CTRL = 0x00, R_BLKSIZ = 0x1c, R_BYTCNT = 0x20, R_INTMASK = 0x24,
    R_CMDARG = 0x28, R_CMD = 0x2c, R_RESP0 = 0x30, R_MINTSTS = 0x40,
    R_RINTSTS = 0x44, R_STATUS = 0x48, R_FIFOTH = 0x4c, R_CDETECT = 0x50,
    R_TCBCNT = 0x5c, R_TBBCNT = 0x60, R_VERID = 0x6c, R_HCON = 0x70,
    R_BMOD = 0x80, R_PLDMND = 0x84, R_DBADDRL = 0x88, R_DBADDRU = 0x8c,
    R_IDSTS = 0x90, R_IDINTEN = 0x94, R_FIFO = 0x200,
};
#define INT_RTO   BIT(8)
#define INT_RXDR  BIT(5)
#define INT_TXDR  BIT(4)
#define INT_DTO   BIT(3)
#define INT_CD    BIT(2)
#define INT_ACD   BIT(14)
#define FIFO_WORDS 64

struct DwMmcState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    SDBus bus;
    uint32_t r[0x2000 / 4];
    uint8_t *buf;          /* data of a transfer through the FIFO */
    uint32_t len, pos;
    bool writing;
    bool dma_waits;        /* a command waits for its descriptors */
};

static void dw_update(DwMmcState *s)
{
    uint32_t left;

    if (s->buf && !s->writing) {
        left = s->len - s->pos;
        if (left) {
            s->r[R_RINTSTS / 4] |= INT_RXDR;
        }
    }
    qemu_set_irq(s->irq, (s->r[R_CTRL / 4] & BIT(4)) &&
                 ((s->r[R_RINTSTS / 4] & s->r[R_INTMASK / 4]) ||
                  (s->r[R_IDSTS / 4] & s->r[R_IDINTEN / 4] & 0x337)));
}

static void dw_drop(DwMmcState *s)
{
    g_free(s->buf);
    s->buf = NULL;
    s->len = s->pos = 0;
    s->dma_waits = false;
}

static void dw_data_end(DwMmcState *s)
{
    if (s->r[R_CMD / 4] & BIT(12)) {      /* stop by itself */
        SDRequest req = { .cmd = 12 };
        uint8_t resp[16];
        sdbus_do_command(&s->bus, &req, resp, sizeof(resp));
        s->r[(R_RESP0 + 4) / 4] = ldl_be_p(resp);
        s->r[R_RINTSTS / 4] |= INT_ACD;
    }
    s->r[R_TCBCNT / 4] = s->r[R_TBBCNT / 4] = s->r[R_BYTCNT / 4];
    s->r[R_RINTSTS / 4] |= INT_DTO;
}

static void dw_dma(DwMmcState *s)
{
    hwaddr d = s->r[R_DBADDRL / 4] | (uint64_t)s->r[R_DBADDRU / 4] << 32;
    uint32_t left = s->r[R_BYTCNT / 4];
    bool wr = s->r[R_CMD / 4] & BIT(10);
    g_autofree uint8_t *b = g_malloc(8 * KiB);
    AddressSpace *as = &address_space_memory;

    s->dma_waits = false;
    while (left) {
        uint32_t w[8], n;
        hwaddr a;

        address_space_read(as, d, MEMTXATTRS_UNSPECIFIED, w, sizeof(w));
        for (n = 0; n < 8; n++) {
            w[n] = le32_to_cpu(w[n]);
        }
        if (!(w[0] & BIT(31))) {          /* not handed over yet */
            s->r[R_IDSTS / 4] |= BIT(4) | BIT(9);
            break;
        }
        n = MIN(w[2] & 0x1fff, left);
        a = w[4] | (uint64_t)w[5] << 32;
        if (wr) {
            address_space_read(as, a, MEMTXATTRS_UNSPECIFIED, b, n);
            sdbus_write_data(&s->bus, b, n);
        } else {
            sdbus_read_data(&s->bus, b, n);
            address_space_write(as, a, MEMTXATTRS_UNSPECIFIED, b, n);
        }
        left -= n;
        address_space_stl_le(as, d, w[0] & ~BIT(31), MEMTXATTRS_UNSPECIFIED,
                             NULL);
        if (w[0] & BIT(2)) {
            break;
        }
        d = w[6] | (uint64_t)w[7] << 32;
    }
    s->r[R_IDSTS / 4] |= (wr ? BIT(0) : BIT(1)) | BIT(8);
    dw_data_end(s);
}

static void dw_command(DwMmcState *s, uint32_t cmd)
{
    SDRequest req = { .cmd = cmd & 0x3f, .arg = s->r[R_CMDARG / 4] };
    uint8_t resp[16] = { };
    size_t n;

    s->r[R_CMD / 4] = cmd & ~BIT(31);
    if (cmd & BIT(21)) {                  /* only the clock registers */
        return;
    }
    n = sdbus_get_inserted(&s->bus) ?
        sdbus_do_command(&s->bus, &req, resp, sizeof(resp)) : 0;
    s->r[R_RINTSTS / 4] |= INT_CD;
    if ((cmd & BIT(6)) && !n) {
        s->r[R_RINTSTS / 4] |= INT_RTO;
        return;
    }
    if (n == 16) {
        for (int i = 0; i < 4; i++) {
            s->r[R_RESP0 / 4 + i] = ldl_be_p(resp + 12 - 4 * i);
        }
    } else if (n) {
        s->r[R_RESP0 / 4] = ldl_be_p(resp);
    }
    if (!(cmd & BIT(9))) {
        return;
    }
    if (s->r[R_CTRL / 4] & BIT(25)) {
        dw_dma(s);
        return;
    }
    dw_drop(s);
    s->len = s->r[R_BYTCNT / 4];
    s->writing = cmd & BIT(10);
    if (!s->len) {
        dw_data_end(s);
        return;
    }
    s->buf = g_malloc0(s->len + 8);
    if (s->writing) {
        s->r[R_RINTSTS / 4] |= INT_TXDR;
    } else {
        sdbus_read_data(&s->bus, s->buf, s->len);
        if (s->len <= FIFO_WORDS * 8) {
            dw_data_end(s);
        }
    }
}

static uint64_t dw_read(void *opaque, hwaddr a, unsigned size)
{
    DwMmcState *s = opaque;
    uint64_t v = 0;
    uint32_t n;

    if (a >= R_FIFO && a < 0x1000) {
        if (s->buf && !s->writing && s->pos < s->len) {
            memcpy(&v, s->buf + s->pos, MIN(size, s->len + 8 - s->pos));
            n = s->len - s->pos;
            s->pos += size;
            if (s->pos >= s->len) {
                s->pos = s->len;
            }
            if (n > FIFO_WORDS * 8 && s->len - s->pos <= FIFO_WORDS * 8) {
                dw_data_end(s);
                dw_update(s);
            }
        }
        return v;
    }
    switch (a) {
    case R_MINTSTS:
        return s->r[R_RINTSTS / 4] & s->r[R_INTMASK / 4];
    case R_STATUS:
        n = s->buf && !s->writing ?
            MIN(DIV_ROUND_UP(s->len - s->pos, 8), FIFO_WORDS) : 0;
        return n << 17 | (n ? 0 : BIT(2)) | (n == FIFO_WORDS ? BIT(3) : 0) |
               (sdbus_get_inserted(&s->bus) ? BIT(8) : 0);
    case R_CDETECT:
        return sdbus_get_inserted(&s->bus) ? 0 : 1;
    case R_VERID:
        return 0x5342270a;
    case R_HCON:
        return BIT(27) | 2 << 7 | 1;      /* own DMA with 64 bit addresses */
    }
    return s->r[a / 4];
}

static void dw_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    DwMmcState *s = opaque;

    if (a >= R_FIFO && a < 0x1000) {
        if (s->buf && s->writing && s->pos < s->len) {
            memcpy(s->buf + s->pos, &v, MIN(size, s->len + 8 - s->pos));
            s->pos += size;
            if (s->pos >= s->len) {
                sdbus_write_data(&s->bus, s->buf, s->len);
                dw_drop(s);
                dw_data_end(s);
            } else if (!(s->pos % 128)) {
                s->r[R_RINTSTS / 4] |= INT_TXDR;
            }
            dw_update(s);
        }
        return;
    }
    switch (a) {
    case R_CTRL:
        if (v & 7) {
            dw_drop(s);
        }
        s->r[a / 4] = v & ~7;
        break;
    case R_BMOD:
        s->r[a / 4] = v & ~1;
        break;
    case R_RINTSTS:
        s->r[a / 4] &= ~v;
        break;
    case R_IDSTS:
        s->r[a / 4] &= ~v;
        break;
    case R_CMD:
        if (v & BIT(31)) {
            dw_command(s, v);
        } else {
            s->r[a / 4] = v;
        }
        break;
    case R_VERID: case R_HCON: case R_MINTSTS: case R_STATUS: case R_CDETECT:
    case R_PLDMND:
        break;
    default:
        s->r[a / 4] = v;
    }
    dw_update(s);
}

static const MemoryRegionOps dw_ops = {
    .read = dw_read,
    .write = dw_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void dw_reset(DeviceState *dev)
{
    DwMmcState *s = J5_DWMMC(dev);

    dw_drop(s);
    memset(s->r, 0, sizeof(s->r));
    s->r[R_FIFOTH / 4] = (FIFO_WORDS - 1) << 16;
    qemu_irq_lower(s->irq);
}

static void dw_init(Object *obj)
{
    DwMmcState *s = J5_DWMMC(obj);

    memory_region_init_io(&s->mmio, obj, &dw_ops, s, TYPE_J5_DWMMC, 0x2000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qbus_init(&s->bus, sizeof(s->bus), TYPE_SD_BUS, DEVICE(obj), "sd-bus");
}

static void dw_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), dw_reset);
}

/* ---- HSI2C, the bus of the power chip ---- */

#define TYPE_J5_HSI2C "j5-hsi2c"
OBJECT_DECLARE_SIMPLE_TYPE(Hsi2cState, J5_HSI2C)

struct Hsi2cState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    I2CBus *bus;
    uint32_t r[0x100 / 4];
    uint32_t left;              /* bytes still to go */
    bool reading, active;
    uint8_t fifo[64];
    int have, first;
};

static void hs_fill(Hsi2cState *s)
{
    while (s->reading && s->left && s->have < sizeof(s->fifo)) {
        s->fifo[(s->first + s->have++) % sizeof(s->fifo)] = i2c_recv(s->bus);
        if (!--s->left) {
            s->r[0x24 / 4] |= BIT(7);
            if (s->r[0x44 / 4] & BIT(17)) {
                i2c_end_transfer(s->bus);
            }
            s->active = false;
        }
    }
}

static uint32_t hs_status(Hsi2cState *s)
{
    uint32_t v = s->r[0x24 / 4];

    if (s->have) {
        v |= BIT(1) | BIT(6);
    }
    if (s->active && !s->reading && s->left) {
        v |= BIT(0);
    }
    return v;
}

static void hs_update(Hsi2cState *s)
{
    qemu_set_irq(s->irq, !!(hs_status(s) & s->r[0x20 / 4]));
}

static uint64_t hs_read(void *opaque, hwaddr a, unsigned size)
{
    Hsi2cState *s = opaque;
    uint32_t v;

    if (a >= 0x100) {
        return 0;
    }
    switch (a) {
    case 0x24:
        return hs_status(s);
    case 0x30:
        return s->have << 16 | (s->have ? 0 : BIT(24)) | BIT(8);
    case 0x38:
        if (!s->have) {
            return 0;
        }
        v = s->fifo[s->first];
        s->first = (s->first + 1) % sizeof(s->fifo);
        s->have--;
        hs_fill(s);
        hs_update(s);
        return v;
    case 0x50:
        return 0;
    }
    return s->r[a / 4];
}

static void hs_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Hsi2cState *s = opaque;

    if (a >= 0x100) {
        return;
    }
    switch (a) {
    case 0x24:
        s->r[a / 4] &= ~v;
        break;
    case 0x34:
        if (s->active && !s->reading && s->left) {
            i2c_send(s->bus, v);
            if (!--s->left) {
                s->r[0x24 / 4] |= BIT(7);
                if (s->r[0x44 / 4] & BIT(17)) {
                    i2c_end_transfer(s->bus);
                }
                s->active = false;
            }
        }
        break;
    case 0x44:
        s->r[a / 4] = v & ~BIT(31);
        if (v & BIT(31)) {
            s->reading = v & BIT(16);
            s->left = v & 0xffff;
            s->have = s->first = 0;
            if (i2c_start_transfer(s->bus, (s->r[0x70 / 4] >> 10) & 0x7f,
                                   s->reading)) {
                s->r[0x24 / 4] |= BIT(10);
                s->active = false;
            } else {
                s->active = true;
                hs_fill(s);
            }
        }
        break;
    case 0x00:
        if (v & BIT(31)) {
            i2c_end_transfer(s->bus);
            s->active = false;
            s->have = s->left = 0;
            s->r[0x24 / 4] = 0;
        }
        s->r[0] = v;
        break;
    default:
        s->r[a / 4] = v;
    }
    hs_update(s);
}

static const MemoryRegionOps hs_ops = {
    .read = hs_read,
    .write = hs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void hs_reset(DeviceState *dev)
{
    Hsi2cState *s = J5_HSI2C(dev);

    memset(s->r, 0, sizeof(s->r));
    s->left = s->have = s->first = 0;
    s->active = false;
}

static void hs_init(Object *obj)
{
    Hsi2cState *s = J5_HSI2C(obj);

    memory_region_init_io(&s->mmio, obj, &hs_ops, s, TYPE_J5_HSI2C, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static void hs_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), hs_reset);
}

/* ---- A chip with 256 byte registers: the S2MPU05 power chip and its clock ---- */

#define TYPE_J5_REGCHIP "j5-regchip"
OBJECT_DECLARE_SIMPLE_TYPE(RegChip, J5_REGCHIP)

struct RegChip {
    I2CSlave parent_obj;
    uint8_t r[256], at;
    bool addressed;
    bool rtc;
};

static int rc_event(I2CSlave *i2c, enum i2c_event e)
{
    RegChip *s = J5_REGCHIP(i2c);

    if (e == I2C_START_SEND) {
        s->addressed = false;
    }
    if (e == I2C_START_RECV && s->rtc) {
        struct tm t;
        qemu_get_timedate(&t, 0);
        /* S2MPS15 RTC: control, update, then seconds to year from 0x02 */
        s->r[0x02] = t.tm_sec;
        s->r[0x03] = t.tm_min;
        s->r[0x04] = t.tm_hour;
        s->r[0x05] = 1 << t.tm_wday;
        s->r[0x06] = t.tm_mday;
        s->r[0x07] = t.tm_mon + 1;
        s->r[0x08] = t.tm_year - 100;
    }
    return 0;
}

static int rc_send(I2CSlave *i2c, uint8_t v)
{
    RegChip *s = J5_REGCHIP(i2c);

    if (!s->addressed) {
        s->at = v;
        s->addressed = true;
    } else {
        /* the RTC's update bits clear themselves */
        s->r[s->at] = s->rtc && s->at == 1 ? 0 : v;
        s->at++;
    }
    return 0;
}

static uint8_t rc_recv(I2CSlave *i2c)
{
    RegChip *s = J5_REGCHIP(i2c);
    return s->r[s->at++];
}

static const Property rc_properties[] = {
    DEFINE_PROP_BOOL("rtc", RegChip, rtc, false),
};

static void rc_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = rc_event;
    k->send = rc_send;
    k->recv = rc_recv;
    device_class_set_props(DEVICE_CLASS(klass), rc_properties);
}

/* ---- Touchscreen, Imagis IST3038H ---- */

#define TYPE_J5_TOUCH "j5-touch"
OBJECT_DECLARE_SIMPLE_TYPE(TouchState, J5_TOUCH)

struct TouchState {
    I2CSlave parent_obj;
    uint32_t cmd, out;
    int in_n, out_n;
    int x, y;
    bool down, was_down, moved;
    qemu_irq irq;               /* the line, high when idle */
};

static int touch_event(I2CSlave *i2c, enum i2c_event e)
{
    TouchState *s = J5_TOUCH(i2c);

    if (e == I2C_START_SEND) {
        s->in_n = 0;
        s->cmd = 0;
    } else if (e == I2C_START_RECV) {
        s->out_n = 0;
        switch (s->cmd & 0xffff) {
        case 0x1000:                      /* who am I */
            s->out = 0x38d;
            break;
        case 0x0104:                      /* what happened */
            s->out = 1 << 12 | s->down;
            qemu_irq_raise(s->irq);
            break;
        case 0x0108:
            s->out = 4 << 24 | s->x << 12 | s->y;
            break;
        default:
            s->out = 0;
        }
    }
    return 0;
}

static int touch_send(I2CSlave *i2c, uint8_t v)
{
    TouchState *s = J5_TOUCH(i2c);

    if (s->in_n++ < 4) {
        s->cmd = s->cmd << 8 | v;
    }
    return 0;
}

static uint8_t touch_recv(I2CSlave *i2c)
{
    TouchState *s = J5_TOUCH(i2c);
    return s->out_n < 4 ? s->out >> (24 - 8 * s->out_n++) : 0;
}

static void touch_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    TouchState *s = J5_TOUCH(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        InputMoveEvent *m = evt->u.abs.data;
        if (m->axis == INPUT_AXIS_X) {
            s->x = qemu_input_scale_axis(m->value, INPUT_EVENT_ABS_MIN,
                                         INPUT_EVENT_ABS_MAX, 0, FB_W - 1);
        } else {
            s->y = qemu_input_scale_axis(m->value, INPUT_EVENT_ABS_MIN,
                                         INPUT_EVENT_ABS_MAX, 0, FB_H - 1);
        }
        s->moved = true;
    } else if (evt->type == INPUT_EVENT_KIND_BTN) {
        InputBtnEvent *b = evt->u.btn.data;
        if (b->button == INPUT_BUTTON_LEFT) {
            s->down = b->down;
        }
    }
}

static void touch_sync(DeviceState *dev)
{
    TouchState *s = J5_TOUCH(dev);

    if (s->down != s->was_down || (s->down && s->moved)) {
        s->was_down = s->down;
        qemu_irq_raise(s->irq);
        qemu_irq_lower(s->irq);
    }
    s->moved = false;
}

static const QemuInputHandler touch_handler = {
    .name = "Galaxy J5 touchscreen",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = touch_input,
    .sync = touch_sync,
};

static void touch_realize(DeviceState *dev, Error **errp)
{
    TouchState *s = J5_TOUCH(dev);

    qdev_init_gpio_out(dev, &s->irq, 1);
    qemu_input_handler_register(dev, &touch_handler);
}

static void touch_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = touch_event;
    k->send = touch_send;
    k->recv = touch_recv;
    DEVICE_CLASS(klass)->realize = touch_realize;
}

/* ---- Everything else: registers that keep their value, with exceptions ---- */

#define TYPE_J5_IO "j5-io"
OBJECT_DECLARE_SIMPLE_TYPE(IoState, J5_IO)

#define IRQ_OUT_EINT16  16      /* gpa2, all pins on one line */

struct IoState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint8_t *mem;
    uint32_t level[3];          /* pins of gpa0, gpa1, gpa2 */
    qemu_irq irq[17];
    bool trace;
    unsigned long seen[BITS_TO_LONGS(IO_SIZE >> 12)];
};

static uint32_t *io_reg(IoState *s, hwaddr a)
{
    return (uint32_t *)(s->mem + (a - IO_BASE));
}

/* External interrupts of the alive pins: con 0x700, mask 0x900, pend 0xa00 */
static void eint_update(IoState *s)
{
    uint32_t any = 0;

    for (int b = 0; b < 3; b++) {
        uint32_t *pend = io_reg(s, ALIVE_BASE + 0xa00 + 4 * b);
        uint32_t mask = *io_reg(s, ALIVE_BASE + 0x900 + 4 * b);
        uint32_t con = *io_reg(s, ALIVE_BASE + 0x700 + 4 * b);

        for (int i = 0; i < 8; i++) {
            int type = (con >> (4 * i)) & 7;
            bool on = s->level[b] & BIT(i);

            if ((type == 0 && !on) || (type == 1 && on)) {
                *pend |= BIT(i);
            }
            if (b < 2) {
                qemu_set_irq(s->irq[8 * b + i], !!(*pend & ~mask & BIT(i)));
            }
        }
        if (b == 2) {
            any = *pend & ~mask & 0xff;
        }
    }
    qemu_set_irq(s->irq[IRQ_OUT_EINT16], !!any);
}

static void io_pin(void *opaque, int n, int on)
{
    IoState *s = opaque;
    int b = n / 8, i = n % 8;
    int type = (*io_reg(s, ALIVE_BASE + 0x700 + 4 * b) >> (4 * i)) & 7;
    bool was = s->level[b] & BIT(i);

    if (was == !!on) {
        return;
    }
    s->level[b] = deposit32(s->level[b], i, 1, !!on);
    if ((on && (type == 3 || type == 4)) || (!on && (type == 2 || type == 4))) {
        *io_reg(s, ALIVE_BASE + 0xa00 + 4 * b) |= BIT(i);
    }
    eint_update(s);
}

static uint64_t io_read(void *opaque, hwaddr off, unsigned size)
{
    IoState *s = opaque;
    hwaddr a = IO_BASE + off;
    uint64_t v = 0;

    if (s->trace && !test_and_set_bit(off >> 12, s->seen)) {
        error_report("j5: first access to %#" HWADDR_PRIx, a);
    }
    memcpy(&v, s->mem + off, size);
    if (a >= ALIVE_BASE + 0x40 && a < ALIVE_BASE + 0xa0 && (a & 0x1f) == 4) {
        return s->level[(a - ALIVE_BASE - 0x40) / 0x20];
    }
    if (a == 0x13600000 + 0xc70c) {       /* USB: stopped unless running */
        v = *io_reg(s, 0x1360c704) & BIT(31) ? 0 : BIT(22);
    }
    return v;
}

static void io_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    IoState *s = opaque;
    hwaddr a = IO_BASE + off;

    if (s->trace && !test_and_set_bit(off >> 12, s->seen)) {
        error_report("j5: first access to %#" HWADDR_PRIx, a);
    }
    if (a >= ALIVE_BASE + 0xa00 && a < ALIVE_BASE + 0xa0c) {
        *io_reg(s, a) &= ~v;
        eint_update(s);
        return;
    }
    if (a == PMU_BASE + PMU_SWRESET && (v & 1)) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    if (a == PMU_BASE + PMU_PS_HOLD && !(v & BIT(8))) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return;
    }
    if (a == 0x10100000) {
        return;
    }
    if (a == 0x13600000 + 0xc120) {
        return;
    }
    if (a == 0x13600000 + 0xc704) {       /* USB: the reset ends by itself */
        v &= ~(uint64_t)BIT(30);
    }
    if (a == 0x1360c714 || (a >= 0x1360c800 && a < 0x1360ca00 &&
                            (a & 0xf) == 0xc)) {
        v &= ~(uint64_t)BIT(10);          /* USB: the command is done */
    }
    memcpy(s->mem + off, &v, size);
    if (a >= ALIVE_BASE + 0x700 && a < ALIVE_BASE + 0x90c) {
        eint_update(s);
    }
}

static const MemoryRegionOps io_ops = {
    .read = io_read,
    .write = io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void io_reset(DeviceState *dev)
{
    IoState *s = J5_IO(dev);
    uint32_t why = *io_reg(s, PMU_BASE + PMU_INFORM3);
    /* the PLLs as a bootloader leaves them: 26 MHz * M / P >> S, locked */
    static const struct { hwaddr a; uint32_t m, p, s; } pll[] = {
        { 0x10460100, 256, 4, 0 }, { 0x10460120, 205, 4, 0 },
        { 0x10460140, 205, 4, 0 }, { 0x10900100, 200, 4, 0 },
        { 0x10800100, 200, 4, 0 }, { 0x148d0100, 230, 4, 1 },
        { 0x148d01c0, 252, 4, 2 }, { 0x13730100, 295, 4, 2 },
        { 0x11460100, 216, 4, 1 }, { 0x144d0100, 205, 4, 1 },
    };

    memset(s->mem, 0, IO_SIZE);
    *io_reg(s, PMU_BASE + PMU_INFORM3) = why;
    *io_reg(s, PMU_BASE + PMU_PS_HOLD) = 0x5300;
    for (int i = 0; i < ARRAY_SIZE(pll); i++) {
        *io_reg(s, pll[i].a) = BIT(31) | BIT(29) | pll[i].m << 16 |
                               pll[i].p << 8 | pll[i].s;
    }
    *io_reg(s, 0x10100000) = 0xe7870000;  /* the chip's number */
    *io_reg(s, 0x10100010) = 0x10;
    *io_reg(s, 0x1360c120) = 0x5533210a;  /* USB controller */
    *io_reg(s, 0x1360c140) = 0x20204000;
    *io_reg(s, 0x1360c14c) = 0x0a420089;
    for (int b = 0; b < 3; b++) {
        *io_reg(s, ALIVE_BASE + 0x900 + 4 * b) = 0xff;
        s->level[b] = 0xff;
    }
    eint_update(s);
}

static void io_init(Object *obj)
{
    IoState *s = J5_IO(obj);

    s->mem = g_malloc0(IO_SIZE);
    s->trace = getenv("J5_TRACE");
    memory_region_init_io(&s->mmio, obj, &io_ops, s, TYPE_J5_IO, IO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (int i = 0; i < ARRAY_SIZE(s->irq); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_in(DEVICE(obj), io_pin, 24);
}

static void io_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), io_reset);
}

/* ---- Screen: the memory the bootloader hands over ---- */

#define TYPE_J5_SCREEN "j5-screen"
OBJECT_DECLARE_SIMPLE_TYPE(ScreenState, J5_SCREEN)

struct ScreenState {
    SysBusDevice parent_obj;
    QemuConsole *con;
    bool shown;
};

static void screen_update(void *opaque)
{
    ScreenState *s = opaque;
    DisplaySurface *d = qemu_console_surface(s->con);
    uint32_t line[FB_W];

    if (surface_width(d) != FB_W || surface_height(d) != FB_H) {
        qemu_console_resize(s->con, FB_W, FB_H);
        d = qemu_console_surface(s->con);
    }
    for (int y = 0; y < FB_H; y++) {
        uint8_t *to = surface_data(d) + y * surface_stride(d);
        address_space_read(&address_space_memory, FB_BASE + y * sizeof(line),
                           MEMTXATTRS_UNSPECIFIED, line, sizeof(line));
        if (memcmp(to, line, sizeof(line))) {
            memcpy(to, line, sizeof(line));
            dpy_gfx_update(s->con, 0, y, FB_W, 1);
        }
    }
}

static const GraphicHwOps screen_ops = {
    .gfx_update = screen_update,
};

static void screen_realize(DeviceState *dev, Error **errp)
{
    ScreenState *s = J5_SCREEN(dev);

    s->con = graphic_console_init(dev, 0, &screen_ops, s);
    qemu_console_resize(s->con, FB_W, FB_H);
}

static void screen_class_init(ObjectClass *klass, const void *data)
{
    DEVICE_CLASS(klass)->realize = screen_realize;
}

/* ---- The board and its bootloader ---- */

#define TYPE_J5_MACHINE MACHINE_TYPE_NAME("galaxy-j5-2017")
OBJECT_DECLARE_SIMPLE_TYPE(J5Machine, J5_MACHINE)

struct J5Machine {
    MachineState parent_obj;
    ARMCPU *cpu[J5_CPUS];
    BlockBackend *emmc;
    IoState *io;
    MemoryRegion ram_low, ram_high, ram_tail;
    char *mode;                 /* first start: system, recovery, download */
    char *cmdline;              /* added to the boot image's own */
    bool started;
    qemu_irq key[4];            /* power, home, volume up, volume down */
    uint32_t vol_up, home;
};

static void boot_text(const char *text, uint32_t colour)
{
    /* 5x7 letters, only what the bootloader says */
    static const struct { char c; uint8_t row[7]; } font[] = {
        {'A',{14,17,17,31,17,17,17}}, {'B',{30,17,17,30,17,17,30}},
        {'C',{14,17,16,16,16,17,14}}, {'D',{30,17,17,17,17,17,30}},
        {'E',{31,16,16,30,16,16,31}}, {'F',{31,16,16,30,16,16,16}},
        {'G',{14,17,16,23,17,17,15}}, {'H',{17,17,17,31,17,17,17}},
        {'I',{14,4,4,4,4,4,14}},      {'J',{7,2,2,2,2,18,12}},
        {'K',{17,18,20,24,20,18,17}}, {'L',{16,16,16,16,16,16,31}},
        {'M',{17,27,21,21,17,17,17}}, {'N',{17,25,21,19,17,17,17}},
        {'O',{14,17,17,17,17,17,14}}, {'P',{30,17,17,30,16,16,16}},
        {'Q',{14,17,17,17,21,18,13}}, {'R',{30,17,17,30,20,18,17}},
        {'S',{15,16,16,14,1,1,30}},   {'T',{31,4,4,4,4,4,4}},
        {'U',{17,17,17,17,17,17,14}}, {'V',{17,17,17,17,17,10,4}},
        {'W',{17,17,17,21,21,27,17}}, {'X',{17,17,10,4,10,17,17}},
        {'Y',{17,17,10,4,4,4,4}},     {'Z',{31,1,2,4,8,16,31}},
        {'5',{31,16,30,1,1,17,14}},   {'0',{14,17,19,21,25,17,14}},
        {'1',{4,12,4,4,4,4,14}},      {'2',{14,17,1,2,4,8,31}},
        {'7',{31,1,2,4,8,8,8}},       {'.',{0,0,0,0,0,12,12}},
        {':',{0,12,12,0,12,12,0}},    {'-',{0,0,0,31,0,0,0}},
    };
    g_autofree uint32_t *fb = g_new0(uint32_t, FB_W * FB_H);
    int y = 480;

    for (const char *p = text; *p;) {
        const char *e = strchrnul(p, '\n');
        int x = (FB_W - (e - p) * 24) / 2;
        for (; p < e; p++, x += 24) {
            for (int f = 0; f < ARRAY_SIZE(font); f++) {
                if (font[f].c != *p) {
                    continue;
                }
                for (int i = 0; i < 7 * 5 * 16; i++) {
                    int r = i / 80, c = i % 80 / 16, k = i % 16;
                    if (font[f].row[r] & (16 >> c)) {
                        fb[(y + r * 4 + k / 4) * FB_W + x + c * 4 + k % 4] =
                            colour;
                    }
                }
            }
        }
        y += 48;
        p += *p == '\n';
    }
    address_space_write(&address_space_memory, FB_BASE, MEMTXATTRS_UNSPECIFIED,
                        fb, FB_W * FB_H * 4);
}

static bool find_partition(BlockBackend *blk, const char *name, uint64_t *at,
                           uint64_t *size)
{
    uint8_t head[512];
    g_autofree uint8_t *e = NULL;
    uint32_t n, each;

    if (blk_pread(blk, 512, 512, head, 0) < 0 || memcmp(head, "EFI PART", 8)) {
        return false;
    }
    n = ldl_le_p(head + 80);
    each = ldl_le_p(head + 84);
    if (n > 256 || each < 128 || each > 512) {
        return false;
    }
    e = g_malloc(n * each);
    if (blk_pread(blk, ldq_le_p(head + 72) * 512, n * each, e, 0) < 0) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        char part[37] = "";
        for (int c = 0; c < 36; c++) {
            part[c] = e[i * each + 56 + 2 * c];
        }
        if (!strcmp(part, name)) {
            *at = ldq_le_p(e + i * each + 32) * 512;
            *size = (ldq_le_p(e + i * each + 40) + 1) * 512 - *at;
            return true;
        }
    }
    return false;
}

static bool has_text(const uint8_t *data, size_t size, const char *text)
{
    size_t n = strlen(text);
    const uint8_t *end = data + size, *p = data;

    while (p + n <= end && (p = memchr(p, text[0], end - p - n + 1))) {
        if (!memcmp(p, text, n)) {
            return true;
        }
        p++;
    }
    return false;
}

/* Returns what is wrong, or NULL when the kernel is ready to start */
static const char *load_image(J5Machine *m, const char *name)
{
    uint8_t h[2048];
    uint64_t at, size, off;
    uint32_t ks, rs, ss, page, ds;
    g_autofree uint8_t *img = NULL;
    g_autofree char *args = NULL;
    AddressSpace *as = &address_space_memory;
    uint8_t *dt, *fdt = NULL;
    void *tree;
    int node;

    if (!find_partition(m->emmc, name, &at, &size)) {
        return "NO PARTITION TABLE";
    }
    if (blk_pread(m->emmc, at, sizeof(h), h, 0) < 0 ||
        memcmp(h, "ANDROID!", 8)) {
        return "NOT A BOOT IMAGE";
    }
    ks = ldl_le_p(h + 8);
    rs = ldl_le_p(h + 16);
    ss = ldl_le_p(h + 24);
    page = ldl_le_p(h + 36);
    ds = ldl_le_p(h + 40);
    if (page < 2048 || page > 16384 || ks > size || rs > size || ss > size ||
        ds > size) {
        return "DAMAGED BOOT IMAGE";
    }
    off = page + ROUND_UP(ks, page) + ROUND_UP(rs, page) + ROUND_UP(ss, page);
    if (off + ds > size || !ds) {
        return "IMAGE TOO BIG OR NO DT";
    }
    img = g_malloc(off + ds);
    if (blk_pread(m->emmc, at, off + ds, img, 0) < 0) {
        return "READ ERROR";
    }
    if (rs > RAMDISK_MAX || ks > RAMDISK_ADDR - KERNEL_ADDR) {
        return "IMAGE TOO BIG";
    }

    /* Samsung's 3.18 kernels need far more of the chip than is modelled */
    if (has_text(img + page, ks, "Linux version 3.18")) {
        return "SAMSUNG'S 3.18 KERNEL:\nFOR THE REAL PHONE ONLY";
    }

    /* The DT image: the entry with this board's values and revision 7 */
    dt = img + off;
    if (memcmp(dt, "DTBH", 4)) {
        return "NO DTBH";
    }
    for (uint32_t i = 0; i < ldl_le_p(dt + 8) && 12 + 32 * (i + 1) <= ds; i++) {
        uint8_t *e = dt + 12 + 32 * i;
        if (ldl_le_p(e) == 7870 && ldl_le_p(e + 4) == 0x50a6 &&
            ldl_le_p(e + 8) == 0x217584da && ldl_le_p(e + 12) <= 7 &&
            ldl_le_p(e + 16) >= 7 && ldl_le_p(e + 20) + 40 < ds) {
            fdt = dt + ldl_le_p(e + 20);
        }
    }
    if (!fdt || fdt_check_header(fdt) ||
        fdt + fdt_totalsize(fdt) > img + off + ds) {
        return "NO DT FOR THIS BOARD";
    }
    tree = g_malloc0(DTB_MAX);
    if (fdt_open_into(fdt, tree, DTB_MAX)) {
        g_free(tree);
        return "BAD DT";
    }
    h[64 + 511] = 0;
    args = g_strdup_printf("%s%s%s", (char *)h + 64,
                           m->cmdline ? " " : "", m->cmdline ?: "");
    node = fdt_path_offset(tree, "/chosen");
    if (node < 0) {
        node = fdt_add_subnode(tree, 0, "chosen");
    }
    fdt_setprop_string(tree, node, "bootargs", args);
    fdt_setprop_u32(tree, node, "linux,initrd-start", RAMDISK_ADDR);
    fdt_setprop_u32(tree, node, "linux,initrd-end", RAMDISK_ADDR + rs);
    fdt_pack(tree);

    address_space_write(as, KERNEL_ADDR, MEMTXATTRS_UNSPECIFIED,
                        img + page, ks);
    address_space_write(as, RAMDISK_ADDR, MEMTXATTRS_UNSPECIFIED,
                        img + page + ROUND_UP(ks, page), rs);
    address_space_write(as, DTB_ADDR, MEMTXATTRS_UNSPECIFIED, tree,
                        fdt_totalsize(tree));
    g_free(tree);
    return NULL;
}

static void j5_start(void *opaque)
{
    J5Machine *m = opaque;
    uint32_t *why = io_reg(m->io, PMU_BASE + PMU_INFORM3);
    const char *mode = "system", *bad;
    g_autofree char *text = NULL;

    for (int i = 0; i < J5_CPUS; i++) {
        cpu_reset(CPU(m->cpu[i]));
    }
    if (!m->started && m->mode) {
        mode = m->mode;
    } else if (*why == REBOOT_RECOVERY) {
        mode = "recovery";
    } else if (*why == REBOOT_DOWNLOAD) {
        mode = "download";
    }
    /* Volume Up and Home held while it restarts: recovery, as on the phone */
    if (m->vol_up && m->home) {
        mode = "recovery";
    }
    m->started = true;
    *why = 0;

    if (!strcmp(mode, "download")) {
        boot_text("DOWNLOADING...\nDO NOT TURN OFF TARGET\n\n"
                  "USE FLASH IN THE EMULATOR MENU", 0xff40c0ff);
        CPU(m->cpu[0])->halted = 1;
        m->cpu[0]->power_state = PSCI_OFF;
        return;
    }
    boot_text("SAMSUNG\nGALAXY J5\n\nEMULATOR", 0xffffffff);
    bad = load_image(m, !strcmp(mode, "recovery") ? "RECOVERY" : "BOOT");
    if (bad) {
        text = g_strdup_printf("CANNOT START %s\n%s",
                               !strcmp(mode, "recovery") ? "RECOVERY" : "BOOT",
                               bad);
        error_report("j5: %s: %s", mode, bad);
        boot_text(text, 0xffff5050);
        CPU(m->cpu[0])->halted = 1;
        m->cpu[0]->power_state = PSCI_OFF;
        return;
    }
    cpu_set_pc(CPU(m->cpu[0]), KERNEL_ADDR);
    m->cpu[0]->env.xregs[0] = DTB_ADDR;
}

static void j5_key(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    J5Machine *m = J5_MACHINE(qdev_get_machine());
    InputKeyEvent *k = evt->u.key.data;
    int n = -1;

    switch (qemu_input_key_value_to_qcode(k->key)) {
    case Q_KEY_CODE_F1:
    case Q_KEY_CODE_POWER:
        n = 0;
        break;
    case Q_KEY_CODE_F2:
    case Q_KEY_CODE_HOME:
        n = 1;
        m->home = k->down;
        break;
    case Q_KEY_CODE_F3:
    case Q_KEY_CODE_VOLUMEUP:
        n = 2;
        m->vol_up = k->down;
        break;
    case Q_KEY_CODE_F4:
    case Q_KEY_CODE_VOLUMEDOWN:
        n = 3;
        break;
    default:
        return;
    }
    qemu_set_irq(m->key[n], !k->down);    /* pressed: to ground */
}

static const QemuInputHandler key_handler = {
    .name = "Galaxy J5 buttons",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = j5_key,
};

static DeviceState *j5_i2c(hwaddr a, qemu_irq irq, const char *type)
{
    DeviceState *d = qdev_new(type);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, a);
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irq);
    return d;
}

static void j5_init(MachineState *machine)
{
    J5Machine *m = J5_MACHINE(machine);
    MemoryRegion *sys = get_system_memory();
    DeviceState *gic, *d, *io;
    I2CSlave *chip;
    static const hwaddr mmc[] = { 0x13540000, 0x13550000, 0x13560000 };
    static const int key_pin[] = { 0, 15, 16, 17 };

    if (machine->ram_size != 2 * GiB) {
        error_report("The Galaxy J5 has 2 GiB of memory");
        exit(1);
    }
    memory_region_init_alias(&m->ram_low, OBJECT(m), "j5.ram0", machine->ram,
                             0, 1 * GiB);
    memory_region_add_subregion(sys, 0x40000000, &m->ram_low);
    memory_region_init_alias(&m->ram_high, OBJECT(m), "j5.ram1", machine->ram,
                             1 * GiB, 1 * GiB);
    memory_region_add_subregion(sys, 0x80000000, &m->ram_high);

    io = qdev_new(TYPE_J5_IO);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(io), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(io), 0, IO_BASE, -10);
    m->io = J5_IO(io);

    for (int i = 0; i < J5_CPUS; i++) {
        Object *c = object_new(machine->cpu_type);
        object_property_set_int(c, "mp-affinity", (i / 4) << 8 | i % 4,
                                &error_fatal);
        object_property_set_bool(c, "has_el3", false, &error_fatal);
        object_property_set_bool(c, "has_el2", false, &error_fatal);
        object_property_set_int(c, "psci-conduit", QEMU_PSCI_CONDUIT_SMC,
                                &error_fatal);
        object_property_set_int(c, "cntfrq", 26000000, &error_fatal);
        object_property_set_bool(c, "start-powered-off", i > 0, &error_fatal);
        qdev_realize(DEVICE(c), NULL, &error_fatal);
        m->cpu[i] = ARM_CPU(c);
    }

    gic = qdev_new("arm_gic");
    qdev_prop_set_uint32(gic, "num-cpu", J5_CPUS);
    qdev_prop_set_uint32(gic, "num-irq", J5_SPIS + 32);
    qdev_prop_set_uint32(gic, "revision", 2);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gic), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gic), 0, GIC_BASE + 0x1000);
    sysbus_mmio_map(SYS_BUS_DEVICE(gic), 1, GIC_BASE + 0x2000);
    for (int i = 0; i < J5_CPUS; i++) {
        DeviceState *c = DEVICE(m->cpu[i]);
        static const int timer[] = {
            [GTIMER_PHYS] = 14, [GTIMER_VIRT] = 11,
            [GTIMER_HYP] = 10, [GTIMER_SEC] = 13,
        };
        for (int t = 0; t < ARRAY_SIZE(timer); t++) {
            qdev_connect_gpio_out(c, t, qdev_get_gpio_in(gic,
                                  J5_SPIS + i * 32 + 16 + timer[t]));
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(gic), i,
                           qdev_get_gpio_in(c, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(gic), i + J5_CPUS,
                           qdev_get_gpio_in(c, ARM_CPU_FIQ));
    }
#define SPI(n) qdev_get_gpio_in(gic, n)

    for (int i = 0; i < 17; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(io), i, SPI(i));
    }
    for (int i = 0; i < 4; i++) {
        m->key[i] = qdev_get_gpio_in(io, key_pin[i]);
    }

    exynos4210_uart_create(0x13800000, 256, 0, NULL, SPI(0x1a5));
    exynos4210_uart_create(0x13810000, 64, 1, NULL, SPI(0x1a6));
    exynos4210_uart_create(0x13820000, 256, 2, serial_hd(0), SPI(0x1a7));

    /* the power chip and its clock */
    d = j5_i2c(0x10510000, SPI(0x173), TYPE_J5_HSI2C);
    i2c_slave_create_simple(J5_HSI2C(d)->bus, TYPE_J5_REGCHIP, 0x66);
    chip = i2c_slave_new(TYPE_J5_REGCHIP, 0x68);
    qdev_prop_set_bit(DEVICE(chip), "rtc", true);
    i2c_slave_realize_and_unref(chip, J5_HSI2C(d)->bus, &error_fatal);

    d = j5_i2c(0x13890000, SPI(0x1ae), "exynos4210.i2c");
    chip = i2c_slave_create_simple(I2C_BUS(qdev_get_child_bus(d, "i2c")),
                                   TYPE_J5_TOUCH, 0x50);
    qdev_connect_gpio_out(DEVICE(chip), 0, qdev_get_gpio_in(io, 6));

    /* eMMC, the Wi-Fi's slot (empty) and the microSD card */
    for (int i = 0; i < 3; i++) {
        DriveInfo *di = i == 1 ? NULL : drive_get(IF_SD, 0, i / 2);
        DeviceState *card;

        d = qdev_new(TYPE_J5_DWMMC);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, mmc[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, SPI(0xf5 + i));
        if (!di) {
            continue;
        }
        card = qdev_new(i ? TYPE_SD_CARD : TYPE_EMMC);
        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di),
                                &error_fatal);
        qdev_realize_and_unref(card, qdev_get_child_bus(d, "sd-bus"),
                               &error_fatal);
        if (!i) {
            m->emmc = blk_by_legacy_dinfo(di);
        }
    }
    if (!m->emmc) {
        error_report("The phone's memory is missing: -drive if=sd,index=0,...");
        exit(1);
    }

    d = qdev_new(TYPE_J5_SCREEN);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    qemu_input_handler_register(io, &key_handler);
    qemu_register_reset(j5_start, m);
}

static char *j5_get_mode(Object *o, Error **errp)
{
    return g_strdup(J5_MACHINE(o)->mode ?: "system");
}

static void j5_set_mode(Object *o, const char *v, Error **errp)
{
    if (strcmp(v, "system") && strcmp(v, "recovery") && strcmp(v, "download")) {
        error_setg(errp, "start is system, recovery or download");
        return;
    }
    g_free(J5_MACHINE(o)->mode);
    J5_MACHINE(o)->mode = g_strdup(v);
}

static char *j5_get_args(Object *o, Error **errp)
{
    return g_strdup(J5_MACHINE(o)->cmdline ?: "");
}

static void j5_set_args(Object *o, const char *v, Error **errp)
{
    g_free(J5_MACHINE(o)->cmdline);
    J5_MACHINE(o)->cmdline = g_strdup(v);
}

static void j5_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Samsung Galaxy J5 (2017), SM-J530F (Exynos 7870)";
    mc->init = j5_init;
    mc->max_cpus = mc->min_cpus = mc->default_cpus = J5_CPUS;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "j5.ram";
    mc->block_default_type = IF_SD;
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "start", j5_get_mode, j5_set_mode);
    object_class_property_add_str(oc, "extra-args", j5_get_args, j5_set_args);
}

static const TypeInfo j5_types[] = {
    { .name = TYPE_J5_DWMMC, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(DwMmcState), .instance_init = dw_init,
      .class_init = dw_class_init },
    { .name = TYPE_J5_HSI2C, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Hsi2cState), .instance_init = hs_init,
      .class_init = hs_class_init },
    { .name = TYPE_J5_REGCHIP, .parent = TYPE_I2C_SLAVE,
      .instance_size = sizeof(RegChip), .class_init = rc_class_init },
    { .name = TYPE_J5_TOUCH, .parent = TYPE_I2C_SLAVE,
      .instance_size = sizeof(TouchState), .class_init = touch_class_init },
    { .name = TYPE_J5_IO, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(IoState), .instance_init = io_init,
      .class_init = io_class_init },
    { .name = TYPE_J5_SCREEN, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(ScreenState), .class_init = screen_class_init },
    { .name = TYPE_J5_MACHINE, .parent = TYPE_MACHINE,
      .instance_size = sizeof(J5Machine), .class_init = j5_class_init },
};
DEFINE_TYPES(j5_types)
