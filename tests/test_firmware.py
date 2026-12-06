import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SAMPLES = (
    ("firmware/2.1/Sledge OS 2.1.mid",
     [35056, 35, 89474, 1197], 1179, "f1d2", "217425", 121),
    ("firmware/2.5.2/Sledge_2.5.2.mid",
     [35056, 35, 89376, 1197], 1178, "9490", "f56099", 124),
)


def run(*args):
    return subprocess.run(
        [sys.executable, "-B", str(ROOT / "sledge_firmware.py"), *map(str, args)],
        capture_output=True, text=True,
    )


class FirmwareTests(unittest.TestCase):
    def test_extract_and_rebuild_both_releases(self):
        for name, sizes, packets, boot, dsp, records in SAMPLES:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temp:
                target = Path(temp) / "extract"
                result = run("extract", ROOT / name, target)
                self.assertEqual(result.returncode, 0, result.stderr)
                manifest = json.loads((target / "manifest.json").read_text())
                self.assertEqual(len(manifest["packets"]), packets)
                self.assertEqual([s["size"] for s in manifest["sections"]], sizes)
                self.assertEqual(manifest["main"]["boot_checksum"], boot)
                self.assertEqual(manifest["main"]["dsp_checksum"], dsp)
                self.assertEqual(len(manifest["main"]["records"]), records)
                self.assertEqual((target / "mcu.bin").read_bytes()[-2:], b"\x80\x00")
                self.assertEqual((target / "section-0.bin").read_bytes()[:8],
                                 bytes.fromhex("481f00008000" + ("3890" if boot == "f1d2" else "38cc")))
                output = Path(temp) / "rebuilt.mid"
                result = run("roundtrip", ROOT / name, output)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output.read_bytes(), (ROOT / name).read_bytes())

    def test_invalid_packet_checksum_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            damaged = Path(temp) / "damaged.mid"
            original = bytearray((ROOT / SAMPLES[1][0]).read_bytes())
            original[0xe0] ^= 1  # First 2.5.2 data packet's XOR byte.
            damaged.write_bytes(original)
            result = run("inspect", damaged)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("packet XOR", result.stderr)

    def test_valid_packet_xor_does_not_hide_object_corruption(self):
        with tempfile.TemporaryDirectory() as temp:
            damaged = Path(temp) / "damaged.mid"
            original = bytearray((ROOT / SAMPLES[1][0]).read_bytes())
            original[0xac0f] ^= 1  # First raw decoded byte of the main section.
            original[0xac86] ^= 1  # Compensate in the outer packet XOR.
            damaged.write_bytes(original)
            result = run("inspect", damaged)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("helper checksum", result.stderr)
