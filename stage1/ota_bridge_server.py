#!/usr/bin/env python3
"""Local CMPOWER W1 -> ESPHome Stage-1 OTA bridge server (v6.6.1)."""

from __future__ import annotations

import argparse
import datetime as dt
import http.server
import json
import signal
import socket
import socketserver
import struct
import sys
import threading
import zlib
from pathlib import Path

BIND_IP = "0.0.0.0"
DNS_PORT = 53553
CTRL_PORT = 14567
FW_HTTP_PORT = 14568
STAGE1_HTTP_PORT = 18089
STAGE1_MAX_FACTORY_BYTES = 512 * 1024

STAGE1_DIR = Path(__file__).resolve().parent
REPO_ROOT = STAGE1_DIR.parent
PREBUILT_FIRMWARE_DIR = REPO_ROOT / "firmware"
ESPHOME_FACTORY = STAGE1_DIR / "firmware.factory.bin"
PREBUILT_VARIANTS = {
    "dual": PREBUILT_FIRMWARE_DIR / "cmpower-w1-dual-v6.6.1.factory.bin",
    "latching": PREBUILT_FIRMWARE_DIR / "cmpower-w1-latching-v6.6.1.factory.bin",
}
LOG_PATH = STAGE1_DIR / "ota_bridge.log"

_log_lock = threading.Lock()
_stop_event = threading.Event()


def log(msg: str) -> None:
    ts = dt.datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
    line = f"[{ts}] {msg}"
    with _log_lock:
        print(line, flush=True)
        with LOG_PATH.open("a", encoding="utf-8") as f:
            f.write(line + "\n")
            f.flush()


def crc32_hex(data: bytes) -> str:
    return f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"


def resolve_factory_firmware_path(firmware_arg: str | None = None, variant_arg: str | None = None) -> Path:
    if firmware_arg:
        p = Path(firmware_arg).expanduser().resolve()
        if not p.is_file():
            raise FileNotFoundError(f"Specified --firmware file does not exist: {p}")
        return p
    if variant_arg:
        p = PREBUILT_VARIANTS[variant_arg]
        if not p.is_file():
            raise FileNotFoundError(f"Prebuilt {variant_arg!r} firmware not found at {p}")
        return p
    if ESPHOME_FACTORY.is_file():
        return ESPHOME_FACTORY
    fallback = PREBUILT_VARIANTS["dual"]
    if fallback.is_file():
        return fallback
    raise FileNotFoundError(f"Neither {ESPHOME_FACTORY} nor prebuilt {fallback} exists")


def validate_esphome_factory_image(data: bytes, src_path: Path) -> None:
    if len(data) < 4096:
        raise ValueError(f"Factory image too small ({len(data)} B): {src_path}")
    if len(data) >= STAGE1_MAX_FACTORY_BYTES:
        raise ValueError(
            f"Factory image {src_path} is {len(data)} B (>= {STAGE1_MAX_FACTORY_BYTES} B Stage-1 512 KiB limit)"
        )
    if data[0] != 0xE9:
        raise ValueError(
            f"Factory image {src_path} missing ESP8266 0xE9 magic header (got 0x{data[0]:02x})"
        )


def load_assets(factory_path: Path | None = None) -> dict[str, tuple[bytes, str]]:
    target_factory = factory_path or resolve_factory_firmware_path()
    factory_bytes = target_factory.read_bytes()
    validate_esphome_factory_image(factory_bytes, target_factory)
    log(f"Selected ESPHome factory target: {target_factory}")
    assets: dict[str, tuple[bytes, str]] = {}
    for name, path in [
        ("user1.bin", STAGE1_DIR / "stage1_user1.bin"),
        ("user2.bin", STAGE1_DIR / "stage1_user2.bin"),
        ("stage1_user1.bin", STAGE1_DIR / "stage1_user1.bin"),
        ("stage1_user2.bin", STAGE1_DIR / "stage1_user2.bin"),
        ("esphome_factory.bin", target_factory),
    ]:
        data = factory_bytes if name == "esphome_factory.bin" else path.read_bytes()
        assets[name] = (data, crc32_hex(data))
        log(f"Loaded {name}: {len(data)} bytes, crc32={assets[name][1]}")
    return assets


ASSETS: dict[str, tuple[bytes, str]] = {}


def parse_qname(pkt: bytes, offset: int) -> tuple[str, int]:
    labels: list[str] = []
    jumped = False
    end_offset = offset
    cur = offset
    seen: set[int] = set()
    while cur < len(pkt) and cur not in seen:
        seen.add(cur)
        length = pkt[cur]
        if length == 0:
            if not jumped:
                end_offset = cur + 1
            break
        if (length & 0xC0) == 0xC0:
            if cur + 1 >= len(pkt):
                break
            if not jumped:
                end_offset = cur + 2
                jumped = True
            cur = ((length & 0x3F) << 8) | pkt[cur + 1]
            continue
        cur += 1
        labels.append(pkt[cur : cur + length].decode("ascii", errors="replace"))
        cur += length
    return ".".join(labels), end_offset


def build_dns_response(query: bytes) -> tuple[bytes | None, str]:
    if len(query) < 12:
        return None, "short"
    txid, _, qdcount = struct.unpack("!HHH", query[:6])
    if qdcount < 1:
        return None, "no_q"
    qname, pos = parse_qname(query, 12)
    if pos + 4 > len(query):
        return None, "trunc"
    qtype, qclass = struct.unpack("!HH", query[pos : pos + 4])
    question = query[12 : pos + 4]
    qlow = qname.lower().rstrip(".")
    if qtype == 1 and qclass == 1:
        if qlow == "power.cmlinker.com":
            ip, ttl = "10.255.0.1", 5
        elif qlow == "fw.power.cmlinker.com":
            ip, ttl = "10.255.0.2", 5
        elif "aliyun" in qlow or "ntp" in qlow:
            ip, ttl = "203.107.6.88", 60
        else:
            ip, ttl = "10.255.0.3", 5
        hdr = struct.pack("!HHHHHH", txid, 0x8180, 1, 1, 0, 0)
        ans = struct.pack("!HHHIH", 0xC00C, 1, 1, ttl, 4) + socket.inet_aton(ip)
        return hdr + question + ans, f"A {qname} -> {ip}"
    hdr = struct.pack("!HHHHHH", txid, 0x8180, 1, 0, 0, 0)
    return hdr + question, f"QTYPE={qtype} {qname}"


def run_dns() -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((BIND_IP, DNS_PORT))
    sock.settimeout(0.5)
    log(f"DNS listening udp://{BIND_IP}:{DNS_PORT}")
    try:
        while not _stop_event.is_set():
            try:
                data, addr = sock.recvfrom(4096)
            except socket.timeout:
                continue
            resp, desc = build_dns_response(data)
            log(f"DNS {addr[0]}:{addr[1]} | {desc}")
            if resp is not None:
                sock.sendto(resp, addr)
    finally:
        sock.close()


def recv_exact(conn: socket.socket, n: int) -> bytes | None:
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def send_frame(conn: socket.socket, cmd: int, seq: int, payload: bytes, payload_only_len: bool = False) -> None:
    flen = len(payload) if payload_only_len else len(payload) + 6
    hdr = struct.pack("!BBHH", 0x10, cmd, seq, flen)
    conn.sendall(hdr + payload)


def handle_ctrl_client(conn: socket.socket, addr: tuple[str, int]) -> None:
    conn.settimeout(300.0)
    log(f"CTRL ACCEPT {addr[0]}:{addr[1]}")
    seq_out = 1
    ota_sent = False
    ota_lock = threading.Lock()

    def send_ota_once(sn_val: str, reason: str) -> None:
        nonlocal ota_sent, seq_out
        with ota_lock:
            if ota_sent or _stop_event.is_set():
                return
            ota_sent = True
            ota_cmd = json.dumps(
                {
                    "sn": sn_val,
                    "commandType": 3,
                    "commandContent": {
                        "ver": "99.0.0",
                        "url": "stage1.bin",
                    },
                },
                separators=(",", ":"),
            ).encode("utf-8")
            seq_out += 1
            try:
                send_frame(conn, 0x05, seq_out, ota_cmd, payload_only_len=True)
                log(f"CTRL SENT OTA cmd=0x05 ({reason}) seq={seq_out}: {ota_cmd.decode()}")
            except Exception as exc:
                log(f"CTRL OTA send err ({reason}): {exc!r}")

    timer: threading.Timer | None = None
    try:
        while not _stop_event.is_set():
            hdr = recv_exact(conn, 6)
            if hdr is None:
                log(f"CTRL EOF {addr[0]}:{addr[1]}")
                break
            magic, cmd, seq, flen = struct.unpack("!BBHH", hdr)
            body = b""
            if flen > 6:
                body = recv_exact(conn, flen - 6) or b""
            log(f"CTRL RECV magic=0x{magic:02x} cmd=0x{cmd:02x} seq={seq} len={flen} body={body.decode('utf-8', 'replace')}")

            if cmd == 0x01:
                sn = ""
                try:
                    sn = json.loads(body.decode("utf-8")).get("sn", "")
                except Exception:
                    pass
                ack = json.dumps({"sn": sn, "result": 0}, separators=(",", ":")).encode("utf-8")
                send_frame(conn, 0x02, seq, ack, payload_only_len=True)
                log(f"CTRL SENT CONN_RESP cmd=0x02 sn={sn!r}")
                if timer is None and not ota_sent:
                    timer = threading.Timer(1.0, send_ota_once, args=(sn, "1s_after_login"))
                    timer.daemon = True
                    timer.start()
            elif cmd == 0x03:
                send_frame(conn, 0x03, seq, b"")
                log(f"CTRL SENT 0x03 ACK seq={seq}")
    except Exception as exc:
        log(f"CTRL ERR {addr[0]}:{addr[1]}: {exc!r}")
    finally:
        if timer is not None:
            timer.cancel()
        conn.close()
        log(f"CTRL CLOSE {addr[0]}:{addr[1]}")


def run_ctrl() -> None:
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((BIND_IP, CTRL_PORT))
    srv.listen(8)
    srv.settimeout(0.5)
    log(f"CTRL listening tcp://{BIND_IP}:{CTRL_PORT}")
    try:
        while not _stop_event.is_set():
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            threading.Thread(target=handle_ctrl_client, args=(conn, addr), daemon=True).start()
    finally:
        srv.close()


class FirmwareHTTPHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, format: str, *args) -> None:
        log(f"HTTP[{self.server.server_address[1]}] {self.client_address[0]}:{self.client_address[1]} " + (format % args))

    def do_GET(self) -> None:
        name = self.path.split("?", 1)[0].rsplit("/", 1)[-1]
        log(f"HTTP[{self.server.server_address[1]}] GET /{name} (raw={self.path}) headers={dict(self.headers)}")
        asset = ASSETS.get(name)
        if asset is None:
            self.send_response(404, "Not Found")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        data, crc_hex = asset
        self.send_response(200, "OK")
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("X-Expected-CRC32", crc_hex)
        self.end_headers()
        self.wfile.write(data)
        log(f"HTTP[{self.server.server_address[1]}] SENT {name} ({len(data)} bytes, crc32={crc_hex})")


class ThreadedHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def run_http(port: int) -> None:
    srv = ThreadedHTTPServer((BIND_IP, port), FirmwareHTTPHandler)
    srv.timeout = 0.5
    log(f"HTTP listening http://{BIND_IP}:{port}")
    try:
        while not _stop_event.is_set():
            srv.handle_request()
    finally:
        srv.server_close()


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="CMPOWER W1 -> ESPHome v6.6.1 Stage-1 wireless OTA bridge server.")
    p.add_argument(
        "--variant",
        choices=("dual", "latching"),
        default=None,
        help="Select prebuilt zero-credential v6.6.1 firmware: 'dual' (stock dual-relay, default) or 'latching' (modified magnetic-latching single-relay)",
    )
    p.add_argument(
        "--firmware",
        default=None,
        help="Explicit path to ESPHome firmware.factory.bin (< 512 KiB). Overrides stage1/firmware.factory.bin and --variant.",
    )
    p.add_argument(
        "--check-only",
        action="store_true",
        help="Validate stage1 and target ESPHome factory image integrity & CRC32 without binding ports.",
    )
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    global ASSETS
    args = parse_args(argv)
    LOG_PATH.write_text("", encoding="utf-8")
    factory_path = resolve_factory_firmware_path(args.firmware, args.variant)
    ASSETS = load_assets(factory_path)
    if args.check_only:
        log("Check-only validation passed.")
        return 0

    def _sig(_s, _f):
        _stop_event.set()

    signal.signal(signal.SIGINT, _sig)
    signal.signal(signal.SIGTERM, _sig)

    threads = [
        threading.Thread(target=run_dns, daemon=True),
        threading.Thread(target=run_ctrl, daemon=True),
        threading.Thread(target=run_http, args=(FW_HTTP_PORT,), daemon=True),
        threading.Thread(target=run_http, args=(STAGE1_HTTP_PORT,), daemon=True),
    ]
    for t in threads:
        t.start()
    log("OTA bridge server ready.")
    while not _stop_event.is_set():
        _stop_event.wait(0.5)
    for t in threads:
        t.join(timeout=1.5)
    return 0


if __name__ == "__main__":
    sys.exit(main())
