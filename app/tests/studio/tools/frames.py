#!/usr/bin/env python3
# Copyright (c) 2026 The ZMK Contributors
# SPDX-License-Identifier: MIT
"""Encode the requests of the Studio host tests and print their replies as text.

Run it in the build image, which has protoc and the protobuf package:
  frames.py encode 'request_id: 1 core { get_lock_state: true }'
  frames.py decode-snapshot tests/studio/rpc-basic/keycode_events.snapshot
  frames.py restore-frames tests/studio/restore-roundtrip/keycode_events.snapshot
  frames.py write-fixture

ZMK_STUDIO_MESSAGES names the folder with the messages. The default is zmk-studio-messages next to
the zmk folder.
"""

import argparse
import importlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from google.protobuf import json_format, text_format

SOF, ESC, EOF = 0xAB, 0xAC, 0xAD

TOOLS = Path(__file__).resolve().parent
FIXTURE = TOOLS / "write-slot.json"

# The payload holds every byte that needs an escape
FIXTURE_REQUEST = """
request_id: 171
settings {
  write_slot {
    feature: FEATURE_COMBOS
    slot: 31
    combo {
      key_positions: [0, 1, 59]
      binding { behavior_id: 44203 param1: 458756 param2: 173 }
      layer_mask: 172
      window_ms: 50
      idle_ms: 173
      release_on_last_key: true
      enabled: true
    }
  }
}
"""


def load_studio_messages():
    """Generate the Python messages in a temporary folder and return the studio module."""
    default = TOOLS.parents[4] / "zmk-studio-messages"
    protos = Path(os.environ.get("ZMK_STUDIO_MESSAGES", default)) / "proto" / "zmk"

    with tempfile.TemporaryDirectory() as out:
        files = sorted(str(p) for p in protos.glob("*.proto"))
        subprocess.run(["protoc", f"-I{protos}", f"--python_out={out}", *files], check=True)
        sys.path.insert(0, out)
        return importlib.import_module("studio_pb2")


def frame(payload):
    out = bytearray([SOF])
    for b in payload:
        if b in (SOF, ESC, EOF):
            out.append(ESC)
        out.append(b)
    out.append(EOF)
    return bytes(out)


def unframe(data):
    """Return (payload, start bytes) for a complete frame, or None."""
    starts = 0
    while starts < len(data) and data[starts] == SOF:
        starts += 1

    payload = bytearray()
    escaped = False
    for i, b in enumerate(data[starts:], starts):
        if escaped:
            payload.append(b)
            escaped = False
        elif b == ESC:
            escaped = True
        elif b == EOF:
            return (bytes(payload), starts) if starts and i == len(data) - 1 else None
        elif b == SOF:
            return None
        else:
            payload.append(b)

    return None


def encode(studio, text):
    return text_format.Parse(text, studio.Request()).SerializeToString()


def describe_reply(studio, data):
    result = unframe(data)
    if result is None:
        return "NOT ONE COMPLETE FRAME"

    payload, starts = result
    text = text_format.MessageToString(studio.Response.FromString(payload), as_one_line=True)
    return f"{starts} start byte(s): {text}"


def decode_snapshot(studio, text):
    """Return the lines of a snapshot, with the meaning of each reply below its last line."""
    out = []
    reply = None

    for line in text.splitlines() + [""]:
        more = re.search(r"\bmore ([0-9a-f]+)$", line)
        if reply is not None and not more:
            out.append("    " + describe_reply(studio, reply))
            reply = None

        first = re.search(r"\breply ([0-9a-f]*)$", line)
        if first:
            reply = bytes.fromhex(first.group(1))
        elif more and reply is not None:
            reply += bytes.fromhex(more.group(1))

        out.append(line)

    return "\n".join(out)


def get_replies(text):
    """Yield the bytes of each reply in a snapshot."""
    reply = None

    for line in text.splitlines():
        found = re.search(r"\b(reply|more) ([0-9a-f]+)$", line)
        if not found or found.group(1) == "reply":
            if reply is not None:
                yield reply
            reply = None

        if found:
            reply = (reply or b"") + bytes.fromhex(found.group(2))

    if reply is not None:
        yield reply


def get_restore_requests(studio, snapshot, first_id):
    """Turn each part that a test read for a backup into the request that restores it.

    A reply does not name its slot, so take that from the request with the same id in the comments
    of the keymap next to the snapshot.
    """
    keymap = (snapshot.parent / "native_posix_64.keymap").read_text()
    reads = {}
    for text in re.findall(r"/\* (request_id: .* backup_read \{.*) \*/", keymap):
        request = text_format.Parse(text, studio.Request())
        reads[request.request_id] = request.settings.backup_read

    requests = []
    for data in get_replies(snapshot.read_text()):
        result = unframe(data)
        if result is None:
            continue

        reply = studio.Response.FromString(result[0]).request_response
        part = reply.settings.backup_read
        if reply.request_id not in reads or not part.data:
            continue

        read = reads[reply.request_id]
        request = studio.Request(request_id=first_id + len(requests))
        write = request.settings.restore_write
        write.feature, write.slot, write.offset = read.feature, read.slot, read.offset
        write.data = part.data
        requests.append(text_format.MessageToString(request, as_one_line=True))

    return requests


def write_fixture(studio):
    payload = encode(studio, FIXTURE_REQUEST)
    request = json_format.MessageToDict(studio.Request.FromString(payload))
    fixture = {"request": request, "payload": payload.hex(), "frame": frame(payload).hex()}
    FIXTURE.write_text(json.dumps(fixture, indent=4) + "\n")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("encode", help="print the devicetree bytes of requests").add_argument(
        "text", nargs="+"
    )
    commands.add_parser("decode-snapshot", help="print a snapshot with its replies").add_argument(
        "file", nargs="+"
    )
    restore = commands.add_parser(
        "restore-frames", help="print the requests that restore what a test read for a backup"
    )
    restore.add_argument("file")
    restore.add_argument("--first-id", type=int, default=100)
    commands.add_parser("write-fixture", help="write the request the ts-client checks")
    args = parser.parse_args()

    studio = load_studio_messages()

    if args.command in ("encode", "restore-frames"):
        texts = (
            args.text
            if args.command == "encode"
            else get_restore_requests(studio, Path(args.file), args.first_id)
        )
        for text in texts:
            print(f"/* {text} */\nframe = [{frame(encode(studio, text)).hex(' ')}];")
    elif args.command == "decode-snapshot":
        for file in args.file:
            print(f"== {file}")
            print(decode_snapshot(studio, Path(file).read_text()))
    else:
        write_fixture(studio)


if __name__ == "__main__":
    main()
