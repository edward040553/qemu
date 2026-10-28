#!/usr/bin/env python3
"""Render an image by executing the actual TriCore demo, then inspect pixels."""
import pathlib
import runpy
import socket
import struct
import time

Board = runpy.run_path(str(pathlib.Path(__file__).with_name("test-board.py")))["Board"]
root = pathlib.Path(__file__).resolve().parent.parent
serial = root / "build/tft-demo-serial.log"
serial.write_text("")
board = Board(str(root / "../build/qemu-system-tricore"),
              root / "build/tft-demo.elf", qtest=False, serial_file=serial,
              extra_args=["-vnc", "127.0.0.1:0,to=99"])
try:
    deadline = time.monotonic() + 45
    while "TFT DEMO READY" not in serial.read_text():
        assert board.proc.poll() is None, "QEMU terminated before drawing"
        if time.monotonic() > deadline:
            raise TimeoutError("CPU demo did not finish within 45 seconds")
        time.sleep(0.1)
    board.command("stop")
    output = root / "build/tft-demo.ppm"
    board.command("screendump", {"filename": str(output)})
    with output.open("rb") as stream:
        assert stream.readline().strip() == b"P6"
        dimensions = stream.readline()
        while dimensions.startswith(b"#"):
            dimensions = stream.readline()
        assert dimensions.split() == [b"320", b"240"]
        assert stream.readline().strip() == b"255"
        pixels = stream.read()
    expected = [(255, 0, 0), (255, 166, 0), (255, 255, 0), (0, 255, 0),
                (0, 255, 255), (0, 0, 255), (132, 0, 255), (255, 0, 255),
                (255, 255, 255), (132, 130, 132)]
    for x, color in enumerate(expected):
        for y in (0, 120, 239):
            offset = (y * 320 + x * 32 + 16) * 3
            assert tuple(pixels[offset:offset + 3]) == color, (x, y, color)
    print("PASS: actual TriCore CPU painted 320x240 TFT through QSPI/CPLD")
    print(output)
    endpoint = board.command("query-vnc")
    assert endpoint["enabled"] and endpoint["host"] == "127.0.0.1", endpoint

    def receive(sock, count):
        data = bytearray()
        while len(data) < count:
            chunk = sock.recv(count - len(data))
            assert chunk, "VNC disconnected"
            data += chunk
        return bytes(data)

    with socket.create_connection(("127.0.0.1", int(endpoint["service"])),
                                  timeout=5) as vnc:
        assert receive(vnc, 12) == b"RFB 003.008\n"
        vnc.sendall(b"RFB 003.008\n")
        types = receive(vnc, receive(vnc, 1)[0])
        assert 1 in types
        vnc.sendall(b"\x01")
        assert receive(vnc, 4) == b"\x00" * 4
        vnc.sendall(b"\x01")
        init = receive(vnc, 24)
        assert struct.unpack("!HH", init[:4]) == (320, 240)
        receive(vnc, struct.unpack("!I", init[20:24])[0])
        vnc.sendall(b"\x00\x00\x00\x00" +
                    struct.pack("!BBBBHHHBBBxxx", 32, 24, 0, 1,
                                255, 255, 255, 16, 8, 0))
        vnc.sendall(struct.pack("!BBHi", 2, 0, 1, 0))  # Raw encoding.
        vnc.sendall(struct.pack("!BBHHHH", 3, 0, 0, 0, 320, 240))
        update = receive(vnc, 4)
        assert update[0] == 0
        count = struct.unpack("!H", update[2:4])[0]
        assert count > 0
        validated = False
        for _ in range(count):
            x, y, width, height, encoding = struct.unpack("!HHHHi", receive(vnc, 12))
            assert encoding == 0
            data = receive(vnc, width * height * 4)
            if x == 0 and y == 0:
                assert data[:3] == b"\x00\x00\xff"  # RFB padding byte unspecified.
                validated = True
        assert validated
    print("PASS: localhost VNC handshake, geometry and live framebuffer pixels")
finally:
    board.close()
