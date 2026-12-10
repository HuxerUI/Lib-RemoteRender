"""Exercise the preview runner over a cross-process Unix socket or Windows named pipe."""

import array
import mmap
import os
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
from collections import deque
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path

if sys.platform == "win32":
    import _winapi
    import ctypes


HELLO = 1
OPEN = 2
CLOSE = 3
CLOSED = 4
VIEWPORT = 5
REQUEST_FRAME = 7
FRAME = 8
CHUNK = 9
ACCEPTED = 10
INPUT = 11
INPUT_RESULT = 12
TEXT = 14
TEXT_EDIT = 15
TEXT_RESULT = 16
FRAME_REJECTED = 17
ERROR = 18

PNG = 0
RGBA = 1
DRAWING = 2
STREAM = 0
SHARED = 1


@dataclass
class Frame:
    id: int
    revision: int
    dimensions: tuple
    format: int
    transfer: int
    data: bytes | None
    patch: tuple | None
    attachment: int | bytes | None


class WindowsPipe:
    def __init__(self):
        self.address = "\\\\.\\pipe\\huxerui-render-" + secrets.token_hex(16)
        self.handle = _winapi.CreateNamedPipe(
            self.address, _winapi.PIPE_ACCESS_DUPLEX | _winapi.FILE_FLAG_OVERLAPPED,
            _winapi.PIPE_WAIT,
            1, 65536, 65536, 0, _winapi.NULL,
        )
        self.timeout = 15

    def close(self):
        if self.handle is not None:
            _winapi.CloseHandle(self.handle)
            self.handle = None

    def settimeout(self, timeout):
        self.timeout = timeout

    def finish(self, operation, pending=True):
        if pending and _winapi.WaitForSingleObject(operation.event, int(self.timeout * 1000)) == _winapi.WAIT_TIMEOUT:
            operation.cancel()
            operation.GetOverlappedResult(True)
            raise TimeoutError("No preview pipe data before deadline")
        count, error = operation.GetOverlappedResult(True)
        if error:
            raise ctypes.WinError(error)
        return count

    def accept(self):
        self.finish(_winapi.ConnectNamedPipe(self.handle, overlapped=True))

    def recv(self, count):
        operation, error = _winapi.ReadFile(self.handle, count, True)
        self.finish(operation, error == _winapi.ERROR_IO_PENDING)
        return operation.getbuffer()

    def sendall(self, payload):
        while payload:
            operation, error = _winapi.WriteFile(self.handle, payload, True)
            count = self.finish(operation, error == _winapi.ERROR_IO_PENDING)
            assert count > 0
            payload = payload[count:]


@contextmanager
def map_shared(attachment, size):
    if isinstance(attachment, int):
        with mmap.mmap(attachment, size, access=mmap.ACCESS_READ) as mapping:
            yield mapping
        return

    name = "Local\\huxerui-render-frame-" + attachment.hex()
    handle = _winapi.OpenFileMapping(_winapi.FILE_MAP_READ, False, name)
    try:
        address = _winapi.MapViewOfFile(handle, _winapi.FILE_MAP_READ, 0, 0, size)
        try:
            with memoryview((ctypes.c_ubyte * size).from_address(address)).cast("B") as mapping:
                yield mapping
        finally:
            _winapi.UnmapViewOfFile(address)
    finally:
        _winapi.CloseHandle(handle)


def close_attachment(attachment):
    if isinstance(attachment, int):
        os.close(attachment)


def read_exactly(sock, length):
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise AssertionError("Preview closed before the complete message")
        data.extend(chunk)
    return bytes(data)


def read_packet(sock):
    if isinstance(sock, WindowsPipe):
        length, = struct.unpack("<I", read_exactly(sock, 4))
        assert 12 <= length <= 1024 * 1024
        packet = read_exactly(sock, length)
        attachment = None
        if packet.startswith(b"\0\0\0\0"):
            assert len(packet) >= 32
            attachment, packet = packet[4:20], packet[20:]
        kind, session = struct.unpack_from("<IQ", packet)
        assert attachment is None or kind == FRAME
        return kind, session, packet[12:], attachment

    handles = array.array("i")
    header, ancillary, flags, _ = sock.recvmsg(4, socket.CMSG_SPACE(handles.itemsize))
    if not header:
        raise AssertionError("Preview closed before the complete packet")
    for level, kind, data in ancillary:
        assert (level, kind) == (socket.SOL_SOCKET, socket.SCM_RIGHTS)
        handles.frombytes(data[:len(data) - len(data) % handles.itemsize])
    assert not (flags & socket.MSG_CTRUNC) and len(handles) <= 1
    length, = struct.unpack("<I", header + read_exactly(sock, 4 - len(header)))
    assert 12 <= length <= 1024 * 1024
    packet = read_exactly(sock, length)
    kind, session = struct.unpack_from("<IQ", packet)
    assert not handles or kind == FRAME
    return kind, session, packet[12:], handles[0] if handles else None


def send_packet(sock, kind, session=0, payload=b""):
    packet = struct.pack("<IQ", kind, session) + payload
    sock.sendall(struct.pack("<I", len(packet)) + packet)


def wire_bytes(data):
    return struct.pack("<I", len(data)) + data


def viewport(width, height, scale=1):
    return struct.pack("<fff", width, height, scale)


def open_session(sock, session, entry_id, frame_format, *, live=False, damage=False, text_input=True):
    options = viewport(320, 240) + struct.pack("<?I???", False, frame_format, live, text_input, damage)
    send_packet(sock, OPEN, session, wire_bytes(entry_id) + options)


def read_message(sock, session, expected, deferred):
    while True:
        kind, received_session, body, descriptor = read_packet(sock)
        assert received_session == session, (kind, received_session, session)
        if kind == expected:
            return body, descriptor
        assert kind in (INPUT_RESULT, TEXT), (kind, expected, body[:80])
        deferred.append((kind, body))


def read_frame(sock, session, *, baseline=None, deferred=None, reject_shared=False, acknowledge=True):
    if deferred is None:
        deferred = deque()
    header, descriptor = read_message(sock, session, FRAME, deferred)
    info_format = "<QQfffIIII"
    frame_id, revision, width, height, scale, pixel_width, pixel_height, kind, transfer = struct.unpack_from(
        info_format, header)
    index = struct.calcsize(info_format)
    patch = None
    if header[index]:
        patch = struct.unpack_from("<QIIII", header, index + 1)
        index += struct.calcsize("<QIIII")
    size, = struct.unpack_from("<I", header, index + 1)

    frame = Frame(frame_id, revision, (width, height, scale, pixel_width, pixel_height), kind, transfer,
                  None, patch, descriptor)
    try:
        if transfer == SHARED:
            assert descriptor is not None and kind == RGBA and patch is None
            assert size == pixel_width * pixel_height * 4
            with map_shared(descriptor, size) as mapping:
                frame.data = bytes(mapping[:])
            if reject_shared:
                send_packet(sock, FRAME_REJECTED, session, struct.pack("<Q", frame_id))
                return frame
        else:
            assert descriptor is None
            buffer = bytearray()
            while len(buffer) < size:
                chunk, handle = read_message(sock, session, CHUNK, deferred)
                assert handle is None
                chunk_id, length = struct.unpack_from("<QI", chunk)
                assert chunk_id == frame_id and len(chunk) == 12 + length
                buffer.extend(chunk[12:])
            assert len(buffer) == size
            if patch:
                assert baseline and baseline.id == patch[0]
                _, x, y, w, h = patch
                assert size == w * h * 4
                pixels = bytearray(baseline.data)
                for row in range(h):
                    target = ((y + row) * pixel_width + x) * 4
                    source = row * w * 4
                    pixels[target:target + w * 4] = buffer[source:source + w * 4]
                buffer = pixels
            frame.data = bytes(buffer)

        if acknowledge:
            send_packet(sock, ACCEPTED, session, struct.pack("<Q", frame_id))
        return frame
    finally:
        if descriptor is not None and (acknowledge or reject_shared):
            close_attachment(descriptor)
            frame.attachment = None


def make_pointer(sequence, revision, phase, pressed, *, y=130):
    return struct.pack("<QQIIqffIII????", sequence, revision, 0, phase, 7, 80, y,
                       0, 1, pressed, False, False, False, False)


def click(sock, session, revision, sequence=1, *, y=130):
    send_packet(sock, INPUT, session, make_pointer(sequence, revision, 0, 1, y=y))
    send_packet(sock, INPUT, session, make_pointer(sequence + 1, revision, 1, 0, y=y))


def verify_ime(sock, session):
    open_session(sock, session, b"controls", PNG)
    before = read_frame(sock, session)
    click(sock, session, before.revision, y=185)
    needle = "你好".encode()
    editor = 0
    pointer_acks = set()
    while not editor or len(pointer_acks) < 2:
        kind, received_session, packet, descriptor = read_packet(sock)
        assert received_session == session and descriptor is None
        if kind == TEXT and packet[0] == 1:
            editor, = struct.unpack_from("<Q", packet, 29)
        elif kind == INPUT_RESULT:
            pointer_acks.add(struct.unpack_from("<Q", packet)[0])

    updates = deque()
    for sequence, operation, text in ((3, 2, b"ni"), (4, 3, needle)):
        edit = struct.pack("<QQI", sequence, editor, 1)
        edit += struct.pack("<II??", operation, 0, False, False) + wire_bytes(text)
        edit += struct.pack("<qqI", 0, 0, 0)
        send_packet(sock, TEXT_EDIT, session, edit)
        packet, descriptor = read_message(sock, session, TEXT_RESULT, updates)
        assert descriptor is None
        assert struct.unpack("<QQII", packet)[:3] == (sequence, editor, 0)

    send_packet(sock, REQUEST_FRAME, session)
    after = read_frame(sock, session, deferred=updates)
    assert after.data != before.data
    assert any(kind == TEXT and needle in packet for kind, packet in updates)


def verify_socket(sock):
    open_session(sock, 1, b"controls", RGBA, damage=True)
    initial = read_frame(sock, 1)
    assert initial.format == RGBA and initial.transfer == STREAM
    assert initial.dimensions == (320, 240, 1, 320, 240)
    assert len(initial.data) == 320 * 240 * 4

    send_packet(sock, REQUEST_FRAME, 1)
    unchanged = read_frame(sock, 1, baseline=initial)
    assert unchanged.patch == (initial.id, 0, 0, 0, 0) and unchanged.data == initial.data

    click(sock, 1, initial.revision)
    send_packet(sock, REQUEST_FRAME, 1)
    changed = read_frame(sock, 1, baseline=unchanged)
    assert changed.patch and changed.patch[3] > 0 and changed.patch[4] > 0
    assert changed.data != unchanged.data

    send_packet(sock, VIEWPORT, 1, viewport(160, 100, 2))
    resized = read_frame(sock, 1)
    assert resized.revision > initial.revision and resized.dimensions == (160, 100, 2, 320, 200)
    send_packet(sock, INPUT, 1, make_pointer(3, initial.revision, 0, 1))
    packet, _ = read_message(sock, 1, INPUT_RESULT, deque())
    assert struct.unpack_from("<Q??", packet) == (3, False, False)
    send_packet(sock, CLOSE, 1)
    assert read_packet(sock) == (CLOSED, 1, b"", None)

    open_session(sock, 2, b"drawing", DRAWING)
    drawing = read_frame(sock, 2)
    assert drawing.format == DRAWING and len(drawing.data) > 4

    open_session(sock, 3, b"controls", DRAWING)
    fallback = read_frame(sock, 3)
    assert fallback.format == RGBA and fallback.transfer == STREAM and len(fallback.data) == len(initial.data)

    open_session(sock, 4, b"missing", PNG)
    assert read_packet(sock)[:2] == (ERROR, 4)
    assert read_packet(sock) == (CLOSED, 4, b"", None)

    verify_ime(sock, 5)


def verify_shared(sock):
    open_session(sock, 1, b"controls", RGBA, damage=True, text_input=False)
    initial = read_frame(sock, 1, acknowledge=False)
    assert initial.transfer == SHARED and initial.attachment is not None
    try:
        with map_shared(initial.attachment, len(initial.data)) as first_mapping:
            click(sock, 1, initial.revision)
            send_packet(sock, REQUEST_FRAME, 1)
            for _ in range(2):
                read_message(sock, 1, INPUT_RESULT, deque())
            sock.settimeout(0.15)
            try:
                assert first_mapping[:] == initial.data
                try:
                    read_packet(sock)
                except TimeoutError:
                    pass
                else:
                    raise AssertionError("Shared slot was reused before acknowledgment")
            finally:
                sock.settimeout(15)
            send_packet(sock, ACCEPTED, 1, struct.pack("<Q", initial.id))
            changed = read_frame(sock, 1)
            assert changed.transfer == SHARED and changed.data != initial.data
            assert first_mapping[:] == changed.data
    finally:
        close_attachment(initial.attachment)

    send_packet(sock, REQUEST_FRAME, 1)
    rejected = read_frame(sock, 1, reject_shared=True)
    recovered = read_frame(sock, 1)
    assert recovered.id == rejected.id and recovered.transfer == STREAM and recovered.patch is None
    assert recovered.data == rejected.data

    click(sock, 1, recovered.revision, sequence=3)
    send_packet(sock, REQUEST_FRAME, 1)
    patched = read_frame(sock, 1, baseline=recovered)
    assert patched.transfer == STREAM and patched.patch and patched.data != recovered.data

    open_session(sock, 2, b"drawing", DRAWING)
    assert read_frame(sock, 2).format == DRAWING
    open_session(sock, 3, b"controls", DRAWING)
    fallback = read_frame(sock, 3)
    assert fallback.format == RGBA and fallback.transfer == SHARED


def exercise_live_connection(sock, shared):
    sock.settimeout(15)
    send_packet(sock, HELLO, payload=struct.pack("<I?", 2, shared))
    assert read_packet(sock) == (HELLO, 0, struct.pack("<I?", 2, True), None)
    if shared:
        verify_shared(sock)
    else:
        verify_socket(sock)


def check_live_runner(executable, directory, shared):
    if sys.platform == "win32":
        pipe = WindowsPipe()
        try:
            with subprocess.Popen([executable, "--render-connect", pipe.address]) as process:
                try:
                    pipe.accept()
                    exercise_live_connection(pipe, shared)
                    pipe.close()
                    assert process.wait(timeout=15) == 0
                finally:
                    if process.poll() is None:
                        process.kill()
        finally:
            pipe.close()
        return

    path = str(directory / "render.sock")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(path)
        listener.listen(1)
        listener.settimeout(15)
        process = subprocess.Popen([executable, "--render-connect", path])
        try:
            sock, _ = listener.accept()
            with sock:
                exercise_live_connection(sock, shared)

            assert process.wait(timeout=15) == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=15)
            os.unlink(path)


def main():
    executable = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="huxerui-preview-") as temp:
        directory = Path(temp)
        output = directory / "preview-截图.png"
        subprocess.run([
            executable, "--render-output", str(output), "--render-entry", "controls",
            "--render-size", "320x240", "--render-scale", "2",
        ], check=True, timeout=15)
        png = output.read_bytes()
        assert png[:8] == b"\x89PNG\r\n\x1a\n"
        assert struct.unpack_from(">II", png, 16) == (640, 480)
        check_live_runner(executable, directory, shared=False)
        check_live_runner(executable, directory, shared=True)


if __name__ == "__main__":
    main()
