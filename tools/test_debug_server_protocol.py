#!/usr/bin/env python3
"""Exercise the client against deliberately fragmented debugger wire replies."""
from pathlib import Path
import runpy
import socket
import threading
import time
import unittest

DebugClient = runpy.run_path(str(Path(__file__).with_name('cracker-uae-debug.py')))['DebugClient']


class ProtocolTest(unittest.TestCase):
    def server(self, handler):
        listener = socket.socket()
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        listener.settimeout(3)
        errors = []

        def serve():
            try:
                with listener:
                    connection, _ = listener.accept()
                    with connection:
                        connection.settimeout(3)
                        handler(connection)
            except BaseException as error:
                errors.append(error)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        return listener.getsockname()[1], thread, errors

    def test_fragmented_greeting_long_dot_stuffed_reply_and_error(self):
        expected = 'OK dump\n.literal dot\n.\n' + 'x' * 32768

        def handler(connection):
            connection.sendall(b'OK cracker-uae debug server ready\n')
            time.sleep(.01)
            connection.sendall(b'.')
            time.sleep(.01)
            connection.sendall(b'\n')
            with connection.makefile('rb') as commands:
                self.assertEqual(commands.readline(), b'dump\n')
                wire = ('OK dump\n..literal dot\n..\n' + 'x' * 32768 + '\n.\n').encode()
                for offset in range(0, len(wire), 17):
                    connection.sendall(wire[offset:offset + 17])
                self.assertEqual(commands.readline(), b'invalid\n')
                connection.sendall(b'ERR invalid command\n.\n')
                self.assertEqual(commands.readline(), b'ping\n')
                connection.sendall(b'PONG\n.\n')

        port, thread, errors = self.server(handler)
        with DebugClient(port, timeout=3) as client:
            self.assertEqual(client.command('dump'), expected)
            self.assertEqual(client.command('invalid'), 'ERR invalid command')
            with self.assertRaises(ValueError):
                client.command('ping\nquit')
            self.assertEqual(client.command('ping'), 'PONG')
        thread.join(3)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, [])

    def test_truncated_greeting_is_an_error(self):
        port, thread, errors = self.server(lambda connection: connection.sendall(
            b'OK cracker-uae debug server ready\n'))
        with self.assertRaises(EOFError):
            DebugClient(port, timeout=3)
        thread.join(3)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, [])


if __name__ == '__main__':
    unittest.main()
