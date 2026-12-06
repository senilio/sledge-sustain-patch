"""Emit a section-2 word view for the offline storage/boot trace, not a MIDI file."""

import argparse
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from sledge_firmware import parse_main, read_update, require, sum_words

SECOND_PASS_END = (0xfc00 - 0xd000) * 3


def word(value):
    return value.to_bytes(3, "big")


def read_lod(path):
    result = {}
    for row in path.read_text().splitlines():
        fields = row.split()
        if fields and fields[0] in ("P", "Y"):
            space, address, value = fields
            key = (space, int(address, 16))
            require(key not in result, "duplicate LOD address")
            result[key] = int(value, 16)
    return result


def make_fixture(main, hooks, overlay_code, copy_code, direct):
    _, meta = parse_main(main)
    start = meta["dsp_offset"]
    end = meta["dsp_checksum_end"]
    # Keep every record touched by the installer's second NAND pass unchanged.
    prefix_end = start
    records = []
    for record in meta["records"]:
        space = record["space"]
        address = record["address"]
        offset = record["data_offset"]
        payload = bytearray(main[offset:offset + 3 * record["words"]])
        if record["header_offset"] < SECOND_PASS_END:
            prefix_end = offset + len(payload)
        else:
            for index in range(record["words"]):
                key = (space, address + index)
                if key in hooks:
                    old, new = hooks.pop(key)
                    where = 3 * index
                    require(payload[where:where + 3] == word(old), f"old word mismatch: {key}")
                    payload[where:where + 3] = word(new)
            records.append((space, address, bytes(payload)))

    require(not hooks, "missing stock hook addresses")
    vector = records.pop()
    require(vector == ("P", 0, bytes.fromhex("0af08000010d")), "unexpected reset vector")
    copy_addresses = range(0x2f18, 0x2f18 + len(copy_code))
    require(copy_code.keys() == {("P", address) for address in copy_addresses} and copy_code,
            "expected contiguous copy code starting at P:$2F18")
    code = b"".join(word(copy_code[("P", address)]) for address in copy_addresses)
    added_words = len(overlay_code) // 3 + len(copy_code) + 6
    merges = (added_words + 2) // 3
    padding = (-added_words) % 3
    code += bytes(padding * 3)
    require(len(code) <= (0x2f5e - 0x2f18) * 3, "copy stub overlaps loader")

    compact = []
    for space, address, payload in sorted(records):
        if compact and merges:
            prior_space, prior_address, prior_payload = compact[-1]
            if (space == prior_space and address == prior_address + len(prior_payload) // 3
                    and len(prior_payload) + len(payload) <= 1463 * 3):
                compact[-1] = (space, prior_address, prior_payload + payload)
                merges -= 1
                continue
        compact.append((space, address, payload))
    require(merges == 0, "records cannot fit in stock storage")
    compact.extend([
        ("P", 0x2f18, code),
        ("P", 0x2f8f, overlay_code) if direct else ("Y", 0xc700, overlay_code),
        ("P", 0, bytes.fromhex("0af080002f18")),
    ])
    object_data = main[start:prefix_end] + b"".join(
        word("PXY".index(space)) + word(len(payload) // 3) + word(address) + payload
        for space, address, payload in compact
    ) + main[end - 12:end - 3]
    require(start + len(object_data) + 3 == end, "DSP checksum moved")
    fixture = main[:start] + object_data + word(-sum_words(object_data, 3) & 0xffffff) + main[end:]
    require(fixture[:SECOND_PASS_END] == main[:SECOND_PASS_END], "second NAND pass changed")
    parse_main(fixture)
    return fixture


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stock_midi", type=Path)
    parser.add_argument("overlay_lod", type=Path)
    parser.add_argument("copy_lod", type=Path)
    parser.add_argument("--direct", action="store_true", help="negative control: load directly into P")
    args = parser.parse_args()
    source = args.stock_midi.read_bytes()
    require(hashlib.sha256(source).hexdigest() ==
            "b228eb471b57d4f3caa7e26c5c48b995437169db2b56528bce546b87b3862ef0",
            "expected exact stock 2.5.2 MIDI")
    _, _, secondary, _, _ = read_update(source)
    overlay = read_lod(args.overlay_lod)
    overlay_code = b"".join(word(overlay.pop(("P", addr))) for addr in range(0x2f8f, 0x2ffc))
    old_words = {
        ("P", 0x0df7): 0x0d0dd4, ("P", 0x0df8): 0x0af080, ("P", 0x0df9): 0x00205a,
        ("P", 0x0f39): 0x200075, ("P", 0x0f3a): 0x0e2f45,
        ("P", 0x0f75): 0x605b00, ("P", 0x0f76): 0x445b00, ("Y", 0x153b): 0x400da2,
    }
    require(overlay.keys() == old_words.keys(), "unexpected overlay hooks")
    hooks = {key: (old, overlay[key]) for key, old in old_words.items()}
    sys.stdout.buffer.write(make_fixture(secondary[1], hooks, overlay_code,
                                         read_lod(args.copy_lod), args.direct))
