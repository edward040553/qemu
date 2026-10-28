#!/usr/bin/env python3
"""Exercise the actual GETH model over a local TCP network backend."""
import os, pathlib, runpy, socket, struct, subprocess, time, zlib
Board = runpy.run_path(str(pathlib.Path(__file__).with_name('test-board.py')))['Board']
MAC = 0xf001d000
CH = MAC + 0x1100
OWN, FD, LD, IOC = 1 << 31, 1 << 29, 1 << 28, 1 << 30


def listener():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    s.listen(1)
    s.settimeout(10)
    return s


def network_args(server):
    return ['-netdev', f'socket,id=n0,connect=127.0.0.1:{server.getsockname()[1]}',
            '-net', 'nic,model=tc397-geth,netdev=n0,macaddr=02:00:00:00:00:01']


def exact(s, count):
    data = b''
    while len(data) < count:
        part = s.recv(count - len(data))
        assert part, 'backend disconnected'
        data += part
    return data


def recv_frame(s):
    size, = struct.unpack('!I', exact(s, 4))
    assert 14 <= size <= 9216, size
    return exact(s, size)


def send_frame(s, data):
    s.sendall(struct.pack('!I', len(data)) + data)


def memory_write(b, addr, data):
    b.query(f'write {addr:#x} {len(data)} 0x{data.hex()}')


def memory_read(b, addr, length):
    return bytes.fromhex(b.query(f'read {addr:#x} {length}')[0][2:])


def desc(b, addr, *words):
    memory_write(b, addr, struct.pack('<4I', *words))


def poll(b, addr, mask, expected, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = b.read(addr)
        if value & mask == expected:
            return value
        time.sleep(.005)
    raise AssertionError((hex(addr), hex(value), hex(mask), hex(expected)))


def board_defaults():
    b = Board('../build/qemu-system-tricore')
    try:
        assert b.command('qom-get', {'path':'/machine/soc/geth','property':'phy-address'}) == 1
        assert b.command('qom-get', {'path':'/machine/soc/cpu5','property':'core-id'}) == 6
        assert 'type=user' in b.command('human-monitor-command', {'command-line':'info network'})
    finally:
        b.close()
    b = Board('../build/qemu-system-tricore',
              extra_args=['-nic','none','-global','tc397-geth.phy-address=0'])
    try:
        assert b.command('qom-get', {'path':'/machine/soc/geth','property':'phy-address'}) == 0
        assert 'type=user' not in b.command('human-monitor-command', {'command-line':'info network'})
    finally:
        b.close()
    print('PASS: explicit TC397 board, default PHY/user network and disconnected/PHY overrides')


def timestamp_clock():
    server = listener()
    b = Board('../build/qemu-system-tricore', extra_args=network_args(server))
    wire, _ = server.accept()
    try:
        def write(off, value): b.write(MAC + off, value)
        def read(off): return b.read(MAC + off)
        write(0xb10, 7)
        write(0xb14, 900000000)
        write(0xb00, 0x227)  # digital, enable, init and latch addend
        assert read(0xb00) == 0x203
        b.query('clock_step 200000000')
        assert (read(0xb08), read(0xb0c)) == (8, 100000000)
        write(0xb10, 0)
        write(0xb14, (1 << 31) | 950000000)  # subtract 50 ms
        write(0xb00, 0x20b)
        assert read(0xb00) == 0x203
        assert (read(0xb08), read(0xb0c)) == (8, 50000000)
        write(0xb00, 0x202)  # disabled clock holds time
        b.query('clock_step 1000000000')
        assert (read(0xb08), read(0xb0c)) == (8, 50000000)
        write(0xb1c, 2)
        write(0xb10, 0xffffffff)
        write(0xb14, 900000000)
        write(0xb00, 0x207)
        b.query('clock_step 200000000')
        assert (read(0xb1c), read(0xb08), read(0xb0c)) == (3, 0, 100000000)
        assert b.read(MAC + 0xb1c, 'w') == 3
        write(0xb08, 123)  # seconds/nanoseconds are read-only
        assert read(0xb08) == 0
        write(0x1000, 1)
        assert (read(0xb00), read(0xb08), read(0xb0c), read(0xb1c)) == (0, 0, 0, 0)
        write(0xb10, 1)
        write(0xb14, 1 << 30)  # binary fraction: half a second
        write(0xb00, 5)
        b.query('clock_step 500000000')
        assert (read(0xb08), read(0xb0c)) == (2, 0)
        print('PASS: GETH timestamp clock advances, rolls over, updates, gates and resets')
    finally:
        wire.close()
        b.close()
        server.close()


def registers():
    server = listener()
    b = Board('../build/qemu-system-tricore', extra_args=network_args(server))
    wire, _ = server.accept()
    wire.settimeout(5)
    try:
        def write(off, value): b.write(MAC + off, value)
        def read(off): return b.read(MAC + off)
        def mdio(reg, data=None, phy=1):
            if data is not None: write(0x204, data)
            write(0x200, (phy << 21) | (reg << 16) | (12 if data is None else 4) | 1)
            assert read(0x200) & 1 == 0
            return read(0x204) & 0xffff
        assert read(0x2000) == 3
        assert mdio(2) == 0x001c and mdio(3) == 0xc916
        assert b.read(MAC+0x204,'w') == 0xc916
        assert b.read(MAC+0x205,'b') == 0xc9
        b.write(MAC+0x204,0x1234,'w')
        b.write(MAC+0x205,0xab,'b')
        assert read(0x204) == 0xab34, 'MDIO little-endian byte lanes'
        previous=read(0x304)
        b.write(MAC+0x305,0x55,'b')
        assert read(0x304) == (previous&~0xff00)|0x5500
        write(0x304,previous)
        # RTL8211F PHYCR1 resets with address-zero broadcast enabled.
        assert mdio(2, phy=0) == 0x001c
        assert mdio(2, phy=2) == 0xffff
        phycr1 = mdio(24)
        mdio(24, phycr1 & ~(1 << 13))
        assert mdio(2, phy=0) == 0xffff
        assert mdio(2) == 0x001c
        mdio(24, phycr1)
        assert mdio(1) & 0x24 == 0x24
        mdio(0, 0x1940)  # power down
        assert mdio(1) & 4 == 0
        mdio(0, 0x9140)  # software PHY reset self-clears
        assert mdio(0) == 0x1140
        mdio(31, 0xd08)
        mdio(17, 0x100)
        assert mdio(17) == 0x100
        mdio(31, 0)
        b.command('set_link', {'name': 'eth0', 'up': False})
        assert mdio(1) & 4 == 0
        b.command('set_link', {'name': 'eth0', 'up': True})
        assert mdio(1) & 4 == 0  # latch-low first read
        assert mdio(1) & 0x24 == 0x24
        write(0x2000, 0)
        write(0x1000, 1)
        assert read(0x1000) & 1 == 0
        write(0, 3 | (1 << 21))  # TX/RX + strip FCS
        write(8, 1)

        frame = bytes.fromhex('ffffffffffff02000000000188b5') + bytes(range(100))
        tx, rx, buf = 0x70010000, 0x70011000, 0x70012000
        memory_write(b, buf, frame)
        # Two descriptors + two buffers, delayed ownership, exact tail and wrap.
        desc(b, tx, buf, buf + 30, 30 | (20 << 16), OWN | FD | len(frame))
        desc(b, tx + 16, buf + 50, 0, (len(frame) - 50) | OWN, LD)
        write(0x1114, tx)
        write(0x112c, 1)
        write(0x1120, tx + 32)
        write(0x1134, 0xc045)
        b.write(0xf0038588, 0x400 | 10)
        write(0x1104, 1)
        assert b.read(tx + 12) & OWN == 0
        assert read(0x1160) & 4
        desc(b, tx + 16, buf + 50, 0, (len(frame) - 50) | OWN, OWN | LD)
        write(0x1120, tx + 32)
        assert recv_frame(wire) == frame
        assert read(0x1160) & 0x8001 == 0x8001
        assert b.read(0xf0038588) & (1 << 24)
        assert b.read(tx) == buf, 'normal writeback must preserve buffer addresses'
        assert read(0x1144) == tx  # wrap to beginning
        write(0x1104, 0)
        write(0x1160, 0xffff)
        b.write(0xf0038588, 0x400 | 10 | (1 << 25))
        assert read(0x1160) == 0
        assert read(0x1008) == 0

        # All four TX DMA channels emit real backend packets.
        for channel in range(4):
            off = 0x1100 + channel * 0x80
            ring = tx + 0x100 + channel * 0x100
            desc(b, ring, buf, 0, len(frame) | OWN, OWN | FD | LD | len(frame))
            write(off + 0x14, ring)
            write(off + 0x2c, 0)
            write(off + 0x20, ring + 16)
            write(off + 4, 1)
            assert recv_frame(wire) == frame
            write(off + 4, 0)

        # Hardware checksum insertion is compared with an independent oracle.
        def checksum(data):
            if len(data) & 1: data += b'\0'
            value = sum(struct.unpack('!' + 'H' * (len(data) // 2), data))
            while value >> 16: value = (value & 0xffff) + (value >> 16)
            return (~value) & 0xffff
        payload = b'GETH UDP checksum oracle payload!'
        ips = socket.inet_aton('192.0.2.1') + socket.inet_aton('192.0.2.2')
        ip = bytearray(struct.pack('!BBHHHBBH', 0x45, 0, 28 + len(payload), 1, 0, 64, 17, 0) + ips)
        udp = bytearray(struct.pack('!HHHH', 1234, 5678, 8 + len(payload), 0) + payload)
        outgoing = bytes.fromhex('ffffffffffff0200000000010800') + ip + udp
        memory_write(b, buf, outgoing)
        ring = 0x70019000
        desc(b, ring, buf, 0, len(outgoing) | OWN,
             OWN | FD | LD | (3 << 16) | len(outgoing))
        write(0x1114, ring)
        write(0x1120, ring + 16)
        write(0x1104, 1)
        ip[10:12] = struct.pack('!H', checksum(bytes(ip)))
        udp[6:8] = struct.pack('!H', checksum(ips + struct.pack('!BBH', 0, 17, len(udp)) + udp))
        assert recv_frame(wire) == bytes.fromhex('ffffffffffff0200000000010800') + ip + udp
        write(0x1104, 0)
        write(0x1160, 0xffff)
        b.write(0xf0038598, 0x400 | 11)

        # RX spans three descriptors at 48 bytes each and wraps the ring.
        write(0x111c, rx)
        write(0x1130, 2)
        write(0x1128, rx + 48)
        for i in range(3):
            desc(b, rx + i * 16, buf + 0x100 + i * 0x100, 0, 0,
                 OWN | IOC | (1 << 24))
        write(0x1108, 1 | (48 << 1))
        send_frame(wire, frame)
        poll(b, rx + 44, OWN, 0)
        result = b''.join(memory_read(b, buf + 0x100 + i * 0x100, min(48, len(frame) - i * 48)) for i in range(3))
        assert result == frame
        assert b.read(rx + 12) & FD
        assert b.read(rx + 44) & (LD | 0x7fff) == LD | len(frame)
        assert read(0x114c) == rx
        assert read(0x1160) & 0x8040 == 0x8040
        assert b.read(0xf0038598) & (1 << 24)

        # RX starvation queues a frame and resumes on the next tail write.
        send_frame(wire, frame)
        poll(b, CH + 0x60, 0x80, 0x80)
        for i in range(3):
            desc(b, rx + i * 16, buf + 0x100 + i * 0x100, 0, 0,
                 OWN | IOC | (1 << 24))
        write(0x1128, rx + 48)
        poll(b, rx + 44, OWN, 0)

        # A second RX buffer and retained IEEE FCS on DMA channel 3.
        write(0x1108, 0)
        write(0xc30, 3)
        write(0, 3)
        ring, first, second = 0x70018000, 0x70018100, 0x70018200
        desc(b, ring, first, 0, second, OWN | IOC | (3 << 24))
        write(0x129c, ring)
        write(0x12b0, 0)
        write(0x12a8, ring + 16)
        write(0x1288, 1 | (64 << 1))
        send_frame(wire, frame)
        poll(b, ring + 12, OWN, 0)
        expected = frame + struct.pack('<I', zlib.crc32(frame))
        assert memory_read(b, first, 64) + memory_read(b, second, len(expected) - 64) == expected

        # Fatal unmapped DMA address is reported, never fabricated as a packet.
        write(0x1104, 0)
        write(0x1114, 0x20000000)
        write(0x1120, 0x20000010)
        write(0x1104, 1)
        assert read(0x1160) & 0x5000 == 0x5000
        b.command('system_reset')
        assert read(0x2000) == 3 and read(0x1160) == 0
        assert read(0x1144) == 0 and mdio(2) == 0x1c
        print('PASS: GETH MDIO/RTL8211F/link, 4-channel TX, fragmented RX, ring wrap/tail/OWN, FCS, IRQ/W1C, starvation/resume, DMA fault/reset')
    finally:
        wire.close()
        server.close()
        b.close()


def nat():
    b = Board('../build/qemu-system-tricore', extra_args=[
        '-nic', 'user,model=tc397-geth,mac=02:00:00:00:00:01'])
    try:
        mac = bytes.fromhex('020000000001')
        request = b'\xff' * 6 + mac + b'\x08\x06'
        request += struct.pack('!HHBBH', 1, 0x0800, 6, 4, 1)
        request += mac + socket.inet_aton('10.0.2.15') + b'\0' * 6 + socket.inet_aton('10.0.2.2')
        tx, rx, tbuf, rbuf = 0x70010000, 0x70010100, 0x70011000, 0x70012000
        b.write(MAC + 0x2000, 0)
        b.write(MAC, 3 | (1 << 21))
        desc(b, rx, rbuf, 0, 0, OWN | IOC | (1 << 24))
        b.write(CH + 0x1c, rx)
        b.write(CH + 0x28, rx + 16)
        b.write(CH + 8, (1536 << 1) | 1)
        memory_write(b, tbuf, request)
        desc(b, tx, tbuf, 0, len(request) | OWN, OWN | FD | LD | len(request))
        b.write(CH + 0x14, tx)
        b.write(CH + 0x20, tx + 16)
        b.write(CH + 4, 1)
        poll(b, rx + 12, OWN, 0)
        response = memory_read(b, rbuf, b.read(rx + 12) & 0x7fff)
        assert response[:6] == mac and response[12:14] == b'\x08\x06'
        assert response[20:22] == b'\x00\x02'
        assert response[28:32] == socket.inet_aton('10.0.2.2')
        assert response[38:42] == socket.inet_aton('10.0.2.15')
        print('PASS: GETH exchanges ARP with the real libslirp user/NAT backend')
    finally:
        b.close()


def firmware():
    server = listener()
    args = [os.environ.get('QEMU_TEST_BINARY','../build/qemu-system-tricore'), '-M', 'KIT_A2G_TC397_5V_TFT',
            '-kernel', 'build/ethernet.elf', '-display', 'none', '-monitor', 'none',
            '-serial', 'stdio'] + network_args(server)
    proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    wire = None
    try:
        wire, _ = server.accept()
        wire.settimeout(10)
        frame = recv_frame(wire)
        assert frame == bytes(0xff if i < 6 else 0x88 if i == 12 else 0xb5 if i == 13 else i for i in range(64))
        reply = bytes(0xff if i < 6 else 0x88 if i == 12 else 0xb5 if i == 13 else i ^ 0x5a for i in range(64))
        send_frame(wire, reply)
        out, err = proc.communicate(timeout=15)
        assert proc.returncode == 0 and b'GETH CPU DMA HOST TX RX PASS' in out, (proc.returncode, out, err)
        print('PASS: real TriCore firmware performs GETH DMA TX/RX with independent host socket peer')
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.communicate()
        if wire: wire.close()
        server.close()

if __name__ == '__main__':
    board_defaults()
    timestamp_clock()
    registers()
    firmware()
    nat()
