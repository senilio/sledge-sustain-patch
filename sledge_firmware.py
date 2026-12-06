"""Offline inspection and lossless reconstruction of the Sledge update layout."""

import argparse
from functools import reduce
from hashlib import sha256
import json
from operator import xor
from pathlib import Path
import sys


HEADER = bytes.fromhex("4d546864000000060000000101e04d54726b")
DEVICE = bytes.fromhex("3e157f")
COMMANDS = (0x7a, 0x76, 0x78, 0x77, 0x7b, 0x73, 0x74, 0x73, 0x74, 0x73, 0x74)


def require(condition, message):
    if not condition:
        raise ValueError(message)


class Reader:
    def __init__(self, data, offset=0):
        self.data = data
        self.offset = offset

    def take(self, size):
        end = self.offset + size
        require(end <= len(self.data), f"truncated input at {self.offset:#x}")
        result = self.data[self.offset:end]
        self.offset = end
        return result

    def number(self, size):
        return int.from_bytes(self.take(size), "big")

    def vlq(self):
        value = 0
        for _ in range(4):
            octet = self.number(1)
            value = (value << 7) | (octet & 127)
            if octet < 128:
                return value
        raise ValueError("oversized MIDI VLQ")


def identity(data):
    return {"size": len(data), "sha256": sha256(data).hexdigest()}


def unpack(data):
    return bytes(
        data[i + 1 + j] | (((data[i] >> (6 - j)) & 1) << 7)
        for i in range(0, len(data), 8) for j in range(7)
    )


def pack(data):
    output = bytearray()
    for offset in range(0, len(data), 7):
        group = data[offset:offset + 7]
        output.append(sum((value >> 7) << (6 - i) for i, value in enumerate(group)))
        output.extend(value & 127 for value in group)
    return bytes(output)


def swap_words(data):
    limit = len(data) - len(data) % 3
    return b"".join(data[i:i + 3][::-1] for i in range(0, limit, 3)) + data[limit:]


def sum_words(data, width):
    require(len(data) % width == 0, "partial checksum word")
    return sum(int.from_bytes(data[i:i + width], "big")
               for i in range(0, len(data), width)) % (1 << (width * 8))


def parse_main(main):
    helper_size = int.from_bytes(main[:2], "big")
    mcu_start = ((helper_size + 4) // 3) * 3 + 3
    mcu_end = mcu_start + 0x8000
    dsp_start = mcu_end + 4
    require(len(main) >= dsp_start, "truncated main section")
    require(sum_words(main[:mcu_start], 3) == 0, "helper checksum")
    require(sum_words(main[mcu_start:dsp_start], 3) == 0, "MCU object checksum")
    mcu = main[mcu_start:mcu_end]
    boot = mcu[0x7f10:0x7f12]
    require(sum_words(mcu[0x200:0x7f00], 2) == int.from_bytes(boot, "big"),
            "MCU boot checksum")
    require(mcu[-2:] == b"\x80\x00", "unexpected MCU reset vector")

    reader = Reader(main, dsp_start)
    records = []
    ranges = [[], [], []]
    while True:
        offset = reader.offset
        space, count, address = (reader.number(3) for _ in range(3))
        if (space, count, address) == (0x100, 0x100, 0x100):
            break
        end = address + count
        require(space < 3 and count and end <= 1 << 24, "invalid DSP record")
        require(all(end <= low or address >= high for low, high in ranges[space]),
                "overlapping DSP records")
        ranges[space].append((address, end))
        payload = reader.take(count * 3)
        records.append({"space": "PXY"[space], "address": address, "words": count,
                        "header_offset": offset, "data_offset": offset + 9,
                        **identity(payload)})

    checksum = reader.take(3)
    require(sum_words(main[dsp_start:reader.offset], 3) == 0, "DSP object checksum")
    return mcu, {
        "mcu": {"section_offset": mcu_start, "cpu_base": 0x8000, **identity(mcu)},
        "dsp_offset": dsp_start, "dsp_checksum_end": reader.offset,
        "boot_checksum": boot.hex(), "dsp_checksum": checksum.hex(),
        "records": records, "trailer": main[reader.offset:].hex(),
    }


def read_update(raw):
    reader = Reader(raw)
    require(reader.take(len(HEADER)) == HEADER, "unsupported MIDI header")
    require(reader.number(4) == len(raw) - 22, "invalid MIDI track size")
    rebuilt = bytearray(raw)
    decoded = [bytearray()]
    packets, controls, midi, commands = [], [], [], []
    sequence = running = tick = 0
    ended = False
    while reader.offset < len(raw):
        start = reader.offset
        delta = reader.vlq()
        tick += delta
        status = reader.number(1)
        event = {"file_offset": start, "delta": delta, "tick": tick}
        if status == 0xf0:
            running = 0
            length = reader.vlq()
            body_start = reader.offset
            body = reader.take(length)
            require(len(body) >= 5 and body[:3] == DEVICE and body[-1] == 0xf7
                    and all(v < 128 for v in body[:-1]), "invalid Sledge SysEx")
            command = body[3]
            if not commands or commands[-1] != command:
                commands.append(command)
            if command in (0x74, 0x78):
                group = body[6:-2]
                require(len(body) >= 16 and len(group) % 8 == 0
                        and len(group) == body[5] + (command == 0x78)
                        and body[4] == sequence % 128, f"invalid data packet at {start:#x}")
                require(reduce(xor, body[:-1], 0) == 0, f"packet XOR at {start:#x}")
                payload = unpack(group)
                packets.append({**event, "command": command, "body_offset": body_start,
                                "section": len(decoded) - 1, "index": sequence,
                                "decoded_offset": len(decoded[-1]), "packed_size": len(group),
                                "xor": body[-2], **identity(payload)})
                decoded[-1].extend(payload)
                sequence += 1
                encoded = body[:6] + pack(payload)
                rebuilt[body_start:reader.offset] = encoded + bytes((reduce(xor, encoded, 0), 0xf7))
            else:
                controls.append({**event, "command": command, "body": body.hex()})
                if command == 0x73:
                    require(length == 14, "invalid secondary section header")
                    decoded.append(bytearray())
                    sequence = 0
        elif status == 0xff:
            running = 0
            kind = reader.number(1)
            length = reader.vlq()
            reader.take(length)
            if kind == 0x2f:
                require(length == 0 and reader.offset == len(raw), "invalid end of track")
                ended = True
        else:
            if status >= 0x80:
                running = status
            require(0x80 <= running < 0xf0, "invalid MIDI running status or event")
            size = 1 if running >> 4 in (0xc, 0xd) else 2
            require(all(v < 128 for v in reader.take(size - (status < 0x80))),
                    "invalid MIDI channel data")
        if status != 0xf0:
            midi.append({**event, "raw": raw[start:reader.offset].hex()})

    require(ended and tuple(commands) == COMMANDS and all(decoded), "unexpected update layout")
    sections = [bytes(section) for section in decoded]
    secondary = [swap_words(section) for section in sections[1:]]
    mcu, main = parse_main(secondary[1])
    manifest = {
        "source": identity(raw), "packets": packets, "controls": controls, "midi_events": midi,
        "sections": [identity(section) for section in sections], "main": main,
    }
    return manifest, sections, secondary, mcu, bytes(rebuilt)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("inspect", "extract", "roundtrip"))
    parser.add_argument("source", type=Path)
    parser.add_argument("output", nargs="?", type=Path)
    args = parser.parse_args()
    if (args.command == "inspect") != (args.output is None):
        parser.error("extract and roundtrip require an output path; inspect prints JSON")
    try:
        original = args.source.read_bytes()
        manifest, sections, secondary, mcu, rebuilt = read_update(original)
        require(rebuilt == original, "round trip changed the input")
        report = json.dumps(manifest, indent=2) + "\n"
        if args.command == "inspect":
            print(report, end="")
        elif args.command == "roundtrip":
            with args.output.open("xb") as file:
                file.write(rebuilt)
        else:
            args.output.mkdir()
            for i, section in enumerate(sections):
                (args.output / f"section-{i}.bin").write_bytes(section)
            for i, section in enumerate(secondary, start=1):
                (args.output / f"section-{i}-word-view.bin").write_bytes(section)
            (args.output / "mcu.bin").write_bytes(mcu)
            (args.output / "manifest.json").write_text(report, encoding="utf-8")
    except (ValueError, OSError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
