# Sledge sustain patch

> **Work in progress — emulator-tested only. No installable patch is available.**
> Flashing custom firmware is not recommended unless you have a verified raw
> NAND dump from your own Sledge, including the spare area (OOB), and have
> demonstrated that a restored spare NAND can cold-boot the synth without
> PANEL. See [recovery and rollback evidence](#recovery-and-rollback-evidence).

On a Studiologic Sledge Black running stock 2.5.2, repeatedly striking the
same note with the sustain pedal down layers several voices. If you hold the
final strike and lift the pedal, the earlier voices keep sounding until you
release that last key. The experimental DSP patch makes pedal-up release the
earlier voices while keeping the held voice sounding until key-up. The stock
bug was reproduced on hardware and over USB MIDI. The fix has been tested in
the DSP emulator and has not been installed on a Sledge.

## Reproduce the analysis

The Python tool reads stock SMF0 update files. It has no MIDI dependencies
and does not communicate with a synth. Firmware files and decoded images
are kept locally and are not distributed in this repository.

Place your unmodified stock files at the paths below and verify their
SHA-256 hashes against the table. The 2.5.2 file is required for the patch
experiment. The 2.1 file is **for offline comparison only** and is required
alongside 2.5.2 for the full parser test suite. Do not install 2.1 on a unit
already running 2.5.2.

Run the `extract` commands once per checkout; the output directories must
not already exist. Keep raw NAND backups outside this checkout.

```sh
shasum -a 256 'firmware/2.1/Sledge OS 2.1.mid' firmware/2.5.2/Sledge_2.5.2.mid
python3 -B -m unittest discover -s tests -v
python3 -B sledge_firmware.py inspect firmware/2.5.2/Sledge_2.5.2.mid
python3 -B sledge_firmware.py extract firmware/2.5.2/Sledge_2.5.2.mid analysis/2.5.2
python3 -B sledge_firmware.py extract 'firmware/2.1/Sledge OS 2.1.mid' analysis/2.1
python3 -B sledge_firmware.py roundtrip firmware/2.5.2/Sledge_2.5.2.mid firmware/2.5.2/rebuilt.mid
cmp firmware/2.5.2/Sledge_2.5.2.mid firmware/2.5.2/rebuilt.mid
```

`extract` creates a new directory with a JSON manifest, the four raw decoded
sections, the three 24-bit word views, and the 32 KiB MCU image. `roundtrip`
re-encodes the unpacked data packets and regenerates their XOR bytes in the
original SMF event stream. It verifies exact equality before writing a new
file. The tool preserves raw timing, control packets, and other MIDI events.
It currently supports lossless reconstruction only.

Use the local extracts in `analysis/2.1` and `analysis/2.5.2` with the
[emulator reproduction commands](analysis/sustain.md#offline-execution).
The table also records the optional release notes and update instructions
that accompanied the 2.5.2 MIDI file.

| Local file | Size (bytes) | SHA-256 |
|---|---:|---|
| `firmware/2.1/Sledge OS 2.1.mid` | 158061 | `b12550772b0dfe3dcb6ac8fe23e6cb349264afc0175e50304f75607a2a77b69f` |
| `firmware/2.5.2/Sledge_2.5.2.mid` | 157943 | `b228eb471b57d4f3caa7e26c5c48b995437169db2b56528bce546b87b3862ef0` |
| `firmware/2.5.2/Release notes.txt` | 3650 | `bf1fd075f03e0665e2f82956d5dd2b051eac721d11109779b70a32b409e8a10c` |
| `firmware/2.5.2/Update procedure.txt` | 703 | `91998407bf1dae11570984f66c8b80902f60c428d4469acd7650570a6a1b6120` |

## Address map

The manifest distinguishes MIDI file offsets, offsets in each raw decoded
section, offsets in the main section's 24-bit word view, and CPU/DSP addresses.
The `0x78` stream is section 0. Each `0x73` header starts a new `0x74` section.
The 24-bit view reverses complete triples across each secondary section,
keeping any trailing partial word. Some trailing bytes are nonzero.

In the section 2 word view: `[0, 0x027f)` is the updater helper,
`[0x027f, 0x827f)` is the HCS12-family controller image mapped to CPU
`$8000–$FFFF`, and DSP records begin at `0x8283`. For a DSP address in a
record, the byte offset is `record.data_offset + 3 * (address - record.address)`.
The helper, padded controller object, and the DSP records through their
checksum each sum to zero in 24-bit words. The controller also checks the
sum of 16-bit words at image offsets `[0x0200, 0x7f00)` against offset `0x7f10`.

The main helper is identical in both updates. At fixed DSP P addresses,
166 of 11,786 overlapping words match. Aligning the contiguous P region
starting at `P:$0100` with `difflib.SequenceMatcher(autojunk=False)` finds
11,190 exact word matches out of 11,758 old and 11,800 new words. This is
word alignment, not a proof of semantic equivalence.

In 2.5.2, DSP `P:$0044` and `P:$004A` lead to `P:$25BA`. At `P:$25C0`
and `P:$25C1` the handler reads `X:$FFFF91` and `X:$FFFF94`, the SHI
status and receive FIFO on the [DSP56371 register map](https://www.nxp.com/docs/en/user-guide/DSP56371UM.pdf).
The [sustain investigation](analysis/sustain.md) records the standalone and
USB reproductions, the offline reproduction on stock DSP code, and the
assembled selective-release overlay tested in the emulator. Section 0
contains the panel string `HOLD  PEDAL` at decoded
offset `0x7cbc`; its CPU and load mapping are open.

## Recovery and rollback evidence

### PANEL mode

A [first-generation Sledge demonstration](https://www.youtube.com/watch?v=sV_JMUAsxFY)
reports that holding **PANEL** at power-on enters `SLEDGE UPGRADE WAIT`.
The owner confirmed that their Black running 2.5.2 displays
`SLEDGE UPGRADE WAIT...` and stays there. After switching off and starting
normally, it booted and displayed 2.5.2. No update was sent. The 2.5.2
Spectre instructions do not mention this mode. On December 5, 2026,
while the display was in `UPGRADE WAIT`, the owner's Spectre (Sledge)
v1.2 screenshot showed `Studiologic Sledge Sledge` selected as MIDI Output
and `Studiologic Sledge Fatar SRL` listed as an active MIDI input. This
confirms USB MIDI enumeration in that mode on a working unit. Receiving
and reinstalling stock firmware after a failed application boot remains
unverified. No second power-on shortcut has been established.

### Recovery paths independent of PANEL

- **Controller serial loader.** The 2.5.2 controller reset code calls
  `$8092`, which checks its own flash (`$8200–$FEFF`) against the
  checksum at `$FF10`. The failure branch calls `$80D5`, which reads the
  SCI port (`SCISR1` at `$CC`, `SCIDRL` at `$CF`) and looks for
  `F0 3E 15 7F 71` before loading code into RAM. The stock 2.5.2 MIDI
  contains no `0x71` packets, and the loader's accessibility through the
  Sledge's external ports is unknown. A failed DSP boot alone does not
  change the controller checksum.
- **DSP bootstrap.** The controller polls `PTU0` at `$9248` before sending
  the DSP bootstrap. The wait at `$8395–$83A1` after the transfer polls
  RAM `$1816`, incremented by the real-time interrupt at `$8405`. It is a
  timer delay; it provides no evidence that the DSP application replied.
  The bootstrap transfer matches the
  [DSP56371 SPI boot ROM protocol](https://www.nxp.com/docs/en/user-guide/DSP56371UM.pdf)
  (§4.3). The shipped bootstrap loads the application from NAND. No
  external USB MIDI entry into the DSP boot ROM has been established.
- **Hardware access.** The
  [MC9S12UF32 guide](https://icdrex.com/wp-content/uploads/documentation/microcontrollers/MC9S12UF32.pdf)
  (§4.2.2.1) documents BDM active at reset, before controller application
  code. The DSP has a read-only JTAG ID and
  [OnCE debug access](https://www.nxp.com/docs/en/application-note/AN2074.pdf).
  Neither interface's board-level pinout has been verified on the Black.
  A technician can first identify the chips and trace the pads, then
  test debug access without programming flash. Controller BDM access
  alone does not establish access to the DSP's NAND. Stop if a debugger
  requires erasing or unsecuring the controller.

For a DSP-only boot failure, the most relevant independent check is
whether a technician can read the NAND without PANEL or the DSP
application. Take two raw reads, retain the spare data and bad-block
markers, and compare the recovered DSP boot records with the stock 2.5.2
records. The traced installer stages DSP pages `0–105` and a second pass
at `$320–$35F`. The MIDI file does not contain a board-specific NAND backup.
To prove the recovery procedure, restore stock on a same-revision spare,
verify the readback, and cold-boot it without PANEL. This would test
DSP storage recovery; an interruption affecting the controller or panel
firmware would require separate evidence.

### Downgrade behavior

The supplied update procedure says that installing 2.5.1 or later prevents
downgrading below 2.5. It does not say where the restriction is enforced.
A [contemporaneous 2.5.1 report](https://www.reddit.com/r/synthesizers/comments/7gpd5v/)
quotes the same warning from Studiologic.

- **Boot code changed.** The 2.1 controller reset path unconditionally
  stores `03` at `$0257`. The 2.5.2 reset path samples `$00` twice and
  conditionally either clears `$0257` or stores `03` there. `$0257` is
  `MODRR`, the peripheral pin-routing register in the MC9S12UF32 guide.
  This is evidence of a hardware initialization change. It does not
  identify a firmware version check or where the setting is used on the Black.
  Both images retain the application-checksum path referencing `$FF10`.
- **The 2.5.2 DSP updater suppresses execution of the 2.1 final helper.**
  The new check at `P:$24CB` rewrites a mode-0 header to mode 1 when
  the second length septet is at least `08` and the fourth is not `28`.
  The 1,191-byte 2.1 helper meets that condition; the 2.5.2 helper carries
  the `28` marker. In an offline run feeding the final header and all 12
  original data packets to the 2.5.2 receiver, both helpers' 397 declared
  words loaded at `P:$2E00`. The receiver returned after the last 2.1 packet
  and jumped to `P:$2E00` after the last 2.5.2 packet. The trace stops at
  the helper entry. See the [reproduction commands](analysis/sustain.md#updater-trace).
- **Still open:** This shows how the normal 2.5.2 DSP path suppresses the
  old installer; it does not establish the behavior of PANEL recovery,
  the entire downgrade on hardware, or when the check first appeared.
  The intermediate 2.5 and 2.5.1 packages were not found in the initial
  search.
