#!/usr/bin/env python3
"""QSPI1 wire-level SD protocol and real disk-image persistence."""
import pathlib, runpy, tempfile
Board = runpy.run_path(str(pathlib.Path(__file__).with_name('test-board.py')))['Board']
Q = 0xf0001d00

def session(image=None, write=False):
    args = ['-drive', f'if=sd,id=sd0,format=raw,file={image}'] if image else []
    b = Board('../build/qemu-system-tricore', extra_args=args)
    try:
        b.write(Q, 0)
        for i in range(8): b.write(Q + 0x20 + i*4, 0)
        b.write(Q + 0x48, 1 << 25)
        b.write(Q + 0x10, (1 << 29) | (1 << 24))
        def transfer(value=0xff, bits=8, last=False):
            b.write(Q+0x60, (9 << 28) | ((bits-1) << 23) | (1 << 21) | int(last))
            b.write(Q+0x64, value)
            b.query('clock_step 100000')
            assert b.read(Q+0x40) & (7 << 19)
            return b.read(Q+0x90)
        def command(cmd, arg=0, crc=1):
            transfer()
            for v in bytes([0x40 | cmd]) + arg.to_bytes(4,'big') + bytes([crc]): transfer(v)
            for _ in range(16):
                response=transfer()
                if response != 255: return response
            raise AssertionError(('SD command timeout',cmd))
        if not image:
            assert b.read(0xf003aa24) & (1 << 7), 'empty socket detect'
            assert transfer(0xffff,16,True) == 0xffff
            print('PASS: empty SD socket returns high MISO and card-detect')
            return
        assert not b.read(0xf003aa24) & (1 << 7), 'inserted socket detect'
        assert command(0,crc=0x95) == 1
        assert command(8,0x1aa,0x87) == 1
        assert bytes(transfer() for _ in range(4)) == bytes.fromhex('000001aa')
        transfer(last=True)
        for _ in range(16):
            assert command(55) in (0,1)
            if command(41,0x40000000) == 0: break
        else: raise AssertionError('SD initialization timed out')
        transfer(last=True)
        assert command(16,512) == 0
        transfer(last=True)
        assert command(52) & 4, 'unsupported command must return SPI R1 illegal-command'
        transfer(last=True)
        def read_block(block):
            assert command(17,block*512) == 0
            for _ in range(32):
                token=transfer()
                if token == 0xfe: break
            else: raise AssertionError(('missing data token',token))
            result=bytes(transfer() for _ in range(512))
            crc=transfer()<<8 | transfer(last=True)
            # Independent CCITT calculation for the transmitted block.
            import binascii
            assert crc == binascii.crc_hqx(result,0)
            return result
        initial=bytes((i*17+3)&255 for i in range(512))
        assert read_block(3) == initial
        persisted=bytes((i*29+7)&255 for i in range(512))
        if write:
            assert command(24,4*512) == 0
            transfer()
            transfer(0xfe)
            for v in persisted: transfer(v)
            transfer(0xff); transfer(0xff)
            assert transfer() & 31 == 5
            for _ in range(16):
                if transfer() == 255: break
            transfer(last=True)
        assert read_block(4) == persisted
        # Incomplete command on CS release must not poison the next command.
        transfer(0x51); transfer(0x12,last=True)
        assert read_block(3) == initial
        b.command('eject', {'device':'sd0','force':True})
        assert b.read(0xf003aa24) & (1 << 7)
        assert transfer(0xffff,16,True) == 0xffff
        print('PASS: SD CMD0/8/55/41/16/17/24, data CRC, CS abort, image persistence and eject/card-detect')
    finally: b.close()

if __name__ == '__main__':
    session()
    with tempfile.TemporaryDirectory(prefix='tc397-sd-') as temp:
        image=pathlib.Path(temp)/'sd.img'
        with image.open('wb') as f:
            f.truncate(32*1024*1024)
            f.seek(3*512); f.write(bytes((i*17+3)&255 for i in range(512)))
        session(image,True)
        with image.open('rb') as f:
            f.seek(4*512)
            assert f.read(512) == bytes((i*29+7)&255 for i in range(512))
        session(image)
