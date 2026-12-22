"""Exercise real TCP framing, half-closes, compact views and persisted mappings."""
import contextlib
import pathlib
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time


def receive_exact(connection, count):
    output = bytearray()
    while len(output) < count:
        chunk = connection.recv(count - len(output))
        assert chunk, "unexpected connection close"
        output.extend(chunk)
    return bytes(output)


def receive_adu(connection):
    header = receive_exact(connection, 6)
    return header + receive_exact(connection, struct.unpack(">H", header[4:6])[0])


def request(transaction, function=4, address=0, count=10, unit=1):
    return struct.pack(">HHHBBHH", transaction, 0, 6, unit, function, address, count)


@contextlib.contextmanager
def fixture(directory, mode, controlled=False):
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    process = subprocess.Popen([str(pathlib.Path(sys.argv[1]).resolve()), str(port), mode],
                               cwd=directory, stdin=subprocess.PIPE, bufsize=0,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert select.select([process.stdout], [], [], 5)[0], "listener did not start"
        assert process.stdout.readline() == b"READY\n", process.communicate(timeout=2)
        yield (port, process) if controlled else port
    finally:
        process.terminate()
        process.communicate(timeout=5)


def read(connection, function, address, count):
    connection.sendall(request(20, function, address, count))
    response = receive_adu(connection)
    assert response[:4] == struct.pack(">HH", 20, 0)
    assert response[7] == function, response
    expected_size = (count + 7) // 8 if function in (1, 2) else count * 2
    assert response[8] == expected_size and len(response) == 9 + expected_size
    return response[9:]


def exception(connection, function, address, count, code):
    connection.sendall(request(21, function, address, count))
    assert receive_adu(connection)[7:] == bytes([function | 0x80, code])


def ignored_write(connection, function, address, count, data):
    body = (struct.pack(">BHH", function, address, int.from_bytes(data, "big"))
            if function in (5, 6) else
            struct.pack(">BHHB", function, address, count, len(data)) + data)
    connection.sendall(struct.pack(">HHHB", 23, 0, len(body) + 1, 1) + body)
    assert receive_adu(connection) == struct.pack(">HHHB", 23, 0, 6, 1) + body[:5]


def half_closed(port, packet):
    with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
        connection.sendall(packet)
        connection.shutdown(socket.SHUT_WR)
        response = receive_adu(connection)
        assert connection.recv(1) == b"", "EOF must close after the final response"
        return response


def fixture_status(process):
    assert select.select([process.stdout], [], [], 3)[0], "fixture stopped responding"
    line = process.stdout.readline()
    assert line, f"fixture exited: {process.poll()}"
    return line.strip()


def control(process, command):
    process.stdin.write(command)
    process.stdin.flush()
    return fixture_status(process)


def recovered_exchange(connection):
    assert read(connection, 3, 4, 1) == b"\x12\x34"
    body = struct.pack(">BHHB", 16, 4, 3, 6) + b"\x12\x34\x56\x78\x9a\xbc"
    connection.sendall(struct.pack(">HHHB", 210, 0, len(body) + 1, 1) + body)
    assert receive_adu(connection) == struct.pack(">HHHB", 210, 0, 6, 1) + body[:5]


def wait_for_write(journal, count):
    deadline = time.monotonic() + 3
    while len(journal.read_text().splitlines()) < count:
        assert time.monotonic() < deadline, "write never reached the real consumer"
        time.sleep(0.01)


def connect_recovered(port):
    deadline = time.monotonic() + 7
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=3)
        except ConnectionRefusedError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)


# Minimal scripted ubusd peer, framing the real libubus client. No response is
# synthesized inside the node: a withheld greeting/header/request really stalls.
def attr(kind, payload):
    return struct.pack(">I", kind << 24 | len(payload) + 4) + payload + bytes(-len(payload) % 4)


def field(kind, name, value):
    key = struct.pack(">H", len(name)) + name + b"\0"
    return attr(kind | 0x80, key + bytes(-len(key) % 4) + value)


def frame(kind, seq, peer, payload=b""):
    return struct.pack(">BBHI", 0, kind, seq, peer) + attr(0, payload)


def bus_request(bus, kind, peer, match=b""):
    version, actual, seq, target, size = struct.unpack(">BBHII", receive_exact(bus, 12))
    assert (version, actual, target) == (0, kind, peer)
    assert 4 <= size <= 65536
    assert match in receive_exact(bus, size - 4)
    return seq


def reply(bus, seq, peer, data=b"", status=0):
    result = frame(2, seq, peer, data) if data else b""
    bus.sendall(result + frame(1, seq, peer, attr(1, struct.pack(">I", status))))


def subscribe(bus, freeze=False):
    bus.sendall(frame(0, 0, 1100))
    seq = bus_request(bus, 6, 0)
    reply(bus, seq, 0, attr(3, struct.pack(">I", 1200)))
    for pattern in (b"network.interface", b"config.change", b"ubus.object.*", b"edgenode.uplink"):
        seq = bus_request(bus, 5, 1, pattern + b"\0")
        if freeze and pattern == b"edgenode.uplink":
            return
        reply(bus, seq, 1)


def lookup(bus):
    return bus_request(bus, 4, 0, b"network.interface.testlan\0")


def send_status(bus, device=b"lo", freeze=False):
    reply(bus, lookup(bus), 0, attr(3, struct.pack(">I", 1300)))
    seq = bus_request(bus, 5, 1300, b"status\0")
    if not freeze:
        status = (field(7, b"up", b"\1") + field(3, b"device", device + b"\0")
                  + field(3, b"l3_device", b"lo\0"))
        reply(bus, seq, 1300, attr(7, status))


def event(name, data=b""):
    return frame(5, 1, 0, attr(3, struct.pack(">I", 1200)) + attr(4, name + b"\0")
                 + attr(10, b"\1") + attr(7, data))


def accept_bus(listener):
    bus, _ = listener.accept()
    bus.settimeout(3)
    return bus


def expect_closed(port):
    try:
        connection = socket.create_connection(("127.0.0.1", port), timeout=1)
    except ConnectionRefusedError:
        return
    connection.close()
    raise AssertionError("gateway accepted a connection without a validated binding")


def check_bus(directory, fault):
    directory.mkdir()
    (directory / "network").write_text(
        "config interface 'testlan'\n option device 'lo'\n option proto 'static'\n")
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(directory / "watch.sock"))
        listener.listen()
        listener.settimeout(4)
        with fixture(directory, "watch", controlled=True) as (port, process):
            with accept_bus(listener) as bus:
                if fault != "greeting":
                    subscribe(bus, freeze=fault == "registration")
                if fault == "lookup":
                    lookup(bus)
                elif fault == "status":
                    send_status(bus, freeze=True)
                elif fault in ("partial", "restart"):
                    send_status(bus)
                    assert fixture_status(process).startswith(b"BOUND ")
                    with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                        assert read(connection, 3, 4, 1) == b"\x12\x34"
                    if fault == "partial":
                        bus.sendall(event(b"network.interface")[:1])
                    else:
                        bus.shutdown(socket.SHUT_RDWR)
                if fault != "restart":
                    assert control(process, b"H") == b"ALIVE"
                assert fixture_status(process) == b"LOST"
                expect_closed(port)
            with accept_bus(listener) as bus:
                subscribe(bus)
                assert fixture_status(process) == b"UPLINK"
                # Registration can beat netifd after a restart. The object
                # add and config events must both drive fresh lookups.
                reply(bus, lookup(bus), 0, status=4)
                invalid, count = fixture_status(process).split()
                assert invalid == b"INVALID"
                expect_closed(port)
                bus.sendall(event(b"ubus.object.add", field(3, b"path", b"network.interface.testlan\0")))
                send_status(bus, device=b"old")
                invalid, changed = fixture_status(process).split()
                assert invalid == b"INVALID" and int(changed) > int(count)
                expect_closed(port)
                bus.sendall(event(b"config.change"))
                send_status(bus)
                assert fixture_status(process).startswith(b"BOUND ")
                with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                    assert read(connection, 3, 4, 1) == b"\x12\x34"
                bus.sendall(event(b"edgenode.uplink"))
                assert fixture_status(process) == b"UPLINK"
                bus.sendall(event(b"network.interface"))
                lookup(bus)
                assert control(process, b"Q") == b"STOP"
                assert process.wait(timeout=1) == 0, "shutdown waited on a stalled lookup"


pathlib.Path("build").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix="edge-gateway-", dir="build") as temporary:
    directory = pathlib.Path(temporary).resolve()
    # The same map survives process restarts, disable/delete/empty configurations,
    # rejected saves and an explicitly persisted permutation.
    for mode, sorted_view in [("normal", False), ("normal", False),
                              ("derived-failure", False), ("disabled", False), ("deleted", False), ("empty", False),
                              ("save-failure", False), ("sorted", True), ("normal", True)]:
        with fixture(directory, mode) as port:
            empty = mode in {"disabled", "deleted", "empty"}
            native = (struct.pack(">QdIH", 0xffffffffffffffff, 1.5, 0x12345678, 0x1234)
                      if sorted_view else
                      struct.pack(">QHId", 0xffffffffffffffff, 0x1234, 0x12345678, 1.5))
            native += struct.pack(">d", 0.0 if mode == "derived-failure" else 3.0)
            flags = b"\x01\x00" if mode == "derived-failure" else b"\x03\x00"
            with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                packet = request(7)
                # Retain every fragment, then pipeline later frames before reading.
                for byte in packet:
                    connection.sendall(bytes([byte]))
                connection.sendall(request(8, function=3) + request(9, function=0x7f))
                response = receive_adu(connection)
                assert response[:9] == struct.pack(">HHHBBB", 7, 0, 23, 1, 4, 20)
                assert response[9:] == (b"\x00" * 20 if empty else native[:20])
                assert receive_adu(connection)[7] == 3
                assert receive_adu(connection)[7:] == b"\xff\x01"
                if empty:
                    assert read(connection, 3, 0, 125) == b"\x00" * 250
                    assert read(connection, 2, 0, 2000) == b"\x00" * 250
                    assert read(connection, 4, 0, 60) == b"\x00" * 120
                else:
                    assert read(connection, 3, 0, 19) == native + b"\x00" * 8
                    assert read(connection, 3, 2, 16) == native[4:] + b"\x00" * 6
                    assert read(connection, 2, 0, 10) == flags
                    assert read(connection, 2, 1, 10) == bytes([flags[0] >> 1, 0])
                    assert read(connection, 1, 0, 10) == flags
                    assert read(connection, 4, 0, 19) == native + b"\x00" * 8
                # All fixture points are source-read-only: writes acknowledge
                # normally without replacing actual samples or filling holes.
                ignored_write(connection, 5, 0, 1, b"\x00\x00")
                ignored_write(connection, 6, 4, 1, b"\xab\xcd")
                ignored_write(connection, 15, 0, 10, b"\x00\x00")
                ignored_write(connection, 16, 0, 3, b"\x00" * 6)
                ignored_write(connection, 6, 11, 1, b"\xff\xff")
                ignored_write(connection, 5, 1, 1, b"\x00\x00")
                ignored_write(connection, 16, 11, 4, b"\x7f\xf8" + b"\x00" * 6)
                ignored_write(connection, 6, 65535, 1, b"\x12\x34")
                assert read(connection, 3, 0, 19) == (b"\x00" * 38 if empty else native + b"\x00" * 8)
                assert read(connection, 2, 0, 10) == (b"\x00\x00" if empty else flags)
                for function in (1, 2, 3, 4):
                    bits = function in (1, 2)
                    assert read(connection, function, 65535, 1) == b"\x00" * (1 if bits else 2)
                    assert read(connection, function, 65411, 125) == b"\x00" * (16 if bits else 250)
                    exception(connection, function, 65535, 2, 2)
                    exception(connection, function, 0, 0, 3)
                    exception(connection, function, 0, 2001 if bits else 126, 3)
                    # Well-framed ADU with the wrong PDU length is exception 03.
                    connection.sendall(struct.pack(">HHHBBH", 22, 0, 4, 1, function, 0))
                    assert receive_adu(connection)[7:] == bytes([function | 0x80, 3])
                # An idle client does not block another connection.
                with socket.create_connection(("127.0.0.1", port), timeout=3) as other:
                    assert read(other, 3, 65535, 1) == b"\x00\x00"
            with socket.create_connection(("127.0.0.1", port), timeout=3) as malformed:
                malformed.sendall(struct.pack(">HHH", 1, 0, 65535))
                assert malformed.recv(1) == b""
    with fixture(directory, "unit247") as port:
        for function in (1, 2, 3, 4, 5, 6, 15, 16, 0x7f):
            body = (struct.pack(">BHHB", function, 0, 1, 1 if function == 15 else 2)
                    + (b"\x00" if function == 15 else b"\x00\x01")
                    if function in (15, 16) else
                    struct.pack(">BHH", function, 0, 1 if function not in (5, 6) else 0))
            with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                connection.sendall(struct.pack(">HHHB", 123, 0, len(body) + 1, 247) + body)
                response = receive_adu(connection)
                assert response[:4] == struct.pack(">HH", 123, 0) and response[6] == 247
            for wrong in (0, 1, 246, 248, 255):
                with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                    connection.sendall(struct.pack(">HHHB", 124, 0, len(body) + 1, wrong) + body)
                    assert connection.recv(1) == b""
    half_close_directory = directory / "half-close"
    half_close_directory.mkdir()
    with fixture(half_close_directory, "writable") as port:
        # FIN means no more requests, not loss of the peer's receive side.
        for function in (1, 2, 3, 4):
            size = 1 if function in (1, 2) else 2
            assert half_closed(port, request(200, function, 65535, 1)) == (
                struct.pack(">HHHBBB", 200, 0, size + 3, 1, function, size)
                + b"\x00" * size)
        assert half_closed(port, request(201, 0x7f))[7:] == b"\xff\x01"

        # Writable requests must wait for asynchronous completion even after FIN.
        # FC16 spans two real targets: finishing only the first is not success.
        for function, address, value, data in (
                (5, 0, 0, b""),
                (6, 4, 0xabcd, b""),
                (15, 0, 1, b"\x00"),
                (16, 4, 3, b"\x12\x34\x56\x78\x9a\xbc")):
            body = struct.pack(">BHH", function, address, value)
            if data:
                body += bytes([len(data)]) + data
            packet = struct.pack(">HHHB", 202, 0, len(body) + 1, 1) + body
            assert half_closed(port, packet) == struct.pack(">HHHB", 202, 0, 6, 1) + body[:5]

        # Buffered complete ADUs preceding EOF still run in order.
        with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
            connection.sendall(request(203, 3, 65535, 1) + request(204, 6, 4, 42))
            connection.shutdown(socket.SHUT_WR)
            assert receive_adu(connection) == struct.pack(">HHHBBB", 203, 0, 5, 1, 3, 2) + b"\x00\x00"
            assert receive_adu(connection) == request(204, 6, 4, 42)
            assert connection.recv(1) == b""
        assert (half_close_directory / "writes.log").read_text().splitlines() == [
            "flag 0", "short 43981", "flag 0", "short 4660",
            f"wide {0x56789abc}", "short 42"]

        # EOF without a full ADU must close, not execute or keep an EOF watcher spinning.
        for size in (0, 3, 7, 11):
            with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                connection.sendall(request(205, 6, 4, 99)[:size])
                connection.shutdown(socket.SHUT_WR)
                assert connection.recv(1) == b""
        assert half_closed(port, request(206, 3, 65535, 1))[9:] == b"\x00\x00"
        assert (half_close_directory / "writes.log").read_text().splitlines()[-1] == "short 42"
    # Reuse a persisted map with a second physical address for each of two
    # writable identities. Even a valid target before a conflict must not run.
    with fixture(half_close_directory, "duplicate") as port:
        with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
            assert read(connection, 3, 4, 3) == struct.pack(">HI", 0x1234, 0x12345678)
            exception(connection, 5, 0, 0xff00, 4)
            exception(connection, 6, 6, 4, 4)
            for function, start, count, data in (
                    (15, 0, 2, b"\x03"),
                    (16, 4, 3, struct.pack(">HI", 42, 0x00030004))):
                body = struct.pack(">BHHB", function, start, count, len(data)) + data
                connection.sendall(struct.pack(">HHHB", 207, 0, len(body) + 1, 1) + body)
                assert receive_adu(connection)[7:] == bytes([function | 0x80, 4])
            assert (half_close_directory / "writes.log").read_bytes() == b""
            packet = request(208, 6, 4, 42)
            connection.sendall(packet)
            assert receive_adu(connection) == packet
            assert (half_close_directory / "writes.log").read_text() == "short 42\n"
    # A real per-process FD limit exercises accept's EMFILE path. Inject the
    # system-wide exhaustion/buffer errors once in the fixture, not production.
    # The original queued connection survives all resource-pressure retries.
    for mode in ("recover-emfile", "recover-enfile", "recover-enobufs", "recover-einval"):
        recovery_directory = directory / mode
        recovery_directory.mkdir()
        with fixture(recovery_directory, mode, controlled=True) as (port, process):
            with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
                connection.sendall(request(209, 3, 4, 1))
                assert fixture_status(process) == b"ACCEPT_FAILED"
                if mode == "recover-emfile":
                    connection.settimeout(0.35)
                    try:
                        connection.recv(1)
                    except socket.timeout:
                        pass
                    else:
                        raise AssertionError("FD exhaustion must not close the queued connection")
                    # Replacing the map during the paused listener must neither
                    # cancel recovery nor bind a second listener to the same port.
                    assert control(process, b"P") == b"REPLACED"
                    released = control(process, b"R").split()
                    assert released[0] == b"RELEASED"
                    assert 1 <= int(released[1]) <= 6, "accept retried in a hot loop"
                    connection.settimeout(3)
                if mode == "recover-einval":
                    # An unusable listener is recreated; its queued peer may
                    # reset, but subsequent actual requests must work unaided.
                    try:
                        connection.recv(1)
                    except ConnectionResetError:
                        pass
                else:
                    assert receive_adu(connection) == (
                        struct.pack(">HHHBBB", 209, 0, 5, 1, 3, 2) + b"\x12\x34")
                    recovered_exchange(connection)
                    if mode == "recover-emfile":
                        # A second accept failure while an asynchronous command
                        # owns a slot must not cancel or replay that command.
                        assert control(process, b"I") == b"ARMED"
                        packet = request(212, 6, 4, 99)
                        connection.sendall(packet)
                        wait_for_write(recovery_directory / "writes.log", 3)
                        with socket.create_connection(("127.0.0.1", port), timeout=3) as queued:
                            queued.sendall(request(213, 3, 4, 1))
                            assert fixture_status(process) == b"ACCEPT_FAILED"
                            assert receive_adu(connection) == packet
                            assert receive_adu(queued) == (
                                struct.pack(">HHHBBB", 213, 0, 5, 1, 3, 2) + b"\x12\x34")
            with connect_recovered(port) as connection:
                recovered_exchange(connection)
            expected = ["short 4660", f"wide {0x56789abc}"]
            expected_writes = (expected if mode == "recover-einval" else
                               expected + ["short 99"] + expected if mode == "recover-emfile" else
                               expected * 2)
            assert (recovery_directory / "writes.log").read_text().splitlines() == expected_writes

    # Disabling/freeing while a retry is armed must cancel it permanently.
    # Keep the loop alive beyond its due time, then explicitly rebind and use
    # the same port so stale watchers cannot hide behind process termination.
    closed_directory = directory / "recover-close"
    closed_directory.mkdir()
    with fixture(closed_directory, "recover-emfile", controlled=True) as (port, process):
        with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
            connection.sendall(request(211))
            assert fixture_status(process) == b"ACCEPT_FAILED"
            assert control(process, b"C") == b"CLOSED"
            assert control(process, b"R").startswith(b"RELEASED ")
        time.sleep(0.4)
        assert process.poll() is None, "closing a recovering gateway crashed the loop"
        try:
            unexpected = socket.create_connection(("127.0.0.1", port), timeout=1)
        except ConnectionRefusedError:
            pass
        else:
            unexpected.close()
            raise AssertionError("closed gateway silently resumed listening")
        assert control(process, b"B") == b"BOUND"
        with socket.create_connection(("127.0.0.1", port), timeout=3) as connection:
            recovered_exchange(connection)
        assert (closed_directory / "writes.log").read_text().splitlines() == [
            "short 4660", f"wide {0x56789abc}"]


    # Use a short pathname even when the build root exceeds sun_path.
    with tempfile.TemporaryDirectory(prefix="edge-watch-", dir="/tmp") as root:
        for fault in ("greeting", "registration", "lookup", "status", "partial", "restart"):
            check_bus(pathlib.Path(root) / fault, fault)

    # A corrupt persisted table must not produce a fabricated usable mapping.
    with (directory / "network.map").open("ab") as mapping:
        mapping.write(b"corrupt\n")
    failed = subprocess.run([str(pathlib.Path(sys.argv[1]).resolve()), "1502", "normal"],
                            cwd=directory, capture_output=True, timeout=3)
    assert failed.returncode == 3 and failed.stdout == b""
