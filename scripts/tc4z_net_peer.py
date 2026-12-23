"""Isolated VLAN 100 ARP/ICMP peer for the unchanged-firmware boot probe."""
import ipaddress
import json
import os
import socket
import struct
import threading
import time


def _env_ip(name, default):
    return ipaddress.ip_address(os.environ.get(name, default)).packed


PEER_IP = _env_ip('TC4Z_PEER_IP', '192.168.100.100')
GUEST_IP = _env_ip('TC4Z_GUEST_IP', '192.168.100.66')
PEER_VLAN = int(os.environ.get('TC4Z_VLAN', '100'))


def checksum(data):
    data += b'\0' * (len(data) % 2)
    total = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return (~total) & 0xffff


class EthernetPeer:
    MAC = bytes.fromhex('020000000064')
    IP = PEER_IP
    TARGET = GUEST_IP

    def __init__(self, sock, output):
        self.sock, self.output = sock, output
        self.sock.settimeout(0.1)
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.buffer = bytearray()
        self.peer_mac = None
        self.sequence = 0
        self.sent_echo = {}
        self.report = {'vlan': PEER_VLAN,
                       'peer_ip': str(ipaddress.ip_address(PEER_IP)),
                       'guest_ip': str(ipaddress.ip_address(GUEST_IP)),
                       'frames_from_guest': 0,
                       'arp_requests_sent': 0, 'arp_replies_from_guest': 0,
                       'echo_requests_sent': 0, 'echo_replies_from_guest': 0,
                       'rtps_packets_from_guest': 0, 'packets': []}

    def start(self):
        self.thread.start()

    def send(self, destination, ethertype, payload):
        if PEER_VLAN:
            frame = destination + self.MAC + struct.pack('!HHH', 0x8100,
                                                         PEER_VLAN, ethertype)
        else:
            frame = destination + self.MAC + struct.pack('!H', ethertype)
        frame += payload
        frame += bytes(max(0, 60 - len(frame)))
        self.sock.sendall(struct.pack('!I', len(frame)) + frame)

    def request(self):
        arp = struct.pack('!HHBBH', 1, 0x800, 6, 4, 1)
        self.send(b'\xff' * 6, 0x806,
                  arp + self.MAC + self.IP + bytes(6) + self.TARGET)
        self.report['arp_requests_sent'] += 1
        if self.peer_mac is not None:
            self.sequence += 1
            payload = b'TC4Z unchanged HEX echo ' + struct.pack('!I', self.sequence)
            echo = struct.pack('!BBHHH', 8, 0, 0, 0x5443, self.sequence) + payload
            echo = echo[:2] + struct.pack('!H', checksum(echo)) + echo[4:]
            ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(echo),
                             self.sequence, 0, 64, 1, 0, self.IP, self.TARGET)
            ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
            self.send(self.peer_mac, 0x800, ip + echo)
            self.sent_echo[self.sequence] = payload
            self.report['echo_requests_sent'] += 1

    def packet(self, frame):
        self.report['frames_from_guest'] += 1
        if len(frame) < 14:
            return
        kind = int.from_bytes(frame[12:14], 'big')
        vlan, offset = None, 14
        if kind == 0x8100 and len(frame) >= 18:
            vlan = int.from_bytes(frame[14:16], 'big') & 4095
            kind, offset = int.from_bytes(frame[16:18], 'big'), 18
        data = frame[offset:]
        entry = {'length': len(frame), 'vlan': vlan, 'ethertype': hex(kind)}
        if vlan == PEER_VLAN and kind == 0x806 and len(data) >= 28:
            operation = int.from_bytes(data[6:8], 'big')
            entry['arp_operation'] = operation
            if data[14:18] == self.TARGET:
                self.peer_mac = frame[6:12]
                if operation == 2 and data[24:28] == self.IP:
                    self.report['arp_replies_from_guest'] += 1
            if operation == 1 and data[24:28] == self.IP:
                reply = struct.pack('!HHBBH', 1, 0x800, 6, 4, 2)
                self.send(frame[6:12], 0x806,
                          reply + self.MAC + self.IP + data[8:18])
        elif vlan == PEER_VLAN and kind == 0x800 and len(data) >= 20:
            header = (data[0] & 15) * 4
            total = int.from_bytes(data[2:4], 'big')
            entry['protocol'] = data[9]
            if 20 <= header <= total <= len(data):
                payload = data[header:total]
                if data[9] == 1 and len(payload) >= 8:
                    sequence = int.from_bytes(payload[6:8], 'big')
                    if (payload[0] == 0 and payload[4:6] == b'TC' and
                            checksum(payload) == 0 and data[12:16] == self.TARGET and
                            data[16:20] == self.IP and
                            self.sent_echo.get(sequence) == payload[8:]):
                        self.report['echo_replies_from_guest'] += 1
                        self.sent_echo.pop(sequence)
                        entry['verified_echo_sequence'] = sequence
                if data[9] == 17 and len(payload) >= 8:
                    entry['udp_ports'] = list(struct.unpack('!HH', payload[:4]))
                    if payload[8:12] == b'RTPS':
                        self.report['rtps_packets_from_guest'] += 1
        if len(self.report['packets']) < 1000:
            self.report['packets'].append(entry)

    def run(self):
        next_request = time.monotonic() + 5
        try:
            while not self.stop.is_set():
                try:
                    data = self.sock.recv(65536)
                    if not data:
                        break
                    self.buffer.extend(data)
                except socket.timeout:
                    pass
                while len(self.buffer) >= 4:
                    size = struct.unpack_from('!I', self.buffer)[0]
                    if size > 65536:
                        raise ValueError('Invalid QEMU packet length')
                    if len(self.buffer) < size + 4:
                        break
                    self.packet(bytes(self.buffer[4:4 + size]))
                    del self.buffer[:4 + size]
                if time.monotonic() >= next_request:
                    self.request()
                    next_request = time.monotonic() + 2
        except (OSError, ValueError) as error:
            if not self.stop.is_set():
                self.report['peer_error'] = str(error)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=2)
        self.sock.close()
        self.output.write_text(json.dumps(self.report, indent=2))
