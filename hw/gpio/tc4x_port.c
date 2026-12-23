#include "qemu/osdep.h"
#include "hw/gpio/tc4x_port.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
/* Port layouts differ between TC2x and TC3x.  The first block keeps the
 * legacy semantics used by the existing tests; every other block (P00..P40
 * live at 0xF003A000 + n*0x100 on TC3xx) is plain storage so that CP
 * firmware configuring e.g. P02_IOCR0 (0xF003A210) neither faults nor
 * shadows the neighbouring modules. */
static uint64_t port_read(void *o, hwaddr a, unsigned s) { TC4xKitPortState *p=o; if(a>=0x100)return p->regs[a>>2]; switch(a){case 0:return p->in;case 4:return p->out_latch;case 8:return p->dir;case 0xc:return p->pdisc;case 0x10:return p->palt;default:return 0;} }
static void port_write(void *o, hwaddr a, uint64_t v, unsigned s) { TC4xKitPortState *p=o; if(a>=0x100){p->regs[a>>2]=v;return;} if(a==4)p->out_latch=v; else if(a==8)p->dir=v; else if(a==0xc)p->pdisc=v; else if(a==0x10)p->palt=v; else return; for(unsigned i=0;i<16;i++) if(p->dir&BIT(i)) qemu_set_irq(p->out[i], !!(p->out_latch&BIT(i))); }
static const MemoryRegionOps ops={.read=port_read,.write=port_write,.endianness=DEVICE_LITTLE_ENDIAN,.valid.min_access_size=4,.valid.max_access_size=4};
static void port_init(Object *o){TC4xKitPortState*p=TC4X_KIT_PORT(o);memory_region_init_io(&p->iomem,o,&ops,p,"tc4x-kit-port",0x1000);sysbus_init_mmio(SYS_BUS_DEVICE(o),&p->iomem);for(unsigned i=0;i<16;i++)sysbus_init_irq(SYS_BUS_DEVICE(o),&p->out[i]);}
static int port_post_load(void *o,int v){TC4xKitPortState*p=o;for(unsigned i=0;i<16;i++)if(p->dir&BIT(i))qemu_set_irq(p->out[i],!!(p->out_latch&BIT(i)));return 0;}
static const VMStateDescription vmstate_tc4x_port={.name="tc4x-kit-port",.version_id=1,.minimum_version_id=1,.post_load=port_post_load,.fields=(const VMStateField[]){VMSTATE_UINT32(in,TC4xKitPortState),VMSTATE_UINT32(out_latch,TC4xKitPortState),VMSTATE_UINT32(dir,TC4xKitPortState),VMSTATE_UINT32(pdisc,TC4xKitPortState),VMSTATE_UINT32(palt,TC4xKitPortState),VMSTATE_UINT32_ARRAY(regs,TC4xKitPortState,0x1000/4),VMSTATE_END_OF_LIST()}};
static void port_class_init(ObjectClass *k,const void*d){DEVICE_CLASS(k)->vmsd=&vmstate_tc4x_port;}
static const TypeInfo ti={.name=TYPE_TC4X_KIT_PORT,.parent=TYPE_SYS_BUS_DEVICE,.instance_size=sizeof(TC4xKitPortState),.instance_init=port_init,.class_init=port_class_init};
static void port_register_types(void) { type_register_static(&ti); }
type_init(port_register_types)
