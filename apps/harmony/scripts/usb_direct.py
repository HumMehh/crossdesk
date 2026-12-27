#!/usr/bin/env python3
"""USB direct helper for a HarmonyOS tablet on a macOS/Linux computer.

CrossDesk keeps media on UDP and rejects direct connections from loopback. This
helper makes the tablet's hdc tunnel look like an ordinary LAN connection:

  * forwards the tablet's direct WebSocket to a small proxy, which dials the
    desktop from the desktop's own LAN address (so its address checks pass);
  * relays the two fixed UDP media ports through one hdc TCP reverse-forward
    (the tablet runs the other half of the relay).

Start CrossDesk with a pinned host media port before running this helper:

    MINIRTC_DIRECT_UDP_PORT_RANGE=48611 /Applications/CrossDesk.app/Contents/MacOS/CrossDesk

Then run:

    python3 apps/harmony/scripts/usb_direct.py

The tablet's USB debugging must be enabled. Press Ctrl+C to remove the forwards.
"""
import argparse
import errno
import os
import re
import select
import selectors
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import threading

DEFAULT_HDC = "/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/toolchains/hdc"
SIGNAL_DEVICE_PORT = 52888
SIGNAL_PROXY_PORT = 52889
VIEWER_UDP_PORT = 48610  # tablet MiniRTC -> computer relay
HOST_UDP_PORT = 48611    # computer MiniRTC (tablet relay -> tablet MiniRTC)
TUNNEL_PORT = 48612
MAX_DATAGRAM = 65536


def find_hdc(explicit):
    if explicit:
        return explicit
    if os.path.isfile(DEFAULT_HDC) and os.access(DEFAULT_HDC, os.X_OK):
        return DEFAULT_HDC
    found = shutil.which("hdc")
    if found:
        return found
    raise SystemExit("hdc not found; pass --hdc /path/to/hdc")


def hdc(hdc_path, serial, *args):
    command = [hdc_path]
    if serial:
        command += ["-t", serial]
    command += list(args)
    return subprocess.run(command, capture_output=True, text=True)


def pick_serial(hdc_path, explicit):
    if explicit:
        return explicit
    result = hdc(hdc_path, None, "list", "targets")
    devices = [line.split()[0] for line in result.stdout.splitlines()
               if line.strip() and not line.startswith("[")]
    devices = [device for device in devices if device != "Empty"]
    if not devices:
        raise SystemExit("No hdc device connected; connect the tablet and enable USB debugging")
    if len(devices) > 1:
        raise SystemExit("Multiple hdc devices found; pass --serial")
    return devices[0]


def forward_present(hdc_path, serial, device_port, host_port):
    result = hdc(hdc_path, serial, "fport", "ls")
    needle = f"tcp:{device_port} tcp:{host_port}"
    return any(needle in line for line in result.stdout.splitlines())


def add_forward(hdc_path, serial, device_port, host_port):
    if forward_present(hdc_path, serial, device_port, host_port):
        print(f"reverse tcp:{device_port} -> tcp:{host_port} already present")
        return
    result = hdc(hdc_path, serial, "rport", f"tcp:{device_port}", f"tcp:{host_port}")
    output = (result.stdout + result.stderr).strip()
    if "OK" not in output:
        raise SystemExit(f"failed to add reverse tcp:{device_port}: {output}")


def remove_forward(hdc_path, serial, device_port, host_port):
    if not forward_present(hdc_path, serial, device_port, host_port):
        return
    hdc(hdc_path, serial, "fport", "rm", f"tcp:{device_port}", f"tcp:{host_port}")


def default_ip():
    try:
        output = subprocess.run(["route", "-n", "get", "default"],
                                capture_output=True, text=True).stdout
        interface = re.search(r"interface:\s*(\S+)", output).group(1)
        output = subprocess.run(["ifconfig", interface],
                                capture_output=True, text=True).stdout
        return re.search(r"inet\s+(\d+\.\d+\.\d+\.\d+)", output).group(1)
    except Exception:
        pass
    try:
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect(("8.8.8.8", 80))
        address = probe.getsockname()[0]
        probe.close()
        return address
    except Exception:
        raise SystemExit("cannot determine the computer's LAN address; pass --host-ip")


def compile_relay():
    source = os.path.join(os.path.dirname(os.path.abspath(__file__)), "usb_relay.c")
    binary = os.path.join(tempfile.gettempdir(), "crossdesk-usb-relay")
    compiler = shutil.which("clang") or "/usr/bin/clang"
    try:
        if (not os.path.isfile(binary) or
                os.path.getmtime(binary) < os.path.getmtime(source)):
            subprocess.run([compiler, "-O2", "-o", binary, source], check=True)
        return binary
    except Exception as error:
        print(f"native media relay unavailable ({error}); using Python relay")
        return None


def desktop_listening(host, port):
    try:
        with socket.create_connection((host, port), 1.5):
            return True
    except OSError:
        return False


class Proxy:
    """Accept the hdc WebSocket hop and dial the desktop from its LAN address."""

    def __init__(self, desktop_ip, desktop_port):
        self.desktop_ip = desktop_ip
        self.desktop_port = desktop_port
        self.server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", SIGNAL_PROXY_PORT))
        self.server.listen(4)
        self.stopping = False

    def run(self):
        while not self.stopping:
            try:
                client, _ = self.server.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(client,), daemon=True).start()

    def handle(self, client):
        backend = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            # Binding the source to the desktop's own address makes the direct
            # connection pass CrossDesk's same-LAN address checks.
            backend.bind((self.desktop_ip, 0))
            backend.connect((self.desktop_ip, self.desktop_port))
        except OSError as error:
            print(f"desktop dial failed: {error}")
            client.close()
            backend.close()
            return
        print(f"signal proxy connected {backend.getsockname()} -> "
              f"{backend.getpeername()}")
        sockets = [client, backend]
        try:
            while True:
                readable, _, _ = select.select(sockets, [], [], 30)
                if not readable:
                    continue
                for source in readable:
                    target = backend if source is client else client
                    data = source.recv(65536)
                    if not data:
                        return
                    target.sendall(data)
        except OSError:
            pass
        finally:
            client.close()
            backend.close()

    def close(self):
        self.stopping = True
        try:
            self.server.close()
        except OSError:
            pass


class Relay:
    def __init__(self, desktop_ip):
        self.desktop_ip = desktop_ip
        self.selector = selectors.DefaultSelector()
        self.server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", TUNNEL_PORT))
        self.server.listen(1)
        self.server.setblocking(False)
        self.selector.register(self.server, selectors.EVENT_READ, "accept")
        self.udp = None
        self.client = None
        self.buffer = bytearray()

    def close_client(self):
        if self.client is not None:
            try:
                self.selector.unregister(self.client)
            except Exception:
                pass
            try:
                self.client.close()
            except OSError:
                pass
            self.client = None
        self.buffer.clear()
        if self.udp is not None:
            try:
                self.selector.unregister(self.udp)
            except Exception:
                pass
            try:
                self.udp.close()
            except OSError:
                pass
            self.udp = None

    def accept(self):
        client, address = self.server.accept()
        print(f"tablet tunnel connected from {address[0]}:{address[1]}")
        self.close_client()
        client.setblocking(False)
        self.client = client
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        udp.bind((self.desktop_ip, VIEWER_UDP_PORT))
        udp.setblocking(False)
        self.udp = udp
        self.buffer.clear()
        self.selector.register(client, selectors.EVENT_READ, "tcp")
        self.selector.register(udp, selectors.EVENT_READ, "udp")

    def read_tcp(self):
        try:
            data = self.client.recv(65536)
        except BlockingIOError:
            return
        except OSError:
            data = b""
        if not data:
            print("tablet tunnel closed")
            self.close_client()
            return
        self.buffer.extend(data)
        while len(self.buffer) >= 4:
            length = struct.unpack("!I", self.buffer[:4])[0]
            if length == 0 or length > MAX_DATAGRAM:
                print("invalid tunnel frame")
                self.close_client()
                return
            if len(self.buffer) < 4 + length:
                return
            payload = bytes(self.buffer[4:4 + length])
            del self.buffer[:4 + length]
            try:
                self.udp.sendto(payload, (self.desktop_ip, HOST_UDP_PORT))
            except OSError as error:
                if error.errno not in (errno.ECONNREFUSED, errno.ENETUNREACH):
                    print(f"udp send failed: {error}")

    def read_udp(self):
        try:
            payload, _ = self.udp.recvfrom(MAX_DATAGRAM)
        except BlockingIOError:
            return
        except OSError as error:
            if error.errno != errno.ECONNREFUSED:
                print(f"udp receive failed: {error}")
            return
        if not payload or self.client is None:
            return
        frame = struct.pack("!I", len(payload)) + payload
        try:
            self.client.sendall(frame)
        except OSError:
            print("tunnel write failed")
            self.close_client()

    def run_once(self):
        for key, _ in self.selector.select(timeout=1):
            if key.data == "accept":
                self.accept()
            elif key.data == "tcp":
                self.read_tcp()
            elif key.data == "udp":
                self.read_udp()

    def close(self):
        self.close_client()
        try:
            self.selector.unregister(self.server)
        except Exception:
            pass
        self.server.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hdc", help="path to the hdc executable")
    parser.add_argument("--serial", help="hdc device serial when several are connected")
    parser.add_argument("--host-ip", help="computer LAN address used by the desktop")
    parser.add_argument("--desktop-port", type=int, default=SIGNAL_DEVICE_PORT,
                        help="desktop direct-IP port (default 52888)")
    args = parser.parse_args()

    hdc_path = find_hdc(args.hdc)
    serial = pick_serial(hdc_path, args.serial)
    desktop_ip = args.host_ip or default_ip()
    print(f"using hdc {hdc_path} device {serial}; desktop {desktop_ip}:{args.desktop_port}")

    if not desktop_listening(desktop_ip, args.desktop_port):
        print(f"warning: nothing is listening on {desktop_ip}:{args.desktop_port}; "
              "enable CrossDesk direct IP first")

    add_forward(hdc_path, serial, SIGNAL_DEVICE_PORT, SIGNAL_PROXY_PORT)
    add_forward(hdc_path, serial, TUNNEL_PORT, TUNNEL_PORT)

    proxy = Proxy(desktop_ip, args.desktop_port)
    threading.Thread(target=proxy.run, daemon=True).start()
    relay_binary = compile_relay()
    relay = None
    relay_process = None
    stopping = False

    def stop(_signum=None, _frame=None):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)

    print(f"waiting for the tablet tunnel on tcp:{TUNNEL_PORT} "
          f"(udp:{VIEWER_UDP_PORT} -> udp:{HOST_UDP_PORT})")
    try:
        if relay_binary:
            relay_process = subprocess.Popen([
                relay_binary,
                "--host-ip", desktop_ip,
                "--tcp-port", str(TUNNEL_PORT),
                "--viewer-port", str(VIEWER_UDP_PORT),
                "--host-port", str(HOST_UDP_PORT),
            ])
            while not stopping and relay_process.poll() is None:
                time.sleep(0.2)
        else:
            relay = Relay(desktop_ip)
            while not stopping:
                relay.run_once()
    finally:
        proxy.close()
        if relay:
            relay.close()
        if relay_process:
            relay_process.terminate()
            try:
                relay_process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                relay_process.kill()
        remove_forward(hdc_path, serial, TUNNEL_PORT, TUNNEL_PORT)
        remove_forward(hdc_path, serial, SIGNAL_DEVICE_PORT, SIGNAL_PROXY_PORT)
        print("USB direct forwards removed")


if __name__ == "__main__":
    main()
