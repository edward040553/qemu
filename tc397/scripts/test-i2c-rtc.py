#!/usr/bin/env python3
"""MCP79411 reached through real TriCore I2C packet/FIFO transfers."""
import pathlib,runpy,tempfile
Board=runpy.run_path(str(pathlib.Path(__file__).with_name('test-board.py')))['Board']
I=0xf00c0000

def test(eeprom=None, resume=False):
    args=['-drive',f'if=none,id=nv0,file={eeprom},format=raw','-global','mcp79411.drive=nv0'] if eeprom else []
    args += ['-rtc','clock=vm']
    b=Board('../build/qemu-system-tricore',extra_args=args)
    try:
        b.write(0xf00d0000,0);b.write(I,0x100)
        b.write(I+0x20,(1<<19)|(1<<20)|(1<<21))
        b.write(I+0x28,(2<<8)|(2<<12))
        b.write(I+0x18,(1<<16)|500)
        b.write(I+0x60,15);b.write(I+0x70,127);b.write(I+0x84,63)
        b.write(I+0x10,1)
        def clear():
            b.write(I+0x68,15);b.write(I+0x78,127);b.write(I+0x8c,15)
        def step(ns=100000): b.query(f'clock_step {ns}')
        def send(payload,stop=True):
            clear()
            config=(1<<19)|(1<<20)|((1<<21) if stop else 0)
            b.write(I+0x20,config);b.write(I+0x34,len(payload))
            for index in range(0,len(payload),4):
                while b.read(I+0x38)>=7: step(500000)
                part=payload[index:index+4]
                b.write(I+0x8000,int.from_bytes(part.ljust(4,b'\0'),'little'))
            for _ in range(200):
                if b.read(I+0x74)&32: break
                step()
            else: raise AssertionError('I2C send timeout')
            return not b.read(I+0x74)&16
        def write(addr,data,slave=0x6f):
            assert send(bytes([slave<<1,addr])+bytes(data)),('I2C NACK write',slave,addr)
        def read(addr,count=1,slave=0x6f):
            assert send(bytes([slave<<1,addr]),stop=False)
            assert b.read(I+0x24)&3 == 2,'repeated start must hold master bus'
            clear();b.write(I+0x20,(1<<19)|(1<<20)|(1<<21))
            b.write(I+0x34,1)
            # Deliberately follow iLLD's TPS-before-MRPS ordering.
            b.write(I+0x2c,count)
            b.write(I+0x8000,(slave<<1)|1)
            for _ in range(20):
                if b.read(I+0x74)&64: break
                if b.read(I+0x74)&16: raise AssertionError("I2C NACK address")
                step()
            else: raise AssertionError("I2C RX mode was not entered")
            data=bytearray()
            for _ in range(300):
                if b.read(I+0x74)&16: raise AssertionError('I2C NACK read')
                if b.read(I+0x38):
                    data.extend(b.read(I+0xc000).to_bytes(4,'little')[:min(4,count-len(data))])
                    b.write(I+0x8c,15)
                if len(data)==count: return bytes(data)
                step()
            raise AssertionError(('I2C receive timeout',len(data),count))
        def calendar(year,month,date,hour=23,second=58):
            def bcd(x):return x//10*16+x%10
            write(0,[0]);write(0,[bcd(second),0x59,bcd(hour),11,bcd(date),bcd(month),bcd(year)])
            write(0,[128|bcd(second)])
        # FIFO reads >32 bytes must pause the bus and resume after consumption.
        data=bytes((i*11+5)&255 for i in range(64))
        if resume:
            assert read(0x20,64)==data, "SRAM persists across process restart"
            assert read(0xf2,6,0x57)==b'ABCDEF'
            assert read(0,1)[0]&128, "oscillator state persists"
        write(0x20,data);assert read(0x20,64)==data
        assert not send(bytes([0x22,0])), 'absent slave must NACK'
        assert b.read(I+0x74)&16
        b.read(I+0xc000)
        assert b.read(I+0x64)&1, 'empty RX FIFO underflow'
        calendar(24,2,28)
        step(3000000000)
        now=read(0,7)
        assert now[1:3]==b'\0\0' and now[4]==0x29 and now[5]&31==2,now
        calendar(23,2,28)
        step(3000000000)
        now=read(0,7)
        assert now[4]==1 and now[5]&31==3,now
        # 12-hour PM rolls to 12 AM, never to hour zero in 12-hour mode.
        calendar(24,4,30)
        write(2,[0x71]);step(3000000000)
        now=read(0,7)
        assert now[2]==0x52 and now[4]==1 and now[5]&31==5,now
        write(0x0a,[3,0,0,1,1,1]);write(7,[16])
        assert b.read(0xf003c124)&128
        step(2000000000)
        assert read(0x0d)[0]&8
        assert not b.read(0xf003c124)&128,'active-low RTC alarm'
        step(1000000000);write(0x0d,[1])
        assert not read(0x0d)[0]&8
        assert b.read(0xf003c124)&128
        b.query('set_irq_in /machine/rtc power 0 0')
        assert not send(bytes([0xde,0])), 'RTC must not ACK with VCC absent'
        step(2000000000)
        b.query('set_irq_in /machine/rtc power 0 1')
        assert read(3)[0]&16,'power-failure flag'
        write(3,[11]);assert not read(3)[0]&16
        # EEPROM page writes wrap at 8-byte boundaries, unlike SRAM.
        write(0x30,range(10),0x57)
        assert not send(bytes([0xae,0x30])), 'EEPROM busy ACK polling'
        step(6000000)
        assert read(0x30,8,0x57)==bytes([8,9,2,3,4,5,6,7])
        original=read(0xf2,6,0x57)
        write(0xf2,b'ABCDEF',0x57)
        assert read(0xf2,6,0x57)==original,'protected EUI must remain locked'
        write(9,[0x55]);write(9,[0xaa]);write(0xf2,b'ABCDEF',0x57)
        step(6000000);assert read(0xf2,6,0x57)==b'ABCDEF'
        if not eeprom:
            # Real RTC alarm wakes a powered-down MCU through the PMIC wire.
            calendar(24,5,1,hour=0,second=0)
            write(0x0a,[4,0,0,1,1,1]);write(7,[16])
            P=0xf0001e00
            def power_setup():
                b.write(P,0);b.write(P+0x24,(1<<14)|9)
                b.write(P+0x48,1<<17);b.write(P+0x10,(1<<29)|(1<<24))
            def power_frame(word):
                b.write(P+0x60,(1<<28)|(14<<23)|(1<<21)|1)
                b.write(P+0x64,word);step(10000)
                assert b.read(P+0x40)&(7<<19)
                return b.read(P+0x90)&255
            def power_state(value):
                power_frame(0x5500|value)
                power_frame(0x5600|(value^0xef));step(1000000)
            power_setup();power_state(0x3a)
            assert power_frame(0x2700)&7==2
            b.command('query-status');b.events=[]
            power_state(0x3c)
            assert b.read(0xf881fe14)&(1<<24)
            step(5000000000);b.wait_event('RESET')
            power_setup()
            assert power_frame(0x2700)&7==5,'RTC alarm must wake PMIC'
            assert not b.read(0xf881fe14)&(1<<24),'wake resumes MCU boot'
            b.write(0xf00d0000,0);b.write(I,0x100)
            b.write(I+0x28,(2<<8)|(2<<12));b.write(I+0x18,(1<<16)|500)
            b.write(I+0x10,1)
            assert read(0x0d)[0]&8 and not b.read(0xf003c124)&128
            print('PASS: RTC alarm drives board PMIC wake and restores CPU supply from standby')
        b.command('system_reset')
        b.write(0xf00d0000,0);b.write(I,0x100);b.write(I+0x28,(2<<8)|(2<<12));b.write(I+0x10,1)
        assert read(0x20,64)==data,'RTC SRAM survives MCU reset'
        assert read(0xf2,6,0x57)==b'ABCDEF'
        b.write(I+0x10,0)
        b.write(0xf00d0014,1);b.write(0xf00d0018,1)
        assert b.read(0xf00d0014)&2
        assert b.read(I+0x74)==0
        print('PASS: I2C FIFO/repeated-start/NACK/underflow/reset; RTC leap/12h/alarm/power backup; SRAM/EEPROM/page/protection/EUI persistence')
    finally:b.close()

if __name__=='__main__':
    test()
    with tempfile.TemporaryDirectory(prefix='tc397-rtc-') as temp:
        image=pathlib.Path(temp)/'rtc.img'
        initial=bytearray(b'\xff'*512);initial[255]=0
        image.write_bytes(initial)
        test(image)
        test(image,resume=True)
        persisted=image.read_bytes()
        assert persisted[0xf2:0xf8]==b'ABCDEF'
        assert persisted[0x30:0x38]==bytes([8,9,2,3,4,5,6,7])
