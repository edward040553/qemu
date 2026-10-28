/* MCP79411 RTC, SRAM and EEPROM. Microchip DS20002266K.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bcd.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "system/block-backend.h"
#include "system/system.h"
#include "qemu/bswap.h"
#include "net/net.h"
#define TYPE_MCP79411 "mcp79411"
OBJECT_DECLARE_SIMPLE_TYPE(MCP79411State,MCP79411)
struct MCP79411State {
    I2CSlave parent_obj;
    uint8_t regs[96], ee[256], ee_pending[256];
    bool ee_changed[256];
    uint8_t ptr, ee_ptr, key_stage, weekday_offset;
    bool address_byte, ee_space, ee_dirty, main_power, battery, rtc_dirty;
    int64_t epoch, last_ns, busy_until;
    MACAddr eui;
    BlockBackend *blk;
    QEMUTimer *tick, *square;
    qemu_irq mfp;
};
static void rtc_persist(MCP79411State *s)
{
    if (s->blk && s->rtc_dirty) {
        uint8_t image[512] = {0};
        memcpy(image,s->ee,256); memcpy(image+256,"MCP1",4);
        memcpy(image+260,s->regs,96);
        stq_le_p(image+356,s->epoch); stq_le_p(image+364,time(NULL));
        image[372]=s->weekday_offset;
        if (blk_pwrite(s->blk,0,sizeof(image),image,0)<0) {
            qemu_log_mask(LOG_GUEST_ERROR,"MCP79411 NVRAM state write failed\n");
        }
    }
    s->rtc_dirty=false;
}
static bool rtc_running(MCP79411State *s)
{
    return (s->regs[0]&128) && (s->main_power || (s->battery && (s->regs[3]&8)));
}
static unsigned rtc_hour(uint8_t value)
{
    return value&64 ? from_bcd(value&31)%12 + ((value&32)?12:0) : from_bcd(value&63);
}
static void rtc_capture(MCP79411State *s)
{
    time_t epoch=s->epoch;
    struct tm tm;
    gmtime_r(&epoch,&tm);
    s->regs[0]=(s->regs[0]&128)|to_bcd(tm.tm_sec);
    s->regs[1]=to_bcd(tm.tm_min);
    s->regs[2]=s->regs[2]&64 ? 64 | (tm.tm_hour>=12?32:0) |
                  to_bcd(tm.tm_hour%12?tm.tm_hour%12:12) : to_bcd(tm.tm_hour);
    s->regs[3]=(s->regs[3]&24) | (rtc_running(s)?32:0) |
               ((tm.tm_wday+s->weekday_offset)%7+1);
    s->regs[4]=to_bcd(tm.tm_mday);
    s->regs[5]=to_bcd(tm.tm_mon+1) | ((tm.tm_year%4==0)?32:0);
    s->regs[6]=to_bcd(tm.tm_year%100);
    s->regs[0x0c]=(s->regs[0x0c]&~64u)|(s->regs[2]&64);
    s->regs[0x13]=(s->regs[0x13]&~64u)|(s->regs[2]&64);
    s->regs[0x14]=(s->regs[0x14]&127)|(s->regs[0x0d]&128);
}
static bool rtc_alarm_match(MCP79411State *s,unsigned base)
{
    unsigned mask=(s->regs[base+3]>>4)&7;
    bool match[6]={
        (s->regs[base]&127)==(s->regs[0]&127),
        (s->regs[base+1]&127)==s->regs[1],
        rtc_hour(s->regs[base+2])==rtc_hour(s->regs[2]),
        (s->regs[base+3]&7)==(s->regs[3]&7),
        (s->regs[base+4]&63)==s->regs[4],
        (s->regs[base+5]&31)==(s->regs[5]&31),
    };
    if (mask<5) { return match[mask]; }
    if (mask!=7) { return false; }
    for (unsigned i=0;i<6;i++) { if (!match[i]) { return false; } }
    return true;
}
static void rtc_alarm(MCP79411State *s)
{
    if (!rtc_running(s)) { return; }
    if ((s->regs[7]&16) && rtc_alarm_match(s,0x0a)) { s->regs[0x0d]|=8; }
    if ((s->regs[7]&32) && rtc_alarm_match(s,0x11)) { s->regs[0x14]|=8; }
}
static void rtc_output(MCP79411State *s)
{
    unsigned control=s->regs[7], alarms=(control>>4)&3;
    bool level=true;
    if ((control&64) && s->main_power) {
        static const unsigned frequencies[]={1,4096,8192,32768};
        unsigned hz=control&4?64:frequencies[control&3];
        int64_t ns=qemu_clock_get_ns(rtc_clock);
        level=rtc_running(s) ? ((ns/(NANOSECONDS_PER_SECOND/(2*hz)))&1) : true;
    } else if (alarms) {
        bool a=s->regs[0x0d]&8, b=s->regs[0x14]&8;
        bool polarity=s->regs[0x0d]&128;
        bool active=alarms==1?a:alarms==2?b:polarity?(a||b):(a&&b);
        level=polarity?active:!active;
    } else if (s->main_power) { level=control&128; }
    qemu_set_irq(s->mfp,level);
}
static void rtc_sync(MCP79411State *s)
{
    int64_t now=qemu_clock_get_ns(rtc_clock);
    if (rtc_running(s)) {
        int64_t seconds=(now-s->last_ns)/NANOSECONDS_PER_SECOND;
        for (int64_t i=0;i<seconds;i++) {
            s->epoch++; rtc_capture(s); rtc_alarm(s); s->rtc_dirty=true;
        }
        s->last_ns+=seconds*NANOSECONDS_PER_SECOND;
    } else { s->last_ns=now; rtc_capture(s); }
    rtc_output(s);
}
static void rtc_schedule(MCP79411State *s)
{
    timer_del(s->tick); timer_del(s->square);
    if (rtc_running(s)) {
        timer_mod(s->tick,s->last_ns+NANOSECONDS_PER_SECOND);
        if ((s->regs[7]&64) && s->main_power) {
            static const unsigned frequencies[]={1,4096,8192,32768};
            unsigned hz=s->regs[7]&4?64:frequencies[s->regs[7]&3];
            int64_t half=NANOSECONDS_PER_SECOND/(2*hz);
            int64_t now=qemu_clock_get_ns(rtc_clock);
            timer_mod(s->square,(now/half+1)*half);
        }
    }
}
static void rtc_tick(void *opaque)
{
    MCP79411State *s=opaque; rtc_sync(s); rtc_schedule(s); rtc_persist(s);
}
static bool rtc_match(I2CSlave *dev,uint8_t address,bool broadcast,I2CNodeList *list)
{
    MCP79411State *s=MCP79411(dev);
    if (broadcast || (address!=0x6f && address!=0x57)) { return false; }
    I2CNode *node=g_new0(I2CNode,1); node->elt=dev;
    QLIST_INSERT_HEAD(list,node,next); s->ee_space=address==0x57;
    return true;
}
static int rtc_event(I2CSlave *dev,enum i2c_event event)
{
    MCP79411State *s=MCP79411(dev);
    rtc_sync(s);
    if (event==I2C_START_SEND || event==I2C_START_RECV) {
        if (!s->main_power || (s->ee_space &&
            qemu_clock_get_ns(rtc_clock)<s->busy_until)) { return 1; }
        if (event==I2C_START_SEND) { s->address_byte=true; }
    } else if (event==I2C_FINISH && s->ee_dirty) {
        for (unsigned i=0;i<256;i++) {
            if (s->ee_changed[i]) { s->ee[i]=s->ee_pending[i]; }
        }
        s->rtc_dirty=true;
        memset(s->ee_changed,0,sizeof(s->ee_changed));
        s->ee_dirty=false; s->key_stage=0;
        s->busy_until=qemu_clock_get_ns(rtc_clock)+5000000;
    }
    if (event==I2C_FINISH) { rtc_persist(s); }
    return 0;
}
static uint8_t rtc_receive(I2CSlave *dev)
{
    MCP79411State *s=MCP79411(dev);
    uint8_t result;
    rtc_sync(s);
    if (s->ee_space) {
        result=s->ee[s->ee_ptr];
        s->ee_ptr=s->ee_ptr<128?(s->ee_ptr+1)&127:s->ee_ptr==255?255:0xf0|((s->ee_ptr+1)&7);
    } else {
        result=s->ptr==9?0:s->regs[s->ptr];
        if (++s->ptr==96) { s->ptr=0; }
    }
    return result;
}
static void rtc_set_calendar(MCP79411State *s)
{
    struct tm tm={0};
    tm.tm_sec=from_bcd(s->regs[0]&127); tm.tm_min=from_bcd(s->regs[1]&127);
    tm.tm_hour=rtc_hour(s->regs[2]); tm.tm_mday=MAX(from_bcd(s->regs[4]&63),1);
    tm.tm_mon=MAX(from_bcd(s->regs[5]&31),1)-1;
    tm.tm_year=100+from_bcd(s->regs[6]);
    s->epoch=mktimegm(&tm);
    time_t epoch=s->epoch;
    gmtime_r(&epoch,&tm);
    s->weekday_offset=((s->regs[3]&7)+6-tm.tm_wday)%7;
    s->last_ns=qemu_clock_get_ns(rtc_clock);
    rtc_capture(s);
}
static int rtc_send(I2CSlave *dev,uint8_t data)
{
    MCP79411State *s=MCP79411(dev);
    if (s->address_byte) {
        s->address_byte=false;
        if (s->ee_space) {
            if (data>=128 && data!=255 && (data<0xf0 || data>0xf7)) { return 1; }
            s->ee_ptr=data;
        } else {
            if (data>=96) { return 1; }
            s->ptr=data;
        }
        return 0;
    }
    if (s->ee_space) {
        unsigned addr=s->ee_ptr;
        unsigned protect=(s->ee[255]>>2)&3;
        unsigned start=protect==1?96:protect==2?64:protect==3?0:128;
        bool allowed=addr==255 || (addr<start) || (addr>=0xf0 && addr<=0xf7 && s->key_stage==2);
        if (allowed) {
            s->ee_pending[addr]=addr==255?data&12:data;
            s->ee_changed[addr]=true; s->ee_dirty=true;
        }
        if (addr!=255) { s->ee_ptr=(addr&~7u)|((addr+1)&7); }
        return 0;
    }
    rtc_sync(s);
    s->rtc_dirty=true;
    unsigned addr=s->ptr;
    static const uint8_t masks[7]={255,127,127,31,63,31,255};
    if (addr<=6) {
        if (addr==3) { data=(data&15)|(s->regs[3]&data&16); }
        s->regs[addr]=data&masks[addr];
        rtc_set_calendar(s);
    } else if (addr==9) {
        s->key_stage=(data==0x55 && s->key_stage==0)?1:(data==0xaa && s->key_stage==1)?2:0;
    } else if (addr==0x0d || addr==0x14) {
        s->regs[addr]=data&~8u;
        if (addr==0x14) { s->regs[addr]=(s->regs[addr]&127)|(s->regs[0x0d]&128); }
        rtc_alarm(s);
    } else if (addr>=0x18 && addr<=0x1f) {
        /* Power-failure timestamps are read-only. */
    } else {
        s->regs[addr]=data;
        if (addr==8 && data) { qemu_log_mask(LOG_UNIMP,"MCP79411 oscillator trim pending\n"); }
        rtc_alarm(s);
    }
    if (++s->ptr==96) { s->ptr=0; }
    rtc_capture(s); rtc_output(s); rtc_schedule(s);
    return 0;
}
static void rtc_power(void *opaque,int n,int level)
{
    MCP79411State *s=opaque;
    rtc_sync(s);
    if (s->main_power!=!!level) {
        unsigned base=level?0x1c:0x18;
        s->regs[base]=s->regs[1]; s->regs[base+1]=s->regs[2];
        s->regs[base+2]=s->regs[4];
        s->regs[base+3]=(s->regs[5]&31)|((s->regs[3]&7)<<5);
        s->main_power=level;
        s->rtc_dirty=true;
        if (!level) { s->regs[3]|=16; }
        if (!level && !(s->battery && (s->regs[3]&8))) {
            memset(s->regs+32,0,64); s->regs[0]&=127;
        }
    }
    rtc_capture(s); rtc_output(s); rtc_schedule(s); rtc_persist(s);
}
static void rtc_reset(DeviceState *dev)
{
    MCP79411State *s=MCP79411(dev);
    /* MCU warm reset leaves battery-backed time and memory intact. */
    s->address_byte=false; rtc_sync(s); rtc_schedule(s);
}
static void rtc_realize(DeviceState *dev,Error **errp)
{
    MCP79411State *s=MCP79411(dev);
    s->main_power=true;
    s->epoch=946684800;
    s->weekday_offset=1;
    s->regs[7]=128;
    s->regs[0x0d]=s->regs[0x14]=1;
    s->regs[0x0e]=s->regs[0x15]=1;
    s->regs[0x0f]=s->regs[0x16]=1;
    rtc_capture(s);
    memset(s->ee,255,sizeof(s->ee)); s->ee[255]=0;
    memcpy(s->ee+0xf2,s->eui.a,6);
    if (s->blk) {
        int64_t length=blk_getlength(s->blk);
        if (length!=512) {
            error_setg(errp,"MCP79411 EEPROM image needs 256 bytes of data in a 512-byte sector");
            return;
        }
        if (blk_set_perm(s->blk,BLK_PERM_CONSISTENT_READ|BLK_PERM_WRITE,BLK_PERM_ALL,errp)<0) { return; }
        uint8_t image[512];
        if (blk_pread(s->blk,0,512,image,0)<0) { error_setg(errp,"Cannot read MCP79411 NVRAM image"); return; }
        memcpy(s->ee,image,256);
        int64_t epoch=ldq_le_p(image+356);
        if (!memcmp(image+256,"MCP1",4) && epoch>=946684800LL && epoch<13569465600LL) {
            memcpy(s->regs,image+260,96); s->epoch=epoch;
            s->weekday_offset=image[372]%7;
            if (rtc_clock!=QEMU_CLOCK_VIRTUAL && rtc_running(s)) {
                int64_t delta=MAX(0,time(NULL)-(int64_t)ldq_le_p(image+364));
                s->epoch+=delta;
            }
            rtc_capture(s);
        }
    }
    s->last_ns=qemu_clock_get_ns(rtc_clock);
    s->tick=timer_new_ns(rtc_clock,rtc_tick,s);
    s->square=timer_new_ns(rtc_clock,rtc_tick,s);
    qdev_init_gpio_out_named(dev,&s->mfp,"mfp",1);
    qdev_init_gpio_in_named(dev,rtc_power,"power",1);
    rtc_output(s); rtc_schedule(s);
}
static void rtc_finalize(Object *obj)
{
    MCP79411State *s=MCP79411(obj);
    if (s->tick) { timer_free(s->tick); }
    if (s->square) { timer_free(s->square); }
}
static const Property rtc_properties[]={
    DEFINE_PROP_MACADDR("eui48",MCP79411State,eui),
    DEFINE_PROP_DRIVE("drive",MCP79411State,blk),
    DEFINE_PROP_BOOL("battery-present",MCP79411State,battery,true),
};
static const VMStateDescription rtc_vmstate={.name=TYPE_MCP79411,.unmigratable=true};
static void rtc_class_init(ObjectClass *klass,const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass); I2CSlaveClass *ic=I2C_SLAVE_CLASS(klass);
    ic->match_and_add=rtc_match; ic->event=rtc_event; ic->send=rtc_send; ic->recv=rtc_receive;
    dc->realize=rtc_realize; dc->vmsd=&rtc_vmstate;
    device_class_set_props(dc,rtc_properties); device_class_set_legacy_reset(dc,rtc_reset);
}
static const TypeInfo rtc_type={.name=TYPE_MCP79411,.parent=TYPE_I2C_SLAVE,
    .instance_size=sizeof(MCP79411State),.class_init=rtc_class_init,.instance_finalize=rtc_finalize};
static void rtc_register(void) { type_register_static(&rtc_type); }
type_init(rtc_register)
