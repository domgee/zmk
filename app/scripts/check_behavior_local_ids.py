#!/usr/bin/env python3
# Copyright (c) 2026 The ZMK Contributors
# SPDX-License-Identifier: MIT
"""Fail when two behaviors of a build get the same name-based id.

Studio and the settings partition name a behavior by the CRC16 of its device name. See
behavior_local_id_init in src/behavior.c.
"""

import argparse
import pickle
import sys


def crc16_ansi(data):
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1

    return crc


def get_behavior_names(edt):
    """Get the device name of each enabled behavior, as DEVICE_DT_NAME does."""
    for node in edt.nodes:
        if node.status == "okay" and any(c.startswith("zmk,behavior-") for c in node.compats):
            yield node.props["label"].val if "label" in node.props else node.name


def find_problems(names):
    seen = {}
    for name in names:
        local_id = crc16_ansi(name.encode())
        if local_id in (0, 0xFFFF):
            yield f"The behavior '{name}' gets the reserved id {local_id}"
        elif local_id in seen:
            yield f"The behaviors '{seen[local_id]}' and '{name}' both get the id {local_id}"

        seen.setdefault(local_id, name)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("edt_pickle", help="devicetree of the build")
    args = parser.parse_args()

    with open(args.edt_pickle, "rb") as f:
        edt = pickle.load(f)

    problems = list(find_problems(get_behavior_names(edt)))
    for problem in problems:
        print(f"{problem}. Rename one of the nodes.", file=sys.stderr)

    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
