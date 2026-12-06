/* Run the stock DSP's note and CC64 handlers offline. */
#include "dsp56300.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    memory_words = 0x10000,
    records_offset = 0x8283,
    trampoline = 0x3000,
    voice_list = 0x06d2,
    voice_count = 24,
    first_slot = 0xc500,
    slot_stride = 0x106,
    assign_voice = 0x0f75,
    defer_pitch = 0x0e13,
    reorder_voice = 0x0484,
    queue_release_slot = 0x0f3b,
    next_release_slot = 0x0f45,
    step_limit = 32768,
    part_a = 0x07dc,
    part_b = 0x0988,
    pedal_value = 0x18a,
    pedal_flag = 0x18b,
    deferred_pitches = 0x18c,
};

static uint32_t memory[3][memory_words];
static uint32_t initial_memory[3][memory_words];
static uint32_t stock_program[memory_words];
static bool trace_dispatch;
static unsigned release_writes;
static bool overlay_loaded;
static bool trace_updater;
static bool entered_update_helper;

struct dsp_addresses {
    uint32_t cc_dispatch;
    uint32_t cc64;
    uint32_t consume_ring;
    uint32_t init_voices;
    uint32_t note_dispatch;
    uint32_t release_voice;
    uint32_t write_release_stage;
    uint32_t release_stage;
};

static const struct dsp_addresses version_21 = {
    .cc_dispatch = 0x0d6a, .cc64 = 0x0dbc, .consume_ring = 0x256f,
    .init_voices = 0x043d, .note_dispatch = 0x206f, .release_voice = 0x0f45,
    .write_release_stage = 0x0f56, .release_stage = 0x178d,
};

static const struct dsp_addresses version_252 = {
    .cc_dispatch = 0x0d50, .cc64 = 0x0da2, .consume_ring = 0x2567,
    .init_voices = 0x0423, .note_dispatch = 0x205a, .release_voice = 0x0f2b,
    .write_release_stage = 0x0f3c, .release_stage = 0x1776,
};

static const struct dsp_addresses *addresses;

enum voice_state {
    untracked,
    key_down,
    deferred,
    released_selectively,
};

struct voice_tracking {
    enum voice_state state[voice_count];
    unsigned pitch[voice_count];
};

enum experiment {
    stock,
    restore_pitch_bit,
    selective_release,
    dsp_patch,
};

static const unsigned envelope_offsets[] = {56, 62, 68, 74};

static bool read_word(FILE *file, uint32_t *word)
{
    unsigned char bytes[3];
    if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes))
        return false;
    *word = ((uint32_t)bytes[0] << 16) | ((uint32_t)bytes[1] << 8) | bytes[2];
    return true;
}

static bool load_records(FILE *file)
{
    if (fseek(file, records_offset, SEEK_SET) != 0)
        return false;
    uint32_t space, count, address, word;
    uint32_t checksum = 0;
    while (read_word(file, &space) && read_word(file, &count) &&
           read_word(file, &address)) {
        checksum += space + count + address;
        if (space == 0x100 && count == 0x100 && address == 0x100)
            return read_word(file, &word) && ((checksum + word) & 0xffffff) == 0;
        if (space > 2 || count == 0 || address >= memory_words ||
            count > memory_words - address)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            if (!read_word(file, &word))
                return false;
            memory[space][address + i] = word;
            checksum += word;
        }
    }
    return false;
}

static int voice_index(uint32_t slot)
{
    uint32_t offset = slot - first_slot;
    if (offset >= voice_count * slot_stride || offset % slot_stride)
        return -1;
    return (int)(offset / slot_stride);
}

static bool call_firmware(Dsp56300Jit *dsp, uint32_t routine, bool *entered_handler,
                          struct voice_tracking *tracking)
{
    Dsp56300State state;
    dsp56300_get_state(dsp, &state);
    memory[0][trampoline + 1] = routine;
    dsp56300_invalidate_cache(dsp);
    state.pc = trampoline;
    state.registers[DSP56300_REG_R0] = part_a;
    dsp56300_set_state(dsp, &state);

    *entered_handler = false;
    for (unsigned step = 0; step < step_limit; ++step) {
        dsp56300_step(dsp);
        dsp56300_get_state(dsp, &state);
        *entered_handler |= state.pc == addresses->cc64;
        const uint32_t *x = memory[1];
        if (tracking && state.pc == assign_voice) {
            int voice = voice_index(state.registers[DSP56300_REG_R2]);
            if (voice < 0)
                return false;
            tracking->pitch[voice] = x[0x25] >> 16;
            tracking->state[voice] = state.registers[DSP56300_REG_R0] == part_a &&
                                     (x[0x24] & 0x0f0000) == 0 ? key_down : untracked;
        }
        if (tracking && state.pc == defer_pitch &&
            state.registers[DSP56300_REG_R0] == part_a && (x[part_a + pedal_flag] & 1)) {
            for (unsigned voice = 0; voice < voice_count; ++voice)
                if (tracking->state[voice] == key_down && tracking->pitch[voice] == x[0x25] >> 16)
                    tracking->state[voice] = deferred;
        }
        if (tracking && state.pc == queue_release_slot) {
            int voice = voice_index(state.registers[DSP56300_REG_R1]);
            if (voice >= 0 && tracking->state[voice] == released_selectively) {
                state.pc = next_release_slot;
                dsp56300_set_state(dsp, &state);
            } else if (voice >= 0) {
                tracking->state[voice] = untracked;
            }
        }
        if (trace_dispatch && (state.pc == addresses->note_dispatch ||
                               state.pc == addresses->release_voice)) {
            printf("  P:%04x r0=%04x status=%06x note=%02x velocity=%02x\n",
                   state.pc, state.registers[DSP56300_REG_R0], x[0x24],
                   x[0x25] >> 16, x[0x26] >> 16);
        }
        if (trace_dispatch && state.pc == addresses->write_release_stage) {
            uint32_t slot = state.registers[DSP56300_REG_R1];
            ++release_writes;
            printf("  P:%04x writes release for X:%04x\n", state.pc, slot);
        }
        if (state.pc == trampoline + 2)
            return true;
        if (trace_updater && state.pc == 0x2e00) {
            entered_update_helper = true;
            return true;
        }
    }
    fprintf(stderr, "P:$%06x did not return; stopped at P:$%06x\n", routine, state.pc);
    return false;
}

static bool trace_cc64(Dsp56300Jit *dsp, unsigned value)
{
    uint32_t *x = memory[1];
    x[0x24] = 0xb00000;
    x[0x25] = 0x400000;
    x[0x26] = value << 16;

    bool entered_handler;
    if (!call_firmware(dsp, addresses->cc_dispatch, &entered_handler, NULL))
        return false;
    printf("CC64 %3u handler=%s part A value=%06x flag=%06x "
           "part B value=%06x flag=%06x\n", value,
           entered_handler ? "yes" : "no",
           x[part_a + pedal_value], x[part_a + pedal_flag],
           x[part_b + pedal_value], x[part_b + pedal_flag]);
    return entered_handler &&
           x[part_a + pedal_value] == value << 16 &&
           x[part_b + pedal_value] == value << 16 &&
           (x[part_a + pedal_flag] & 1) == (value != 0) &&
           (x[part_b + pedal_flag] & 1) == (value != 0);
}

static bool trace_update_headers(Dsp56300Jit *dsp)
{
    const unsigned headers[][9] = {
        {0, 0x1e, 0, 0, 0,    0, 0x5c, 0, 0},
        {0, 0x1e, 0, 0, 0x28, 0, 0x5c, 0, 0x28},
        {0, 0x27, 9, 0, 0,    0, 0x5c, 0, 0},
        {0, 0x27, 9, 0, 0x28, 0, 0x5c, 0, 0x28},
    };
    const unsigned expected_modes[] = {0, 0, 1, 0};
    const bool newer = addresses == &version_252;
    const unsigned parser = newer ? 0x24b7 : 0x24cc;
    const unsigned block_return = newer ? 0x252d : 0x2535;
    Dsp56300State initial_state;
    dsp56300_get_state(dsp, &initial_state);
    for (unsigned i = 0; i < sizeof(headers) / sizeof(headers[0]); ++i) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &initial_state);
        uint32_t *x = memory[1];
        uint32_t *input = x + 0xf212;
        input[0] = 0x3e0000;
        input[1] = 0x150000;
        input[2] = 0x7f0000;
        input[3] = 0x730000;
        for (unsigned j = 0; j < 9; ++j)
            input[4 + j] = headers[i][j] << 16;
        bool entered_handler;
        if (!call_firmware(dsp, parser, &entered_handler, NULL))
            return false;
        unsigned mode = input[4] >> 16;
        uint32_t return_word = memory[0][block_return];
        printf("raw mode=0 marker=%02x length=%u -> mode=%u dst=%06x block-end=%06x\n",
               headers[i][4], x[0x2e], mode, x[0x2d], return_word);
        if (mode != (newer ? expected_modes[i] : 0) || x[0x2d] != 0x2e00 ||
            x[0x2e] != (i < 2 ? 30u : 1191u) ||
            return_word != (mode == 0 ? 0x222e00u : 0x00000cu))
            return false;
    }
    return true;
}

static bool trace_update_packets(Dsp56300Jit *dsp, FILE *packets, FILE *helper)
{
    unsigned count = 0;
    int size;
    trace_updater = true;
    while ((size = fgetc(packets)) != EOF) {
        if (size < 6 || (count == 0 && size != 14) || entered_update_helper)
            return false;
        for (int i = 0; i < size; ++i) {
            int byte = fgetc(packets);
            if (byte == EOF)
                return false;
            memory[1][0xf212 + i] = (uint32_t)byte << 16;
        }
        bool entered_handler;
        if (!call_firmware(dsp, 0x24b7, &entered_handler, NULL))
            return false;
        ++count;
    }

    uint32_t word;
    for (unsigned i = 0; i < 397; ++i)
        if (!read_word(helper, &word) || word != memory[0][0x2e00 + i])
            return false;
    printf("%u packets, helper words exact: 397/397, write pointer P:$%04x, "
           "completion entered helper: %s\n", count, memory[1][0x2d],
           entered_update_helper ? "yes" : "no");
    return count == 13 && !ferror(packets) && memory[1][0x2d] == 0x2f8f;
}

static bool report_voices(unsigned allocated, unsigned newest_group,
                          bool newest_released, unsigned released)
{
    const uint32_t *x = memory[1];
    unsigned count = 0, release_count = 0;
    bool valid = true;
    while (count < voice_count && x[voice_list + count]) {
        uint32_t slot = x[voice_list + count];
        if (slot >= memory_words - 74)
            return false;
        for (unsigned previous = 0; previous < count; ++previous)
            valid &= x[voice_list + previous] != slot;
        bool in_release = x[slot + envelope_offsets[0]] == addresses->release_stage;
        for (unsigned i = 1; i < sizeof(envelope_offsets) / sizeof(envelope_offsets[0]); ++i)
            valid &= in_release == (x[slot + envelope_offsets[i]] == addresses->release_stage);
        if (count < newest_group)
            valid &= in_release == newest_released;
        if (in_release) {
            ++release_count;
        }
        printf(" %04x:%02x/%04x/%04x", slot, x[slot + 9] >> 16,
               x[slot + 56], x[slot + 62]);
        ++count;
    }
    printf(" [distinct voice slots: %u; releasing: %u]\n", count, release_count);
    return valid && count == allocated && release_count == released;
}

/* Only entries missed by the stock pedal-up scan remain deferred. */
static bool release_deferred_slots(Dsp56300Jit *dsp, struct voice_tracking *tracking)
{
    uint32_t *x = memory[1];
    for (unsigned voice = 0; voice < voice_count; ++voice) {
        if (tracking->state[voice] != deferred)
            continue;
        uint32_t slot = first_slot + voice * slot_stride;
        unsigned i = 0;
        while (i < voice_count && x[voice_list + i] && x[voice_list + i] != slot)
            ++i;
        if (i == voice_count || x[voice_list + i] != slot ||
            x[slot + 8] != part_a || x[slot + 9] != tracking->pitch[voice] << 16 ||
            x[slot + 10] != 0 || x[slot + 62] <= addresses->release_stage) {
            tracking->state[voice] = untracked;
            continue;
        }
        tracking->state[voice] = released_selectively;
        for (unsigned env = 0; env < sizeof(envelope_offsets) / sizeof(envelope_offsets[0]); ++env)
            x[slot + envelope_offsets[env]] = addresses->release_stage;
        x[slot + 19] = 0;
        Dsp56300State state;
        dsp56300_get_state(dsp, &state);
        state.registers[DSP56300_REG_R1] = slot;
        dsp56300_set_state(dsp, &state);
        bool entered_handler;
        if (!call_firmware(dsp, reorder_voice, &entered_handler, NULL))
            return false;
    }
    return true;
}

static bool consume_midi(Dsp56300Jit *dsp, uint32_t message, struct voice_tracking *tracking)
{
    uint32_t *x = memory[1];
    x[0x2b55] = 0x2c00;
    x[0x2b56] = 0x2c01;
    x[0x2c00] = message;
    printf("ring %06x\n", message);
    release_writes = 0;
    bool entered_handler;
    return call_firmware(dsp, addresses->consume_ring, &entered_handler, tracking);
}

static bool trace_notes(Dsp56300Jit *dsp, const unsigned pitches[4],
                        unsigned note_off_status, enum experiment experiment,
                        unsigned pedal_up_releases, bool pedal_up_releases_newest,
                        unsigned voices_per_strike)
{
    uint32_t note_off = note_off_status << 16;
    const uint32_t events[] = {
        0xb0407f,
        0x900064 | (pitches[0] << 8), note_off | (pitches[0] << 8),
        0x900064 | (pitches[1] << 8), note_off | (pitches[1] << 8),
        0x900064 | (pitches[2] << 8), note_off | (pitches[2] << 8),
        0x900064 | (pitches[3] << 8), 0xb04000, note_off | (pitches[3] << 8),
    };
    bool entered_handler;
    if (!call_firmware(dsp, addresses->init_voices, &entered_handler, NULL))
        return false;
    uint32_t *x = memory[1];
    /* P:$12B2 takes the unison voice count from part offset 58, bits 4–6. */
    if (x[0x841] != 0x7f)
        x[part_a + 58] = (voices_per_strike - 1) << 4;
    trace_dispatch = true;
    unsigned allocated = 0;
    struct voice_tracking tracking = {0};
    unsigned pitch_bitmap = part_a + deferred_pitches + (pitches[0] >> 4);
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        bool pedal_up = events[i] == 0xb04000;
        bool final_note_off = i == sizeof(events) / sizeof(events[0]) - 1;
        if (pedal_up && experiment == restore_pitch_bit) {
            x[pitch_bitmap] |= 1U << (pitches[0] & 15);
            puts("  experiment: restore the stock-cleared pitch bit");
        }
        if (!consume_midi(dsp, events[i], experiment == selective_release ? &tracking : NULL))
            return false;
        if (final_note_off && (experiment == selective_release || experiment == dsp_patch) &&
            release_writes != voices_per_strike) {
            fprintf(stderr, "final Note Off wrote release for %u voices, expected %u\n",
                    release_writes, voices_per_strike);
            return false;
        }
        if (pedal_up && experiment == selective_release &&
            !release_deferred_slots(dsp, &tracking)) {
            fprintf(stderr, "selective release experiment failed\n");
            return false;
        }
        if ((events[i] >> 16) == 0x90 && (events[i] & 0x7f))
            allocated += voices_per_strike;
        printf("  pedal=%06x bitmap=%06x voices (slot:note/stage/stage):",
               x[part_a + pedal_value], x[pitch_bitmap]);
        unsigned released = final_note_off ? allocated : pedal_up ? pedal_up_releases : 0;
        if (!report_voices(allocated, voices_per_strike,
                           final_note_off || (pedal_up && pedal_up_releases_newest), released)) {
            fprintf(stderr, "unexpected voice allocation or release at event %u\n", i);
            return false;
        }
    }
    trace_dispatch = false;
    return true;
}

static bool trace_slot_reuse(Dsp56300Jit *dsp)
{
    struct voice_tracking tracking = {0};
    struct voice_tracking *host_tracking = overlay_loaded ? NULL : &tracking;
    bool entered_handler;
    if (!call_firmware(dsp, addresses->init_voices, &entered_handler, NULL) ||
        !consume_midi(dsp, 0xb0407f, host_tracking) ||
        !consume_midi(dsp, 0x903c64, host_tracking) ||
        !consume_midi(dsp, 0x803c00, host_tracking) ||
        !consume_midi(dsp, 0x903c64, host_tracking) ||
        !consume_midi(dsp, 0xb04000, host_tracking) ||
        (host_tracking && !release_deferred_slots(dsp, host_tracking)))
        return false;

    if (memory[1][first_slot + 62] != addresses->release_stage)
        return false;
    for (unsigned pitch = 61; pitch < 61 + voice_count; ++pitch) {
        if (!consume_midi(dsp, 0x900064 | (pitch << 8), host_tracking))
            return false;
        if (memory[1][first_slot + 9] == pitch << 16) {
            trace_dispatch = true;
            bool returned = consume_midi(dsp, 0x800000 | (pitch << 8), host_tracking);
            trace_dispatch = false;
            printf("reused slot X:%04x for note %02x; release writes: %u\n",
                   first_slot, pitch, release_writes);
            return returned && release_writes == 1 &&
                   memory[1][first_slot + 62] == addresses->release_stage;
        }
    }
    fprintf(stderr, "expected the allocator to reuse X:%04x\n", first_slot);
    return false;
}

static bool trace_released_before_pedal_up(Dsp56300Jit *dsp)
{
    const uint32_t events[] = {0xb0407f, 0x903c64, 0x803c00, 0x903c50, 0x803c00};
    bool entered_handler;
    if (!call_firmware(dsp, addresses->init_voices, &entered_handler, NULL))
        return false;
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i)
        if (!consume_midi(dsp, events[i], NULL))
            return false;
    return report_voices(2, 0, false, 0) && consume_midi(dsp, 0xb04000, NULL) &&
           report_voices(2, 0, false, 2);
}

static bool trace_control_parity(Dsp56300Jit *dsp, const Dsp56300State *state,
                                 bool mono, bool arpeggiator)
{
    const uint32_t notes[] = {0xb0407f, 0x903c64, 0x803c00, 0x903c55,
                              0xb04000, 0x803c00};
    static uint32_t baseline[sizeof(notes) / sizeof(notes[0])][2][memory_words];
    printf("stock comparison: mono=%s arpeggiator=%s\n",
           mono ? "yes" : "no", arpeggiator ? "yes" : "no");
    for (unsigned patched = 0; patched <= 1; ++patched) {
        memcpy(memory, initial_memory, sizeof(memory));
        if (!patched) {
            memcpy(memory[0], stock_program, sizeof(stock_program));
            memory[2][0x153b] = 0x400da2;
        }
        dsp56300_set_state(dsp, state);
        bool entered_handler;
        if (!call_firmware(dsp, addresses->init_voices, &entered_handler, NULL))
            return false;
        memory[1][part_a + 58] = mono;
        memory[2][0x1780 + 65] = arpeggiator;
        for (unsigned event = 0; event < sizeof(notes) / sizeof(notes[0]); ++event) {
            if (!consume_midi(dsp, notes[event], NULL))
                return false;
            if (!patched && event == 3 &&
                ((mono && (!memory[1][voice_list] || memory[1][voice_list + 1])) ||
                 (arpeggiator && !memory[2][0x1780 + 67]))) {
                fprintf(stderr, "stock comparison did not exercise the requested mode\n");
                return false;
            }
            for (unsigned space = 1; space <= 2; ++space) {
                uint32_t *expected = baseline[event][space - 1];
                if (!patched) {
                    memcpy(expected, memory[space], sizeof(memory[space]));
                    continue;
                }
                for (unsigned word = 0; word < memory_words; ++word) {
                    if ((space == 1 && word >= 0x2fc5 && word < 0x2fc5 + voice_count) ||
                        (space == 2 && word == 0x153b))
                        continue;
                    if (expected[word] != memory[space][word]) {
                        fprintf(stderr, "%c:$%04x differs from stock after event %u: "
                                "%06x vs %06x\n", space == 1 ? 'X' : 'Y', word, event,
                                memory[space][word], expected[word]);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    bool require_fix = (argc == 3 || argc == 4) && strcmp(argv[2], "--require-fix") == 0;
    bool update_headers = argc == 3 && strcmp(argv[2], "--trace-update-headers") == 0;
    bool update_packets = argc == 5 && strcmp(argv[2], "--trace-update-packets") == 0;
    if (argc != 2 && !require_fix && !update_headers && !update_packets) {
        fprintf(stderr, "usage: %s section-2-word-view.bin "
                "[--require-fix [overlay.lod] | --trace-update-headers | "
                "--trace-update-packets packet-rows.bin helper-word-view.bin]\n",
                argv[0]);
        return EXIT_FAILURE;
    }
    FILE *file = fopen(argv[1], "rb");
    if (!file) {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    bool loaded = load_records(file);
    fclose(file);
    uint32_t cc64_entry = memory[2][0x153b];
    if (cc64_entry == (0x400000 | version_21.cc64))
        addresses = &version_21;
    if (cc64_entry == (0x400000 | version_252.cc64))
        addresses = &version_252;
    if (!loaded || !addresses || memory[0][addresses->cc_dispatch] != 0x57a500 ||
        memory[0][addresses->consume_ring] != 0x44f000 ||
        memory[0][addresses->init_voices] != 0x60f400 ||
        memory[0][addresses->release_voice] != 0x65f41b || memory[0][trampoline] != 0) {
        fprintf(stderr, "expected stock 2.1 or 2.5.2 DSP records\n");
        return EXIT_FAILURE;
    }

    /* A synthetic JSR outside the supplied program records. */
    memory[0][trampoline] = 0x0bf080;
    memory[0][trampoline + 1] = addresses->cc_dispatch;
    memcpy(stock_program, memory[0], sizeof(stock_program));
    if (argc == 4) {
        const struct { unsigned address, old_word; } hooks[] = {
            {0x0df7, 0x0d0dd4}, {0x0df8, 0x0af080}, {0x0df9, 0x00205a},
            {0x0f39, 0x200075}, {0x0f3a, 0x0e2f45},
            {0x0f75, 0x605b00}, {0x0f76, 0x445b00},
        };
        if (addresses != &version_252 || !(file = fopen(argv[3], "r"))) {
            fprintf(stderr, "expected a readable 2.5.2 DSP overlay\n");
            return EXIT_FAILURE;
        }
        bool seen[3][memory_words] = {0};
        char line[80], space, extra;
        unsigned offset, word, hook_count = 0;
        bool has_code = false, has_dispatch = false, valid = true;
        while (valid && fgets(line, sizeof(line), file)) {
            if (sscanf(line, " %c %x %x %c", &space, &offset, &word, &extra) != 3 ||
                offset >= memory_words || word > 0xffffff) {
                valid = false;
                break;
            }
            unsigned index = space == 'Y' ? 2 : 0;
            bool allowed = false;
            if (space == 'P' && offset >= 0x2f8f && offset < 0x3000) {
                has_code |= offset == 0x2f8f;
                allowed = memory[0][offset] == 0;
            } else if (space == 'P') {
                for (unsigned i = 0; i < sizeof(hooks) / sizeof(hooks[0]); ++i) {
                    if (offset == hooks[i].address && memory[0][offset] == hooks[i].old_word) {
                        allowed = true;
                        ++hook_count;
                    }
                }
            } else if (space == 'Y' && offset == 0x153b && word == 0x402f8f) {
                allowed = has_dispatch = true;
            }
            valid = allowed && !seen[index][offset];
            seen[index][offset] = true;
            memory[index][offset] = word;
        }
        valid &= !ferror(file);
        fclose(file);
        if (!valid || !has_dispatch || !has_code || hook_count != sizeof(hooks) / sizeof(hooks[0])) {
            fprintf(stderr, "unexpected DSP overlay word or missing hook\n");
            return EXIT_FAILURE;
        }
        overlay_loaded = true;
    }

    Dsp56300MemoryRegion regions[3];
    for (unsigned i = 0; i < 3; ++i) {
        regions[i] = (Dsp56300MemoryRegion){
            .start = 0,
            .end = memory_words - 1,
            .kind = DSP56300_REGION_BUFFER,
            .data.buffer = {.base = memory[i], .offset = 0},
        };
    }
    Dsp56300CreateInfo info = {
        .memory_map = {
            .p_regions = &regions[0], .p_count = 1,
            .x_regions = &regions[1], .x_count = 1,
            .y_regions = &regions[2], .y_count = 1,
        },
    };
    Dsp56300Jit *dsp = dsp56300_create(&info);
    if (!dsp)
        return EXIT_FAILURE;
    Dsp56300State state;
    dsp56300_get_state(dsp, &state);
    for (unsigned reg = DSP56300_REG_M0; reg <= DSP56300_REG_M7; ++reg)
        state.registers[reg] = 0xffffff;
    dsp56300_set_state(dsp, &state);

    const unsigned same_pitch[] = {60, 60, 60, 60};
    const unsigned different_pitches[] = {60, 62, 64, 67};
    memcpy(initial_memory, memory, sizeof(memory));
    if (update_headers) {
        bool passed = trace_update_headers(dsp);
        dsp56300_destroy(dsp);
        return passed ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (update_packets) {
        FILE *packets = fopen(argv[3], "rb");
        FILE *helper = fopen(argv[4], "rb");
        bool passed = addresses == &version_252 && packets && helper &&
                      trace_update_packets(dsp, packets, helper);
        if (packets)
            fclose(packets);
        if (helper)
            fclose(helper);
        dsp56300_destroy(dsp);
        return passed ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    bool passed = trace_cc64(dsp, 127) && trace_cc64(dsp, 0) &&
                  trace_notes(dsp, same_pitch, 0x80, require_fix ? dsp_patch : stock,
                              require_fix ? 3 : 0, false, 1);
    if (require_fix) {
        const struct {
            const unsigned *pitches;
            unsigned note_off_status;
            unsigned voices_per_strike;
            unsigned split_point;
        } controls[] = {
            {same_pitch, 0x90, 1, 0},
            {different_pitches, 0x80, 1, 0},
            {same_pitch, 0x80, 2, 0},
            {same_pitch, 0x80, 2, 0x7f},
            {same_pitch, 0x80, 1, 64},
            {different_pitches, 0x80, 1, 64},
        };
        for (unsigned i = 0; passed && i < sizeof(controls) / sizeof(controls[0]); ++i) {
            unsigned voices = controls[i].voices_per_strike;
            memcpy(memory, initial_memory, sizeof(memory));
            dsp56300_set_state(dsp, &state);
            memory[1][0x841] = controls[i].split_point;
            passed = trace_notes(dsp, controls[i].pitches, controls[i].note_off_status,
                                 dsp_patch, 3 * voices, false, voices);
        }
        if (passed) {
            memcpy(memory, initial_memory, sizeof(memory));
            dsp56300_set_state(dsp, &state);
            passed = trace_released_before_pedal_up(dsp);
        }
        if (passed) {
            memcpy(memory, initial_memory, sizeof(memory));
            dsp56300_set_state(dsp, &state);
            passed = trace_slot_reuse(dsp);
        }
        if (passed)
            passed = trace_control_parity(dsp, &state, true, false) &&
                     trace_control_parity(dsp, &state, false, true);
        dsp56300_destroy(dsp);
        return passed ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        passed = trace_notes(dsp, different_pitches, 0x80, stock, 3, false, 1);
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        passed = trace_notes(dsp, same_pitch, 0x90, stock, 0, false, 1);
    }
    if (addresses == &version_21) {
        dsp56300_destroy(dsp);
        return passed ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        passed = trace_notes(dsp, same_pitch, 0x80, restore_pitch_bit, 4, true, 1);
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        puts("experiment: selectively release the three earlier slots");
        passed = trace_notes(dsp, same_pitch, 0x80, selective_release, 3, false, 1);
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        puts("experiment: different-pitch control with voice tracking");
        passed = trace_notes(dsp, different_pitches, 0x80, selective_release, 3, false, 1);
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        puts("experiment: two DSP voices per strike");
        passed = trace_notes(dsp, same_pitch, 0x80, selective_release, 6, false, 2);
    }
    if (passed) {
        memcpy(memory, initial_memory, sizeof(memory));
        dsp56300_set_state(dsp, &state);
        puts("experiment: allocator reuses a selectively released slot");
        passed = trace_slot_reuse(dsp);
    }
    dsp56300_destroy(dsp);
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
