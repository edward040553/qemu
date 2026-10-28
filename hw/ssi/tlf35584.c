/* TLF35584 functional PMIC: SPI protection, state control and watchdogs.
 * Infineon datasheet Rev.2.0, chapters 11, 13 and 15.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/ssi/ssi.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#define TYPE_TLF35584 "tlf35584"
OBJECT_DECLARE_SIMPLE_TYPE(TLF35584State,TLF35584)
enum { LONG_WINDOW, CLOSED_WINDOW, OPEN_WINDOW };
enum { INT_N, RESET_N, SS1, SS2, UC_ENABLE, STBY_ENABLE, REF_ENABLE, COM_ENABLE };
struct TLF35584State {
    SSIPeripheral parent_obj;
    uint8_t regs[64];
    unsigned count,key_index,window,low_failures,response_index;
    uint16_t input;
    uint8_t read_data;
    int64_t frame_start;
    bool locked,key_locking,write,device_request,wwd_serviced,fwd_serviced,response_good;
    bool fail_safe_disabled,watchdog_enabled,wdi,wake,err;
    unsigned pending_state;
    qemu_irq output[8];
    QEMUTimer *wwd,*fwd,*reset_release,*ss2,*transition,*wake_timer;
};
static void tlf_outputs(TLF35584State *s)
{
    unsigned state=s->regs[0x27]&7;
    bool powered=state!=0 && state!=4;
    qemu_set_irq(s->output[INT_N],!(s->regs[0x1c]&127));
    qemu_set_irq(s->output[UC_ENABLE],powered);
    qemu_set_irq(s->output[STBY_ENABLE],state!=0);
    qemu_set_irq(s->output[REF_ENABLE],powered && (s->regs[0x27]&8));
    qemu_set_irq(s->output[COM_ENABLE],powered && (s->regs[0x27]&32));
    s->regs[0x26]=(state?4:0)|(powered?8:0)|
                  (powered && (s->regs[0x27]&8)?32:0)|
                  (powered && (s->regs[0x27]&32)?16:0);
}
static void tlf_spi_error(TLF35584State *s,unsigned flag)
{
    s->regs[0x1f]|=flag; s->regs[0x1c]|=4; tlf_outputs(s);
}
static int64_t tlf_cycle(TLF35584State *s)
{
    return (s->regs[0x0d]&1)?1000000:100000;
}
static void tlf_safe2(void *opaque)
{
    TLF35584State *s=opaque; qemu_set_irq(s->output[SS2],0);
}
static void tlf_safe(TLF35584State *s)
{
    static const unsigned delays[]={0,10,50,100,250};
    unsigned delay=delays[MIN((s->regs[0x0c]>>5)&7,4)];
    qemu_set_irq(s->output[SS1],0);
    timer_mod(s->ss2,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+delay*1000000LL);
}
static void tlf_release_reset(void *opaque)
{
    TLF35584State *s=opaque; qemu_set_irq(s->output[RESET_N],1);
}
static void tlf_reset_mcu(TLF35584State *s)
{
    static const unsigned delays[]={200,400,800,1000,2000,4000,10000,15000};
    s->regs[0x27]=(s->regs[0x27]&~7u)|1;
    s->wwd_serviced=s->fwd_serviced=false;
    tlf_safe(s);
    /* R127/MPS development mode masks watchdog/ERR contributions to ROT,
     * but preserves fault reporting, safe outputs and the move to INIT.
     * TLF35584 Rev.2.0 section 11.7. */
    if (!s->fail_safe_disabled) {
        qemu_set_irq(s->output[RESET_N],0);
        timer_mod(s->reset_release,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+delays[s->regs[1]&7]*1000LL);
    }
    tlf_outputs(s);
}
static void tlf_start_window(TLF35584State *s,unsigned window)
{
    s->window=window;
    unsigned cycles=window==LONG_WINDOW?600:
        50*((s->regs[window==CLOSED_WINDOW?0x10:0x11]&31)+1);
    timer_mod(s->wwd,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+cycles*tlf_cycle(s));
}
static bool tlf_watchdogs_active(TLF35584State *s)
{
    unsigned state=s->regs[0x27]&7;
    return state==1 || state==2 || state==5 || (state==3 && (s->regs[0x0e]&16));
}
static void tlf_wwd_error(TLF35584State *s,unsigned amount)
{
    unsigned count=MIN((s->regs[0x29]&15)+amount,15);
    s->regs[0x29]=count; s->regs[0x1d]|=2; s->regs[0x1c]|=1;
    if (count>(s->regs[0x0d]>>4)) {
        s->regs[0x1b]|=8; s->regs[0x29]=0;
        tlf_reset_mcu(s); tlf_start_window(s,LONG_WINDOW);
    }
    tlf_outputs(s);
}
static void tlf_wwd_timeout(void *opaque)
{
    TLF35584State *s=opaque;
    if (!(s->regs[0x0d]&8) || !tlf_watchdogs_active(s)) { return; }
    if (s->window==CLOSED_WINDOW) { tlf_start_window(s,OPEN_WINDOW); return; }
    if (s->window==LONG_WINDOW) {
        s->low_failures++;
        tlf_wwd_error(s,1);
        if (s->low_failures>=3 && !s->fail_safe_disabled) {
            s->regs[0x27]=0; timer_del(s->fwd);
            tlf_safe(s); tlf_outputs(s); return;
        }
        if (s->low_failures>=2) {
            s->regs[0x1b]|=s->low_failures==2?64:128;
            tlf_reset_mcu(s);
        }
        tlf_start_window(s,LONG_WINDOW);
    } else {
        tlf_wwd_error(s,1); tlf_start_window(s,CLOSED_WINDOW);
    }
}
static void tlf_wwd_trigger(TLF35584State *s)
{
    if (!(s->regs[0x0d]&8) || !tlf_watchdogs_active(s)) { return; }
    if (s->window==CLOSED_WINDOW) { tlf_wwd_error(s,2); return; }
    s->wwd_serviced=true; s->low_failures=0;
    if (s->regs[0x29]) { s->regs[0x29]--; }
    tlf_start_window(s,CLOSED_WINDOW); tlf_outputs(s);
}
static void tlf_fwd_start(TLF35584State *s)
{
    unsigned cycles=50*((s->regs[0x0f]&31)+1);
    timer_mod(s->fwd,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+cycles*tlf_cycle(s));
}
static void tlf_fwd_error(TLF35584State *s,unsigned amount)
{
    unsigned count=MIN((s->regs[0x2b]&15)+amount,15);
    s->regs[0x2b]=count; s->regs[0x1d]|=4; s->regs[0x1c]|=1;
    if (count>(s->regs[0x0e]&15)) {
        s->regs[0x1b]|=16; s->regs[0x2b]=0; tlf_reset_mcu(s);
    }
    tlf_outputs(s);
}
static void tlf_fwd_timeout(void *opaque)
{
    TLF35584State *s=opaque;
    if (!(s->regs[0x0d]&4) || !tlf_watchdogs_active(s)) { return; }
    tlf_fwd_error(s,2);
    s->response_index=0; s->response_good=true;
    s->regs[0x2a]=0x30|((s->regs[0x2a]+1)&15);
    tlf_fwd_start(s);
}
static void tlf_fwd_response(TLF35584State *s,unsigned reg,uint8_t data)
{
    static const uint8_t replies[16][4]={
        {0xff,0x0f,0xf0,0x00},{0xb0,0x40,0xbf,0x4f},
        {0xe9,0x19,0xe6,0x16},{0xa6,0x56,0xa9,0x59},
        {0x75,0x85,0x7a,0x8a},{0x3a,0xca,0x35,0xc5},
        {0x63,0x93,0x6c,0x9c},{0x2c,0xdc,0x23,0xd3},
        {0xd2,0x22,0xdd,0x2d},{0x9d,0x6d,0x92,0x62},
        {0xc4,0x34,0xcb,0x3b},{0x8b,0x7b,0x84,0x74},
        {0x58,0xa8,0x57,0xa7},{0x17,0xe7,0x18,0xe8},
        {0x4e,0xbe,0x41,0xb1},{0x01,0xf1,0x0e,0xfe},
    };
    if (!(s->regs[0x0d]&4) || !tlf_watchdogs_active(s)) { return; }
    unsigned question=s->regs[0x2a]&15;
    s->response_good &= data==replies[question][s->response_index];
    if (++s->response_index<4) {
        s->regs[0x2a]=((3-s->response_index)<<4)|question;
        return;
    }
    if (reg==0x19) { tlf_fwd_start(s); }
    if (s->response_good) {
        s->fwd_serviced=true;
        if (s->regs[0x2b]) { s->regs[0x2b]--; }
    } else { tlf_fwd_error(s,2); }
    s->regs[0x2a]=(s->response_good?64:0)|0x30|((question+1)&15);
    s->response_index=0; s->response_good=true;
}
static void tlf_watchdogs_config(TLF35584State *s)
{
    timer_del(s->wwd); timer_del(s->fwd);
    if (!tlf_watchdogs_active(s)) { return; }
    s->response_index=0; s->response_good=true; s->regs[0x2a]=0x30;
    if (s->regs[0x0d]&8) { tlf_start_window(s,LONG_WINDOW); }
    if (s->regs[0x0d]&4) { tlf_fwd_start(s); }
}
static void tlf_low_power_wake(void *opaque)
{
    TLF35584State *s=opaque;
    s->regs[0x1e]|=4; s->regs[0x1c]|=2;
    s->regs[0x27]=(s->regs[0x27]&~7u)|5;
    tlf_watchdogs_config(s); tlf_outputs(s);
}
static void tlf_transition(void *opaque)
{
    TLF35584State *s=opaque;
    unsigned state=s->pending_state;
    unsigned rails=s->regs[0x15]&0xe8;
    s->regs[0x27]=state|16|rails;
    if (state==2) {
        timer_del(s->ss2);
        qemu_set_irq(s->output[SS1],1); qemu_set_irq(s->output[SS2],1);
    } else { tlf_safe(s); }
    if (state==3 || state==4) {
        if (s->regs[0]&128) {
            uint32_t count=s->regs[0x12]|(s->regs[0x13]<<8)|(s->regs[0x14]<<16);
            int64_t cycle=(s->regs[0]&64)?10000000:10000;
            timer_mod(s->wake_timer,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+MAX(count,1)*cycle);
        }
    }
    tlf_watchdogs_config(s); tlf_outputs(s);
    s->regs[0x15]&=~7u; s->regs[0x16]|=7;
}
static uint8_t tlf_read(TLF35584State *s,unsigned reg)
{
    if (reg>=0x30) { tlf_spi_error(s,4); return 0; }
    return reg>=4 && reg<=10 ? (uint8_t)~s->regs[reg] : s->regs[reg];
}
static void tlf_key(TLF35584State *s,uint8_t data)
{
    static const uint8_t unlock[]={0xab,0xef,0x56,0x12};
    static const uint8_t lock[]={0xdf,0x34,0xbe,0xca};
    if (!s->key_index) { s->key_locking=data==lock[0]; }
    const uint8_t *keys=s->key_locking?lock:unlock;
    if (data!=keys[s->key_index]) {
        s->key_index=0; s->regs[0x28]=s->locked; tlf_spi_error(s,16); return;
    }
    s->key_index++;
    s->regs[0x28]=s->locked|(((1u<<s->key_index)-1)<<4);
    if (s->key_index==4) {
        s->locked=s->key_locking;
        s->key_index=0; s->regs[0x28]=(s->regs[0x28]&0xf0)|s->locked;
        if (s->locked) {
            for (unsigned i=0;i<7;i++) { s->regs[0x0b+i]=s->regs[4+i]; }
            tlf_watchdogs_config(s);
        }
    }
}
static void tlf_write(TLF35584State *s,unsigned reg,uint8_t data)
{
    if (reg>=0x30) { tlf_spi_error(s,4); return; }
    if (s->key_index && reg!=3) {
        s->key_index=0; s->regs[0x28]=s->locked; tlf_spi_error(s,16);
    }
    if (reg==3) { tlf_key(s,data); return; }
    if (reg>=4 && reg<=10) {
        if (s->locked) { tlf_spi_error(s,16); return; }
        static const uint8_t masks[]={0x1f,0xff,0xff,0x1f,0x1f,0x1f,0x1f};
        s->regs[reg]=data&masks[reg-4]; return;
    }
    if (reg>=0x1a && reg<=0x25) {
        s->regs[reg]&=~data;
        if (reg==0x1c && !(s->regs[reg]&127)) { s->regs[reg]=0; }
        tlf_outputs(s); return;
    }
    switch (reg) {
    case 0: s->regs[reg]=data&0xcf; break;
    case 1: s->regs[reg]=data&7; break;
    case 2: s->regs[reg]=data&31; break;
    case 0x12: case 0x13: case 0x14: s->regs[reg]=data; break;
    case 0x15: s->regs[reg]=data&0xef; s->device_request=true; break;
    case 0x16:
        s->regs[reg]=data&0xef;
        if (!s->device_request || ((s->regs[0x15]^data)&0xef)!=0xef) {
            s->regs[0x1d]|=32; s->regs[0x1c]|=1; tlf_outputs(s); break;
        }
        s->device_request=false;
        unsigned state=s->regs[0x15]&7, current=s->regs[0x27]&7;
        bool allowed=state==0 || state==1 ||
            (state==2 && (current==1 || current==5 || current==2) &&
             (!(s->regs[0x0d]&8)||s->wwd_serviced) &&
             (!(s->regs[0x0d]&4)||s->fwd_serviced)) ||
            ((state==3 || state==4) && current==2);
        if (!allowed) { s->regs[0x1d]|=32; s->regs[0x1c]|=1; tlf_outputs(s); break; }
        s->pending_state=state?state:current;
        timer_mod(s->transition,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+
            ((state==3||state==4)?100000LL*((s->regs[0]&15)+1):1000));
        break;
    case 0x17:
        if ((data&1)!=((s->regs[0x17]>>7)&1)) {
            s->regs[0x17]=(data&1)<<7;
            if (s->regs[0x0d]&2) { tlf_wwd_trigger(s); }
        }
        break;
    case 0x18: case 0x19: s->regs[reg]=data; tlf_fwd_response(s,reg,data); break;
    case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        qemu_log_mask(LOG_UNIMP,"TLF35584 ABIST pending, register 0x%x\n",reg); break;
    default: qemu_log_mask(LOG_GUEST_ERROR,"TLF35584 write to read-only 0x%x\n",reg);
    }
}
static uint32_t tlf_transfer(SSIPeripheral *dev,uint32_t bit)
{
    TLF35584State *s=TLF35584(dev);
    unsigned out=1;
    if (!(s->regs[0x27]&7) || (s->regs[0x27]&7)==4) { return 1; }
    if (!s->count) { s->write=bit&1; }
    if (s->write) { out=bit&1; }
    else if (s->count>0 && s->count<7) { out=0; }
    else if (s->count>=7 && s->count<15) { out=(s->read_data>>(14-s->count))&1; }
    else if (s->count==15) { out=(1+(ctpop32(s->read_data)&1))&1; }
    s->input=(s->input<<1)|(bit&1);
    if (++s->count==7 && !s->write) { s->read_data=tlf_read(s,s->input&63); }
    return out;
}
static int tlf_cs(SSIPeripheral *dev,bool high)
{
    TLF35584State *s=TLF35584(dev);
    if (!high) {
        s->count=s->input=0;
        s->frame_start=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    } else if (s->count) {
        if (s->count!=16) { tlf_spi_error(s,2); }
        else if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)-s->frame_start>1850000) { tlf_spi_error(s,8); }
        else if (ctpop32(s->input)&1) { tlf_spi_error(s,1); }
        else if (s->write) {
            tlf_write(s,(s->input>>9)&63,(s->input>>1)&255);
        }
        s->count=0;
    }
    return 0;
}
static void tlf_wdi(void *opaque,int n,int level)
{
    TLF35584State *s=opaque;
    if (!s->wdi && level && !(s->regs[0x0d]&2)) { tlf_wwd_trigger(s); }
    s->wdi=level;
}
static void tlf_wake(void *opaque,int n,int level)
{
    TLF35584State *s=opaque;
    if (!s->wake && level && ((s->regs[0x27]&7)==3 || (s->regs[0x27]&7)==4 || !(s->regs[0x27]&7))) {
        s->regs[0x1e]|=1; s->regs[0x1c]|=2;
        s->regs[0x27]=(s->regs[0x27]&~7u)|5;
        timer_del(s->wake_timer); tlf_watchdogs_config(s); tlf_outputs(s);
    }
    s->wake=level;
}
static void tlf_error_pin(void *opaque,int n,int level)
{
    TLF35584State *s=opaque;
    if (!level && s->err && (s->regs[0x0c]&8) && (s->regs[0x27]&7)==2) {
        s->regs[0x1b]|=32; s->regs[0x1d]|=8; s->regs[0x1c]|=1;
        tlf_reset_mcu(s); tlf_watchdogs_config(s);
    }
    s->err=level;
}
static void tlf_reset(DeviceState *dev)
{
    TLF35584State *s=TLF35584(dev);
    /* The MCU's reset output does not cold-reset the external supply IC. */
    s->count=s->input=0; tlf_outputs(s);
}
static void tlf_realize(SSIPeripheral *dev,Error **errp)
{
    TLF35584State *s=TLF35584(dev);
    static const uint8_t defaults[48]={
        [0]=8,[1]=6,[4]=1,[5]=8,[6]=0x9b,[7]=9,[8]=11,[9]=6,[10]=11,
        [11]=1,[12]=8,[13]=0x9b,[14]=9,[15]=11,[16]=6,[17]=11,
        [0x27]=0x39,[0x28]=1,[0x2a]=0x30,
    };
    memcpy(s->regs,defaults,sizeof(defaults));
    if (!s->watchdog_enabled) { s->regs[6]&=~8u; s->regs[13]&=~8u; }
    s->locked=true; s->err=true; s->response_good=true;
    s->wwd=timer_new_ns(QEMU_CLOCK_VIRTUAL,tlf_wwd_timeout,s);
    s->fwd=timer_new_ns(QEMU_CLOCK_VIRTUAL,tlf_fwd_timeout,s);
    s->reset_release=timer_new_ns(QEMU_CLOCK_VIRTUAL,tlf_release_reset,s);
    s->ss2=timer_new_ns(QEMU_CLOCK_VIRTUAL,tlf_safe2,s);
    s->transition=timer_new_ns(QEMU_CLOCK_VIRTUAL,tlf_transition,s);
    s->wake_timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,tlf_low_power_wake,s);
    static const char *const names[]={"int-n","reset-n","ss1","ss2","uc-enable","standby-enable","ref-enable","com-enable"};
    for (unsigned i=0;i<8;i++) { qdev_init_gpio_out_named(DEVICE(dev),&s->output[i],names[i],1); }
    qdev_init_gpio_in_named(DEVICE(dev),tlf_wdi,"wdi",1);
    qdev_init_gpio_in_named(DEVICE(dev),tlf_wake,"wake",1);
    qdev_init_gpio_in_named(DEVICE(dev),tlf_error_pin,"error",1);
    qemu_set_irq(s->output[RESET_N],1);
    tlf_outputs(s); tlf_watchdogs_config(s);
}
static void tlf_finalize(Object *obj)
{
    TLF35584State *s=TLF35584(obj);
    QEMUTimer *timers[]={s->wwd,s->fwd,s->reset_release,s->ss2,s->transition,s->wake_timer};
    for (unsigned i=0;i<ARRAY_SIZE(timers);i++) { if (timers[i]) { timer_free(timers[i]); } }
}
static const Property tlf_properties[]={
    DEFINE_PROP_BOOL("failsafe-disabled",TLF35584State,fail_safe_disabled,true),
    DEFINE_PROP_BOOL("watchdog-initially-enabled",TLF35584State,watchdog_enabled,true),
};
static const VMStateDescription tlf_vmstate={.name=TYPE_TLF35584,.unmigratable=true};
static void tlf_class_init(ObjectClass *klass,const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass); SSIPeripheralClass *sc=SSI_PERIPHERAL_CLASS(klass);
    sc->realize=tlf_realize;sc->transfer=tlf_transfer;sc->set_cs=tlf_cs;sc->cs_polarity=SSI_CS_LOW;
    dc->vmsd=&tlf_vmstate;device_class_set_props(dc,tlf_properties);
    device_class_set_legacy_reset(dc,tlf_reset);
}
static const TypeInfo tlf_type={.name=TYPE_TLF35584,.parent=TYPE_SSI_PERIPHERAL,
    .instance_size=sizeof(TLF35584State),.class_init=tlf_class_init,.instance_finalize=tlf_finalize};
static void tlf_register(void) { type_register_static(&tlf_type); }
type_init(tlf_register)
