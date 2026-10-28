/* TC3xx I2C packet/FIFO master controller. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#define TYPE_TRICORE_I2C "tricore-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(TriCoreI2CState, TRICORE_I2C)
#define R(s,o) ((s)->regs[(o)/4])
struct TriCoreI2CState {
    SysBusDevice parent_obj;
    MemoryRegion core, wrapper;
    I2CBus *bus;
    QEMUTimer *timer;
    qemu_irq irq[3];
    uint32_t regs[0x94/4], wrap[8];
    uint8_t tx[32], rx[32];
    unsigned tx_head, tx_count, rx_head, rx_count;
    unsigned tx_total, tx_sent, rx_total, rx_received;
    bool addressed, receiving, active;
};
static unsigned fifo_width(TriCoreI2CState *s, bool rx)
{
    unsigned shift = rx ? 8 : 12;
    return 1u << MIN((R(s,0x28) >> shift) & 3, 2);
}
static bool i2c_enabled(TriCoreI2CState *s)
{
    return !(R(s,0) & 2) && !(s->wrap[0] & 2) && (R(s,0x10) & 1);
}
static void i2c_update(TriCoreI2CState *s)
{
    uint32_t requests = R(s,0x80) & 15;
    unsigned rxburst = fifo_width(s,true) * (1u << MIN(R(s,0x28) & 3,2));
    unsigned txburst = fifo_width(s,false) * (1u << MIN((R(s,0x28)>>4)&3,2));
    if ((s->receiving || s->rx_count) && s->rx_count) {
        if (s->rx_count >= rxburst) { requests |= 8; }
        if (s->rx_received == s->rx_total) { requests |= 4; }
    } else if (s->active && !s->receiving &&
               s->tx_sent + s->tx_count < s->tx_total &&
               s->tx_count <= 8 * fifo_width(s,false) - txburst) {
        requests |= s->tx_total - s->tx_sent - s->tx_count <= txburst ? 4 : 8;
    }
    R(s,0x80) = requests |
        ((R(s,0x64) & R(s,0x60)) ? 16 : 0) |
        ((R(s,0x74) & R(s,0x70)) ? 32 : 0);
    R(s,0x88) = R(s,0x80) & R(s,0x84);
    qemu_set_irq(s->irq[0], !!(R(s,0x88)&15));
    qemu_set_irq(s->irq[1], !!(R(s,0x88)&16));
    qemu_set_irq(s->irq[2], !!(R(s,0x88)&32));
}
static void i2c_finish(TriCoreI2CState *s, bool force_stop)
{
    s->active = false;
    s->receiving = false;
    R(s,0x74) |= 1u << 5;
    if (force_stop || (R(s,0x20)&(1u<<21))) {
        if (i2c_bus_busy(s->bus)) { i2c_end_transfer(s->bus); }
        R(s,0x24) = 0;
    } else {
        R(s,0x24) = 2;
    }
    timer_del(s->timer);
    i2c_update(s);
}
static void i2c_schedule(TriCoreI2CState *s)
{
    if (s->active && i2c_enabled(s) && !timer_pending(s->timer)) {
        unsigned dec = MAX(R(s,0x18)&0xffff,1);
        unsigned inc = MAX((R(s,0x18)>>16)&0xff,1);
        unsigned rmc = MAX((R(s,0)>>8)&0xff,1);
        int64_t byte_ns = MAX(1LL,9000000000LL * 2 * dec * rmc / (100000000LL * inc));
        timer_mod(s->timer,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+byte_ns);
    }
}
static void i2c_tick(void *opaque)
{
    TriCoreI2CState *s=opaque;
    if (!s->active || !i2c_enabled(s)) { return; }
    if (s->receiving) {
        if (s->rx_count < 8*fifo_width(s,true) && s->rx_received<s->rx_total) {
            s->rx[(s->rx_head+s->rx_count++)%32]=i2c_recv(s->bus);
            R(s,0x30)=++s->rx_received;
            if (s->rx_received==s->rx_total) {
                i2c_nack(s->bus);
                i2c_finish(s,false);
            }
        }
    } else if (s->tx_count) {
        uint8_t value=s->tx[s->tx_head];
        s->tx_head=(s->tx_head+1)%32;
        s->tx_count--;
        s->tx_sent++;
        if (!s->addressed) {
            s->addressed=true;
            if (i2c_start_transfer(s->bus,value>>1,value&1)) {
                R(s,0x74)|=1u<<4;
                i2c_finish(s,!!(R(s,0x20)&(1u<<20)));
                return;
            }
            s->receiving=value&1;
            R(s,0x24)=2 | (s->receiving?4:0);
            if (s->receiving) {
                R(s,0x74)|=1u<<6;
                if (!s->rx_total) { i2c_finish(s,false); }
            }
        } else if (i2c_send(s->bus,value)) {
            R(s,0x74)|=1u<<4;
            i2c_finish(s,!!(R(s,0x20)&(1u<<20)));
            return;
        }
        if (!s->receiving && s->tx_sent==s->tx_total) { i2c_finish(s,false); }
    }
    i2c_update(s);
    i2c_schedule(s);
}
static uint64_t i2c_regs_read(void *opaque,hwaddr off,unsigned size)
{
    TriCoreI2CState *s=opaque;
    if (off==0xc000) {
        uint32_t result=0;
        unsigned count=MIN(fifo_width(s,true),s->rx_count);
        if (!count) { R(s,0x64)|=1; }
        for (unsigned i=0;i<count;i++) {
            result|=(uint32_t)s->rx[s->rx_head]<<(i*8);
            s->rx_head=(s->rx_head+1)%32; s->rx_count--;
        }
        if (!s->rx_count) { R(s,0x80)&=~15u; }
        i2c_update(s); i2c_schedule(s);
        return result;
    }
    if (off==0x38) {
        unsigned count=s->receiving || s->rx_count ? s->rx_count : s->tx_count;
        unsigned width=fifo_width(s,s->receiving || s->rx_count);
        if ((s->receiving || s->rx_count) && s->rx_received < s->rx_total) {
            return count/width;
        }
        return DIV_ROUND_UP(count,width);
    }
    if (off<sizeof(s->regs)) { return R(s,off); }
    qemu_log_mask(LOG_UNIMP,"TriCore I2C read 0x%" HWADDR_PRIx "\n",off);
    return 0;
}
static void i2c_regs_write(void *opaque,hwaddr off,uint64_t value,unsigned size)
{
    TriCoreI2CState *s=opaque;
    uint32_t v=value;
    if (off==0x8000) {
        unsigned count=MIN(fifo_width(s,false),s->tx_total-s->tx_sent-s->tx_count);
        for (unsigned i=0;i<count;i++) {
            if (s->tx_count==8*fifo_width(s,false)) { R(s,0x64)|=8; break; }
            s->tx[(s->tx_head+s->tx_count++)%32]=v>>(i*8);
        }
        i2c_schedule(s);
    } else if (off==0x34) {
        if (s->active) { R(s,0x64)|=8; }
        else {
            R(s,off)=v&0x3fff;
            s->tx_total=R(s,off); s->tx_sent=0;
            s->rx_total=R(s,0x2c)&0x3fff; s->rx_received=0;
            s->tx_head=s->tx_count=s->rx_head=s->rx_count=0;
            R(s,0x30)=0;
            s->addressed=s->receiving=false;
            s->active=s->tx_total!=0;
            if (!(R(s,0x20)&(1u<<19)) || (R(s,0x20)&(1u<<16))) {
                qemu_log_mask(LOG_UNIMP,"TriCore I2C slave/ten-bit mode unsupported\n");
                R(s,0x74)|=1u<<3;
                i2c_finish(s,true);
            } else { i2c_schedule(s); }
        }
    } else {
        switch (off) {
        case 0: R(s,off)=(v&~2u)|((v&1)<<1); break;
        case 0x10: R(s,off)=v&1; if (!R(s,off)) { timer_del(s->timer); } break;
        case 0x14:
            if (v&2) { i2c_finish(s,true); }
            if (v&1) { i2c_finish(s,false); }
            break;
        case 0x68: R(s,0x64)&=~v; break;
        case 0x78: R(s,0x74)&=~v; break;
        case 0x8c: R(s,0x80)&=~(v&15); break;
        case 0x90: R(s,0x80)|=v&15; break;
        case 0x2c:
            R(s,off)=v&0x3fff;
            if (s->active && !s->addressed) { s->rx_total=R(s,off); }
            break;
        case 0x18: case 0x1c: case 0x20: case 0x28:
        case 0x40: case 0x60: case 0x70: case 0x84: R(s,off)=v; break;
        default: qemu_log_mask(LOG_UNIMP,"TriCore I2C write 0x%" HWADDR_PRIx "\n",off);
        }
        i2c_schedule(s);
    }
    i2c_update(s);
}
static void i2c_reset(DeviceState *dev)
{
    TriCoreI2CState *s=TRICORE_I2C(dev);
    timer_del(s->timer);
    if (i2c_bus_busy(s->bus)) { i2c_end_transfer(s->bus); }
    memset(s->regs,0,sizeof(s->regs)); memset(s->wrap,0,sizeof(s->wrap));
    s->tx_head=s->tx_count=s->rx_head=s->rx_count=0;
    s->active=s->addressed=s->receiving=false;
    s->tx_total=s->tx_sent=s->rx_total=s->rx_received=0;
    R(s,0)=3; R(s,8)=0x00140000; s->wrap[0]=3;
    s->wrap[1]=0x0038c000; s->wrap[3]=UINT32_MAX;
    i2c_update(s);
}
static uint64_t i2c_wrap_read(void *opaque,hwaddr off,unsigned size)
{
    TriCoreI2CState *s=opaque; return s->wrap[off/4];
}
static void i2c_wrap_write(void *opaque,hwaddr off,uint64_t v,unsigned size)
{
    TriCoreI2CState *s=opaque;
    switch (off) {
    case 0: s->wrap[0]=(v&1)|((v&1)<<1); i2c_schedule(s); break;
    case 8: case 12: s->wrap[off/4]=v; break;
    case 0x14: case 0x18:
        s->wrap[off/4]=v&1;
        if ((s->wrap[5]&s->wrap[6])&1) {
            i2c_reset(DEVICE(s)); s->wrap[5]=3; s->wrap[6]=1;
        }
        break;
    case 0x1c: if (v&1) { s->wrap[5]&=~2u; } break;
    default: qemu_log_mask(LOG_UNIMP,"TriCore I2C wrapper write\n");
    }
}
static const MemoryRegionOps i2c_regs_ops={
    .read=i2c_regs_read,.write=i2c_regs_write,.endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4},
};
static const MemoryRegionOps i2c_wrap_ops={
    .read=i2c_wrap_read,.write=i2c_wrap_write,.endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4},
};
static void i2c_realize(DeviceState *dev,Error **errp)
{
    TriCoreI2CState *s=TRICORE_I2C(dev);
    s->bus=i2c_init_bus(dev,"i2c");
    s->timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,i2c_tick,s);
    memory_region_init_io(&s->core,OBJECT(s),&i2c_regs_ops,s,"tricore-i2c",0x10000);
    memory_region_init_io(&s->wrapper,OBJECT(s),&i2c_wrap_ops,s,"tricore-i2c-wrapper",0x20);
    sysbus_init_mmio(SYS_BUS_DEVICE(s),&s->core);
    sysbus_init_mmio(SYS_BUS_DEVICE(s),&s->wrapper);
    for (unsigned i=0;i<3;i++) { sysbus_init_irq(SYS_BUS_DEVICE(s),&s->irq[i]); }
}
static const VMStateDescription i2c_vmstate={.name=TYPE_TRICORE_I2C,.unmigratable=true};
static void i2c_class_init(ObjectClass *klass,const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass); dc->realize=i2c_realize;
    device_class_set_legacy_reset(dc,i2c_reset); dc->vmsd=&i2c_vmstate;
}
static const TypeInfo i2c_type={.name=TYPE_TRICORE_I2C,.parent=TYPE_SYS_BUS_DEVICE,
    .instance_size=sizeof(TriCoreI2CState),.class_init=i2c_class_init};
static void i2c_register(void) { type_register_static(&i2c_type); }
type_init(i2c_register)
