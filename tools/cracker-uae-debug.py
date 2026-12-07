#!/usr/bin/env python3
"""Send one command to the loopback debugger and consume its complete reply.

Examples:
    python3 tools/cracker-uae-debug.py frames
    python3 tools/cracker-uae-debug.py --port 23456 mem c00000 256
    python3 tools/cracker-uae-debug.py debug status
"""
import argparse
import socket
import sys


class DebugClient:
    def __init__(self, port=23456, timeout=30):
        self.socket = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        self.stream = self.socket.makefile('rwb', buffering=0)
        try:
            greeting = self.response()
            if greeting != 'OK cracker-uae debug server ready':
                raise ValueError(f'unexpected debugger greeting: {greeting!r}')
        except Exception:
            self.close()
            raise

    def response(self):
        lines = []
        while True:
            line = self.stream.readline()
            if not line:
                raise EOFError('debugger closed the connection before the response terminator')
            line = line.rstrip(b'\r\n')
            if line == b'.':
                return b'\n'.join(lines).decode('utf-8', errors='replace')
            lines.append(line[1:] if line.startswith(b'..') else line)

    def command(self, command):
        if not command or '\r' in command or '\n' in command:
            raise ValueError('send one nonempty command line at a time')
        self.stream.write((command + '\n').encode())
        return self.response()

    def close(self):
        self.stream.close()
        self.socket.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=23456)
    parser.add_argument('--timeout', type=float, default=30)
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error('a debugger command is required')
    try:
        with DebugClient(args.port, args.timeout) as client:
            reply = client.command(' '.join(args.command))
    except (OSError, EOFError, ValueError) as error:
        print(f'debugger: {error}', file=sys.stderr)
        return 2
    print(reply)
    return 1 if reply.startswith('ERR') else 0


if __name__ == '__main__':
    sys.exit(main())
