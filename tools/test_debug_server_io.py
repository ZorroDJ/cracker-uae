#!/usr/bin/env python3
"""Live regression for emulation-thread TCP I/O (fresh running instance).

Start fs-uae with --debug_server=1, then run this script. It tests hardware
reads and input both while running and while stopped, without modifying RAM.
"""
import argparse
import re
import socket
import time


class Client:
    def __init__(self, port):
        self.socket = socket.create_connection(('127.0.0.1', port), timeout=30)
        self.stream = self.socket.makefile('rwb', buffering=0)
        assert self.response().startswith('OK cracker-uae debug server ready')

    def response(self):
        result = []
        while True:
            line = self.stream.readline()
            assert line, 'connection closed before response terminator'
            line = line.rstrip(b'\r\n')
            if line == b'.':
                return b'\n'.join(result).decode()
            result.append(line[1:] if line.startswith(b'..') else line)

    def command(self, text, error=False):
        self.stream.write((text + '\n').encode())
        result = self.response()
        assert result.startswith('ERR' if error else 'OK'), (text, result)
        return result

    def halted(self):
        return self.command('debug status').startswith('OK debug halted ')

    def frames(self):
        return int(self.command('frames').split()[-1])

    def pc(self):
        return int(re.search(r'PC=([0-9A-Fa-f]+)', self.command('regs'))[1], 16)

    def memory(self, address, length):
        reply = self.command(f'mem {address:x} {length}')
        header, *lines = reply.splitlines()
        count = min(256, length)
        assert header == f'OK mem {address:08X} {count}', header
        data = bytes.fromhex(' '.join(line.split(':', 1)[1] for line in lines))
        assert len(data) == count
        return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=23456)
    args = parser.parse_args()
    c = Client(args.port)
    assert not c.halted(), 'use a fresh running instance'
    c.command('debug r')
    assert c.halted()
    stopped_pc = c.pc()
    stopped_frame = c.frames()
    try:
        for port, bit, register in [(0, 0x40, 0xDFF00A), (1, 0x80, 0xDFF00C)]:
            c.command('unhold')
            assert c.memory(0xBFE001, 1)[0] & bit
            c.command(f'joy {port} fire0')
            assert not c.memory(0xBFE001, 1)[0] & bit
            c.command(f'joy {port} fire0 0')
            assert c.memory(0xBFE001, 1)[0] & bit
            c.command(f'joy {port} up')
            assert int.from_bytes(c.memory(register, 2), 'big') & 0x100
            c.command('hold')
            assert int.from_bytes(c.memory(register, 2), 'big') & 0x100
            c.command('unhold')
            assert not int.from_bytes(c.memory(register, 2), 'big') & 0x100
            assert c.halted() and c.pc() == stopped_pc
        c.command('key KEY_SPACE')
        c.command('key KEY_SPACE 0')
        assert c.halted() and c.pc() == stopped_pc and c.frames() == stopped_frame
        print('PASS: both joystick ports, FIRE/CIA, UP/JOYDAT, keys, hold/unhold; stop preserved', flush=True)

        for malformed in ['key KEY_NOT_REAL', 'key SPC_WARP', 'key KEY_A 2',
                          'key KEY_SPACE junk', 'joy 2 fire0', 'joy 1 up 2',
                          'joy 1 up junk', 'joy 1 up 1 extra', 'joy 1 unknown',
                          'hold extra', 'unhold extra', 'mem -1 2',
                          'mem ffffffff 2', 'mem 0 0', 'mem 0 1 extra', 'regs extra']:
            c.command(malformed, error=True)
            assert c.halted() and c.pc() == stopped_pc
        assert c.memory(0, 256) == c.memory(0, 300)
        print('PASS: malformed commands return ERR, memory cap retained, stop preserved', flush=True)
    finally:
        c.command('unhold')
        c.command('key KEY_SPACE 0')
        c.command('debug g')

    before = c.frames()
    for _ in range(40):
        c.memory(0xDFF004, 4)  # Beam registers: must run on the emulation thread.
        c.memory(0xBFE001, 1)
        c.pc()
        assert not c.halted()
    after = c.frames()
    assert after > before, (before, after)
    print(f'PASS: 120 running observations without a stop or stalled frames ({before} -> {after})', flush=True)
    c.stream.close()
    c.socket.close()


if __name__ == '__main__':
    main()
