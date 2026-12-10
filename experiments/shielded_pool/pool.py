#!/usr/bin/env python3
"""Read committed pool records and optionally sponsor payments and publications."""
import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, HTTPServer

# Base58 encoding of kAddress (also the dedicated network hash).
POOL = "75UJNo6nZMUqip9QgrL2pERKRM3V1c3sGVhhoMpAcD51"


def rpc(url, method, params):
    body = {"jsonrpc": "2.0", "id": 1, "method": method, "params": params}
    request = urllib.request.Request(url, json.dumps(body).encode(),
                                     {"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=30) as response:
        reply = json.load(response)
    if "error" in reply:
        raise ValueError(reply["error"])
    return reply["result"]


def records(url):
    query = {"filters": [{"addresses": [POOL]}], "limit": 50,
             "start": {"order": "ascending", "anchor": {"kind": "atBeginning"}}}
    partial = bytearray()
    current = None
    while True:
        page = rpc(url, "getEvents", query)
        if int(page["oldestIndexedBlockHeight"]) > 0:
            raise ValueError("wallet recovery requires complete indexed history")
        for row in page["events"]:
            event = row["event"]
            topic, = event["topics"]
            tag = bytes.fromhex(topic.removeprefix("0x"))
            if (event["address"] != POOL or len(tag) != 32 or
                    tag[0] not in (1, 2) or tag[1] > 1 or any(tag[2:])):
                raise ValueError("unexpected pool event")
            identity = (row["transactionHash"], tag[0])
            if partial and identity != current:
                raise ValueError("missing pool record chunk")
            current = identity
            partial.extend(bytes.fromhex(event["data"].removeprefix("0x")))
            if len(partial) > 16384:
                raise ValueError("oversized record")
            if tag[1]:
                yield tag[0], bytes(partial)
                partial.clear()
        query.pop("start", None)
        query["cursor"] = page["nextCursor"]
        if query["cursor"] is None:
            if partial:
                raise ValueError("incomplete indexed record")
            return


def submit(args, method, data):
    wallet = ["--wallet", args.wallet] if args.wallet else []
    subprocess.run(["thruput", "--non-interactive", "call", "--yes",
                    "--rpc-url", args.rpc, *wallet,
                    "--gas-limit", "50000000", POOL, f"0x{method:016x}",
                    "0x" + data.hex()], check=True, timeout=120, stdout=sys.stderr)


def pending_payments(history):
    pending = {}
    for method, data in history:
        if method == 1:
            pending[hashlib.sha256(data).digest()] = None
        else:
            for offset in range(0, len(data), 32):
                del pending[data[offset:offset + 32]]
    return pending


def due_batch(pending, first_seen, now, delay):
    # Preserve confirmation order when choosing the oldest 32. The contract
    # requires the IDs within the selected batch in lexical order.
    for key in pending:
        first_seen.setdefault(key, now)
    for key in first_seen.keys() - pending.keys():
        del first_seen[key]
    oldest = list(pending)[:32]
    if oldest and (len(oldest) == 32 or now - first_seen[oldest[0]] >= delay):
        return b"".join(sorted(oldest))
    return None


def handler(args):
    class Payments(BaseHTTPRequestHandler):
        def do_POST(self):
            if self.path != "/payments":
                self.send_error(404)
                return
            try:
                size = int(self.headers.get("Content-Length", "0"))
                if not 0 < size <= 16384:
                    raise ValueError("invalid length")
                self.connection.settimeout(10)
                packet = self.rfile.read(size)
                if len(packet) != size:
                    raise ValueError("incomplete packet")
                with tempfile.NamedTemporaryFile() as file:
                    file.write(packet)
                    file.flush()
                    subprocess.run([args.client, "relay-check", file.name],
                                   check=True, timeout=90)
            except (ValueError, OSError, subprocess.SubprocessError):
                self.send_error(400, "invalid private payment")
                return
            try:
                submit(args, 1, packet)
            except (OSError, subprocess.SubprocessError):
                self.send_error(502, "submission failed")
                return
            self.send_response(204)
            self.end_headers()

        def log_message(self, fmt, *values):
            pass

    return Payments


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("history")
    relay = commands.add_parser("relay")
    relay.add_argument("--wallet", help="funded public relayer wallet alias")
    relay.add_argument("--port", type=int, default=8765)
    relay.add_argument("--max-wait", type=float, default=15)
    relay.add_argument("--client", default="groundhog-shielded-demo")
    args = parser.parse_args()
    if rpc(args.rpc, "getNetworkInfo", {})["networkHash"] != POOL:
        parser.error("wrong network for this pool")
    if args.command == "history":
        # Finish a complete snapshot with an end marker
        # consumed by the wallet to detect failed or interrupted pipelines.
        for method, data in records(args.rpc):
            print(method, data.hex())
        print("end")
        return
    if not 0 <= args.max_wait < float("inf"):
        parser.error("max-wait must be finite and nonnegative")
    with HTTPServer(("127.0.0.1", args.port), handler(args)) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        first_seen = {}
        while True:
            try:
                pending = pending_payments(records(args.rpc))
                batch = due_batch(pending, first_seen, time.monotonic(), args.max_wait)
                if batch:
                    submit(args, 2, batch)
            except (ValueError, KeyError, OSError, subprocess.SubprocessError) as error:
                print(f"publication will rescan and retry: {error}", file=sys.stderr)
            time.sleep(1)


if __name__ == "__main__":
    main()
