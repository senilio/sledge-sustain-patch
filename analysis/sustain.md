# Sustain: hardware reproduction and DSP trace

## Hardware reproduction

Reported on a Sledge Black running 2.5.2, both standalone (power, pedal,
headphones) and with Renoise sending over USB MIDI. DIN MIDI was unavailable.

| Renoise row (hex) | Event |
|---|---|
| `00` | Instrument `00`, `M0 407F` (CC64 = 127) |
| `04` / `07` | `C-5` / `OFF` |
| `10` / `13` | `C-5` / `OFF` |
| `16` / `19` | `C-5` / `OFF` |
| `22` | Fourth `C-5` |
| `32` | Instrument `00`, `M0 4000` (CC64 = 0) |
| `44` | Final `OFF` |

These are displayed row and note labels; no wire capture was supplied. The
pattern includes varying velocity and note-delay values. At row `32` all
four voices keep sounding until row `44`, when all four go quiet together.
Expected: the first three enter release at row `32`; the fourth stays gated
until `44`. Standalone different-pitch control: pedal down, play/release C-4
and E-4, play/hold G-4, pedal up. Only G-4 continues sounding, as expected.

## Confirmed static mapping (2.5.2)

Addresses below are DSP word addresses. Container offsets are byte offsets
in the section 2 word view. Disassembly was checked with
[dsp56300-disasm 1.0.0](https://github.com/xemu-project/dsp56300/releases/tag/v1.0.0).

- `P:$25C1–$25C2` reads a word from the SHI receive FIFO and stores it in
  the ring read at `P:$2567`. The main loop calls that consumer at `P:$0183`.
  The consumer splits a word into bytes, storing left-aligned status and
  data in `X:$24–$26`. `P:$2594` handles channel dispatch; the CC branch at
  `P:$25A3–$25AA` expressly tests controller `0x40` and takes the path
  that queues the message at `P:$2A4B`, regardless of the controller
  forwarding flag tested for some other CCs.
- The controller dispatcher at `P:$0D50` takes the seven-bit controller
  number from `X:$25`, indexes `Y:($14FB + controller)`, and uses entry
  bit 22 to dispatch directly. `Y:$153B`, the CC64 entry, contains
  `400DA2` (container `0xD7EE`), so the jump is to `P:$0DA2`. The
  corresponding 2.1 table entry is `400DBC` (container `0xD8C0`).
- The 2.5.2 handler operates on state rooted at `X:$07DC` and `X:$0988`.
  At `P:$0DB2` it stores the controller value at the base plus `0x18A`.
  The zero-value path clears a flag at base plus `0x18B` and starts
  reading and clearing pitch-indexed bitsets at base plus `0x18C`.
  `P:$0E13–$0E1F` sets such a bit; `P:$0DD4–$0DE1` clears one.
  The address and bit are calculated from the upper and lower portions
  of the note byte, respectively. A bitmap entry therefore cannot
  distinguish several voices with the same MIDI note in that state block.
- A Note Off path at `P:$12C1` removes a matching pitch from a 16-entry
  note list. Another routine at `P:$0F2B` walks a list rooted at `X:$06D2`
  and matches pitch and channel fields before updating release-related
  state. The earlier compares at `P:$0812/$0817` are in a parameter
  dispatch path and should not be used as evidence of Note Off/On dispatch.

## Root cause reproduced in stock 2.5.2

The DSP allocates four independent voices. The loss of identity is in
deferred Note Off handling:

1. A Note Off under sustain sets one pitch bit (`P:$0E13`), leaving
   the envelope state untouched. For `3C` in part A this is bit 12 of
   `X:$096B`.
2. The next Note On for `3C` calls the clear routine at `P:$0DD4`, then
   branches to note dispatch at `P:$205A`. It allocates a fresh voice and
   erases the shared deferred bit for all previous voices of that pitch.
3. Pedal-up (`P:$0DBE–$0DCD`) only replays releases for set bits. In this
   sequence it sends no part A release for `3C`. The final real Note Off
   reaches `P:$0F2B`, which matches all four slots by pitch and channel.

The stock trace and two RAM-only experiments give the following results at
pedal-up. The four envelope pointers are checked on each voice.

| Case | Earlier voices in release | Last voice in release |
|---|---:|---|
| Stock: four strikes of `3C` | 0 of 3 | No |
| Stock control: `3C`, `3E`, `40`, hold `43` | 3 of 3 | No |
| Restore the cleared pitch bit before pedal-up | 3 of 3 | **Yes** |
| Release the three earlier slots individually | 3 of 3 | No |

**Stock 2.1 reproduces the same failure offline.** Its corresponding note
retrigger clears the pitch bit at `P:$0DEE`, pedal-up scans the bits at
`P:$0DD8`, and the final Note Off releases all four voices through
`P:$0F45`. The different-pitch control also passes on 2.1. The behavior
therefore predates the 2.5 rollback boundary.

Both explicit Note Off (`80 3C 00`) and zero-velocity Note On
(`90 3C 00`) reproduce the stock failure. Stock allocation in this trace:
`X:$C500`, `$C606`, `$C70C`, `$C812`.
At pedal-up the three selected voices go from envelope pointer `$1790`
to `$1776`, while `$C812` remains at `$1790` until the last Note Off.
The selective experiment uses the release writes in `P:$0F3C–$0F44` and
calls the original voice-list reorder routine (`P:$0484`) on each
selected slot. It does not replay a synthetic pitch-wide Note Off,
which would also remove same-pitch entries from the active note list.
On the final Note Off, the unmodified pitch-wide loop writes release
state even for the three already released slots. An emulator-only guard
at `P:$0F3B` skips those slots before they are queued for release again.
With that guard, the trace records exactly one release write, for `$C812`.

The selective experiment observes allocation at `P:$0F75` and deferred
Note Off at `P:$0E13`. It tracks slots in the host harness and changes
only the pedal-up releases that stock missed. The different-pitch control
still uses the stock release path. With two DSP voices per strike, six
of eight release at pedal-up; the final Note Off releases only the two
voices of the held strike. A separate trace forces stock allocation to
reuse `X:$C500` for note `53`; its next Note Off produces exactly one
release write for that slot. Allocation resets the tracked state even
when the physical slot address is reused.

The original X-memory records for the 24 slots at `$C500 + 0x106 × i`
contain the slot index `i` at offset `+7`. The allocator consumes that
field when it computes per-slot addresses (`P:$0FA1`), making it a
candidate index for a compact tracking table. The field itself is already
in use. The harness keeps tracking outside DSP RAM, so this says nothing
about where such a table could safely live on the device.

This model covers serial retriggers in the harness's part A, channel 1
configuration. It does not assign individual Note Offs to competing held
strikes of the same MIDI pitch, establish storage for an installed patch,
or validate mono legato, arpeggiation, part/channel routing, or
envelope evolution between events.

## Assembled 2.5.2 DSP experiment

[`sustain_experiment.asm`](sustain_experiment.asm) moves the experiment into
DSP instructions. It marks live voice slots when a retrigger consumes
an existing deferred pitch bit. The stock pedal-up path still handles
ordinary releases; a second scan releases marked voices it missed. Slot
allocation resets the marker, and the original release loop skips a slot
already released by the second scan. The DSP runs this without host-side
voice tracking or release writes.

The emulator passes explicit and zero-velocity Note Off, the
different-pitch control, two-voice unison, split and layer configurations,
both strikes released before pedal-up, and allocator reuse. These tests
observe voice allocation and four envelope pointers. Separate mono and
arpeggiator input traces compare all X/Y RAM after each event (excluding
the marker words and the patched CC64 table entry) against stock. Neither
trace exercises the arpeggiator clock, full presets, audio ticks,
interrupts, or arbitrary overlapping MIDI Note Ons.

The 109 new P words occupy `P:$2F8F–$2FFB`, beyond both the stock P
records (end `P:$2F17`) and the final updater helper's actual write
range (`P:$2E00–$2F8E`, including two pad words). The code uses 24 words
at `X:$2FC5–$2FDC`, above stock sample state at `X:$2FC4`. The stock
immediate `0x2FE0` at `P:$2AAD` is a NAND page index. The X gap has not
been proven free of indirect users. The [DSP56371 memory map](https://www.nxp.com/docs/en/user-guide/DSP56371UM.pdf)
includes these low X addresses and includes the candidate P range in
12K-or-larger P RAM modes. The firmware already uses `P:$2F8E` when
receiving a stock update. These facts identify candidate placement,
but do not verify its lifetime through hardware boot and all runtime
modes. The overlay loader accepts guarded changes only in emulator RAM.

## Offline execution

First [extract the local stock images](../README.md#reproduce-the-analysis).
[`dsp_trace.c`](dsp_trace.c) runs the stock DSP's MIDI and CC64 paths.
Build it against the C API and static library in the same dsp56300 1.0.0
release as the disassembler, with `DSP_SDK` set to the extracted release
directory:

```sh
cc -std=c11 -Wall -Wextra -Werror -I "$DSP_SDK/include" \
  analysis/dsp_trace.c "$DSP_SDK/lib/libdsp56300_emu_ffi.a" -o /tmp/sledge-dsp-trace
/tmp/sledge-dsp-trace analysis/2.5.2/section-2-word-view.bin
/tmp/sledge-dsp-trace analysis/2.1/section-2-word-view.bin
"$DSP_SDK/bin/dsp56300-asm" -f lod analysis/sustain_experiment.asm |
  awk '$1 == "P" || $1 == "Y"' > /tmp/sledge-sustain.lod
/tmp/sledge-dsp-trace analysis/2.5.2/section-2-word-view.bin \
  --require-fix /tmp/sledge-sustain.lod
```

Dropping the LOD argument from `--require-fix` runs the same initial
assertion against stock. It fails on event 8 (pedal-up).

The harness loads the original P/X/Y records and verifies their checksum.
It first calls the CC dispatcher with decoded MIDI bytes at `X:$24–$26`
to check the two pedal state blocks. Each note trace starts from a fresh
DSP memory image, initializes the stock voice list at `P:$0423`, then
feeds packed MIDI messages into the SHI receive ring consumed at `P:$2567`.
It prints and checks distinct voice slots and release counts. No board
boot, interrupts, hardware MIDI transport, or audio rendering is emulated.
The 2.1 run is a stock comparison; experiments run only on 2.5.2 and
change emulator state only.

## Updater trace

### The stock installer cannot carry the appended record unchanged

The final 2.5.2 helper runs at `P:$2E00`. It stages the update at `Y:$D000`,
and its initial checksum loop uses a hard-coded count of `0x7451` words
(`P:$2E0B–$2E0F`). That covers section 2 through byte offset `0x15CF3`
exclusive, exactly through the DSP record checksum. In an offline probe
of these original instructions, the stock image and a one-bit mutation of
the first word outside the range both reached the success branch at
`P:$2E16`. The same mutation of the last word inside the range reached
the failure branch at `P:$2E13`. The probe stopped before NAND setup.

The helper's first NAND pass starts at `Y:$FB81` (section 2 offset `0x8283`)
and stops after reaching or passing `Y:$14456`. A second offline probe
executed the original page-copy loop with the NAND-writing subroutine
stubbed out. It checked the source of every copied word and observed
**106 pages of 176 words each**, with the final pointer at `Y:$14461`
(offset `0x15D23`). Page indices were 0–105. The checksum boundary leaves
only 16 words before the end of those pages, including the stock footer.

Appending the overlay's 109 program words as a new record takes 112
words including its header. This would move the checksum boundary to
offset `0x15E43`, beyond what the stock installer writes. Rebuilding the
MIDI packets and DSP record checksum alone is therefore insufficient.
A larger record stream also needs a verified installer range and
boot-side read range, or a representation that fits the existing limits.
The helper's second NAND pass stages 64 pages, `$320–$35F`, from
`Y:$D000–$FBFF`. This includes the first 127 words of the DSP record stream.

### Cold-boot reader and staged overlay

The stock HCS12 code at `$9253–$9263` sends 24-bit words from `$9756`
through its GPIO routine at `$8F84`. The first two words are the count
(`0xCE`) and DSP entry (`0x100`). The 206 DSP program words
follow at MCU byte offset `0x175C`. This is consistent with the DSP's
serial bootstrap format.

The bootstrap clears X and Y, relocates its loader from `P:$012C–$01CD`
to `P:$2F5E–$2FFF`, then reads the NAND record stream beginning at page 0.
Its word reader at `P:$2FF4` refills the 176-word buffer at `X:$C000`
when exhausted. The parser at `P:$2FE0` reads space, count and address;
the stock `000100 000100 000100` terminator takes the exit to `P:$0000`.
There is no page-count comparison in this loop. In the stock trace the
loader read all 106 staged pages, loaded all 124 records, and reached
the application entry at `P:$010D`.

A same-size fixture that tries to write the overlay as a P record
reaches the loader's program-memory write at `P:$2FDC` with a destination
of `P:$2F8F`, within the loader's own instructions. The probe stops at
that write. In the working fixture, the 109 overlay words are instead
loaded into `Y:$C700–$C76C`. The DSP56371 map for the bootstrap's
`OMR=$600389` lists that range as RAM; the same-address range in low Y
at `$2F8F` is reserved. Only after the loader exits does a 14-word
[copy stub](boot_copy_experiment.asm) at `P:$2F18` copy them to program
memory, clear the staging area, restore the stock reset vector, and
jump to `P:$010D`. The trace checks the relocated program words, all
loaded record words and the zeroed voice markers at that entry.

The fixture coalesces 43 adjacent-address record pairs after the first
eight records and keeps the largest record within the stock 1,463-word
limit. That frees 129 words for the overlay, copy stub and two new headers.
It still uses 106 DSP pages, preserves the checksum
offset and footer, and leaves the entire second NAND pass byte-identical.

To reproduce, use the same `DSP_SDK` as above and a scratch directory
for `OUT`. The fixture is a raw DSP word view for emulator input.

```sh
cc -std=c11 -Wall -Wextra -Werror -I "$DSP_SDK/include" \
  analysis/updater_storage_trace.c "$DSP_SDK/lib/libdsp56300_emu_ffi.a" \
  -o "$OUT/updater-storage-trace"
"$DSP_SDK/bin/dsp56300-asm" -f lod analysis/sustain_experiment.asm > "$OUT/sustain.lod"
"$DSP_SDK/bin/dsp56300-asm" -f lod analysis/boot_copy_experiment.asm > "$OUT/copy.lod"
stock=analysis/2.5.2
midi=firmware/2.5.2/Sledge_2.5.2.mid
"$OUT/updater-storage-trace" "$stock/section-2-word-view.bin" "$stock/section-3-word-view.bin"
python3 -B analysis/boot_fixture.py "$midi" "$OUT/sustain.lod" "$OUT/copy.lod" \
  > "$OUT/staged-boot.bin"
"$OUT/updater-storage-trace" "$OUT/staged-boot.bin" "$stock/section-3-word-view.bin" --staged-overlay
```

Add `--direct` to `boot_fixture.py` and rerun the trace against that fixture
to reproduce the loader overlap. The trace runs the stock installer
staging loops and cold record parser with NAND read and write routines
stubbed; by default it stops at application entry.

### Application startup and sustain

Append `--startup` to both trace commands above (after `--staged-overlay`
for the staged fixture). The trace continues past `P:$010D` and supplies
the Timer 1 compare flag at `X:$FFFF8B` and interrupts through the original
vector at `P:$0058`. It feeds a synthetic empty bad-block table for the
first application NAND request and erased bytes for the remaining reads.
Changing the sampled DMA source cursor lets the stock foreground loop
process successive audio buffers.

The test enables local channel dispatch and disables the arpeggiator in
RAM because erased storage is not a playable preset. It delivers each
MIDI message through the DSP's normal input ring and checks the four
voice slots immediately after dispatch. At pedal-up, stock releases
0 of 3 earlier voices and the staged fixture releases 3 of 3. Both keep
the newest voice gated and release it on final Note Off, after 44
foreground audio iterations.

The SDK reports that DSP memory switching (`OMR.MS`) is unimplemented.
The tests use flat P/X/Y buffers and simulated peripheral events. They
do not verify the physical memory map, audio output, real presets or
sample contents, or scratch-memory safety across all runtime paths.

### Receiver probes

Probe just the original `0x73` header handlers:

```sh
/tmp/sledge-dsp-trace analysis/2.1/section-2-word-view.bin --trace-update-headers
/tmp/sledge-dsp-trace analysis/2.5.2/section-2-word-view.bin --trace-update-headers
```

For the complete final helper block, extract the unmodified packets as
length-prefixed SysEx bodies and pass them to the 2.5.2 DSP receiver:

```sh
python3 -B - <<'PY'
from pathlib import Path
from sledge_firmware import read_update

for version, filename in (
    ("2.1", "firmware/2.1/Sledge OS 2.1.mid"),
    ("2.5.2", "firmware/2.5.2/Sledge_2.5.2.mid"),
):
    source = Path(filename).read_bytes()
    manifest, *_ = read_update(source)
    bodies = [bytes.fromhex(manifest["controls"][-1]["body"])]
    for packet in manifest["packets"]:
        if packet["section"] == 3:
            start = packet["body_offset"]
            bodies.append(source[start:start + packet["packed_size"] + 8])
    Path(f"/tmp/sledge-helper-{version}.rows").write_bytes(
        b"".join(bytes([len(body)]) + body for body in bodies)
    )
PY
for version in 2.1 2.5.2; do
  /tmp/sledge-dsp-trace analysis/2.5.2/section-2-word-view.bin \
    --trace-update-packets "/tmp/sledge-helper-$version.rows" \
    "analysis/$version/section-3-word-view.bin"
done
```

Both helpers load correctly, but only the marked 2.5.2 block reaches
`P:$2E00`. The harness stops before executing that helper, which contains
the storage installation path. It does not open a MIDI device.
