/* Trace the 2.5.2 installer, cold boot, and application startup offline. */
#include "dsp56300.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    memory_words = 0x16000,
    helper_entry = 0x2e00,
    main_base = 0xd000,
    main_words = 89376 / 3,
    checksum_end = 0x14451,
    page_buffer = 0xc000,
    page_words = 176,
    nand_write = 0x2e72,
    boot_entry = 0x100,
    boot_header_offset = 0x27f + 0x1756,
    boot_words = 206,
    boot_nand_read = 0x2fb2,
    record_offset = 0x8283,
    dsp_page_count = 106,
    overlay_start = 0x2f8f,
    overlay_words = 109,
    overlay_staging = 0xc700,
    marker_start = 0x2fc5,
    marker_count = 24,
    boot_copy = 0x2f18,
    io_base = 0xffff80,
    timer_control = 0xffff8b - io_base,
    dma_source = 0xffffef - io_base,
    nand_data = 0xfffff5 - io_base,
};

static uint32_t memory[3][memory_words];
static uint32_t section[main_words];
static uint32_t nand_pages[dsp_page_count][page_words];
static uint32_t io[2][128];

static bool read_words(const char *path, uint32_t *destination, unsigned words)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        return false;
    }
    for (unsigned i = 0; i < words; ++i) {
        unsigned char bytes[3];
        if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) {
            fclose(file);
            return false;
        }
        destination[i] = (uint32_t)bytes[0] << 16 | (uint32_t)bytes[1] << 8 | bytes[2];
    }
    bool exact = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return exact;
}

static void start_at(Dsp56300Jit *dsp, uint32_t pc)
{
    Dsp56300State state;
    dsp56300_reset(dsp);
    dsp56300_get_state(dsp, &state);
    state.pc = pc;
    for (unsigned reg = DSP56300_REG_M0; reg <= DSP56300_REG_M7; ++reg)
        state.registers[reg] = 0xffffff;
    dsp56300_set_state(dsp, &state);
}

static bool trace_checksum(Dsp56300Jit *dsp, const char *label, unsigned mutated_word,
                           uint32_t expected_pc)
{
    start_at(dsp, helper_entry);
    if (mutated_word)
        memory[2][mutated_word] ^= 1;
    Dsp56300State state;
    for (unsigned step = 0; step < 40000; ++step) {
        dsp56300_step(dsp);
        dsp56300_get_state(dsp, &state);
        if (state.pc == 0x2e13 || state.pc == 0x2e16)
            break;
    }
    if (mutated_word)
        memory[2][mutated_word] ^= 1;
    printf("%s: stopped at P:$%04x, expected P:$%04x\n", label, state.pc, expected_pc);
    return state.pc == expected_pc;
}

static bool trace_pages(Dsp56300Jit *dsp, uint32_t entry, uint32_t exit,
                        unsigned source, unsigned first_page, unsigned page_count,
                        bool capture)
{
    start_at(dsp, entry);
    unsigned copied = 0;
    Dsp56300State state;
    for (unsigned step = 0; step < 1000000; ++step) {
        dsp56300_step(dsp);
        dsp56300_get_state(dsp, &state);
        if (state.pc == exit)
            break;
        if (state.pc != nand_write)
            continue;
        if (copied >= page_count || state.registers[DSP56300_REG_R5] != first_page + copied)
            return false;
        for (unsigned word = 0; word < page_words; ++word) {
            if (memory[1][page_buffer + word] != memory[2][source + copied * page_words + word])
                return false;
        }
        if (capture)
            memcpy(nand_pages[copied], &memory[1][page_buffer], sizeof(nand_pages[copied]));
        ++copied;
    }
    uint32_t end = state.registers[DSP56300_REG_R2];
    printf("staged %u pages starting at page $%03x, Y:$%05x through Y:$%05x exclusive\n",
           copied, first_page, source, end);
    return copied == page_count && state.pc == exit && end == source + page_count * page_words;
}

static bool compare_boot_records(unsigned expected_pages, bool staged_overlay)
{
    unsigned index = record_offset / 3;
    unsigned records = 0;
    bool copied_overlay = false;
    while (index + 3 <= main_words) {
        unsigned space = section[index++];
        unsigned count = section[index++];
        unsigned address = section[index++];
        if (space == 0x100 && count == 0x100 && address == 0x100) {
            unsigned words_read = index - record_offset / 3;
            printf("cold boot: %u records from %u pages, entered P:$010d\n", records,
                   expected_pages);
            return (words_read + page_words - 1) / page_words == expected_pages &&
                   copied_overlay == staged_overlay;
        }
        if (space >= 3 || !count || address >= memory_words ||
            count > memory_words - address || count > main_words - index)
            return false;
        bool staging_record = staged_overlay && space == 2 && address == overlay_staging;
        if (staging_record) {
            if (count != overlay_words)
                return false;
            copied_overlay = true;
        }
        for (unsigned word = 0; word < count; ++word) {
            unsigned target = address + word;
            uint32_t expected = section[index + word];
            unsigned destination = space;
            if (staging_record) {
                if (memory[2][target] != 0) {
                    fprintf(stderr, "boot copy did not clear Y:$%04x\n", target);
                    return false;
                }
                destination = 0;
                target = overlay_start + word;
            } else if (staged_overlay && space == 0 && target == 1) {
                expected = 0x010d;
            }
            if (memory[destination][target] != expected) {
                fprintf(stderr, "boot mismatch at %c:$%04x\n", "PXY"[destination], target);
                return false;
            }
        }
        index += count;
        ++records;
    }
    return false;
}

static bool trace_cold_boot(Dsp56300Jit *dsp, bool staged_overlay)
{
    const unsigned header = boot_header_offset / 3;
    /* MCU triples begin one byte into a section-view word. */
    uint32_t bootstrap[boot_words + 2];
    for (unsigned word = 0; word < boot_words + 2; ++word)
        bootstrap[word] = ((section[header + word] << 8) & 0xffffff) |
                          (section[header + word + 1] >> 16);
    if (bootstrap[0] != boot_words || bootstrap[1] != boot_entry)
        return false;
    memset(memory, 0, sizeof(memory));
    memcpy(&memory[0][boot_entry], &bootstrap[2], boot_words * sizeof(uint32_t));
    if (memory[0][0x180] != 0x28001b)
        return false;
    /* Relocation copies this stub into P:$2FB2. Feed its NAND page from the
       stock installer's captured staging buffer, then let the DSP return. */
    memory[0][0x180] = 0x00000c;
    start_at(dsp, boot_entry);
    bool relocated = false;
    bool entered_copy = false;
    unsigned pages = 0;
    Dsp56300State state;
    for (unsigned step = 0; step < 1000000; ++step) {
        dsp56300_get_state(dsp, &state);
        if (state.pc == 0x2f5e)
            relocated = true;
        if (state.pc == boot_copy)
            entered_copy = true;
        if (relocated && state.pc == 0x010d) {
            if (entered_copy != staged_overlay) {
                fputs("unexpected cold-boot copy stub execution\n", stderr);
                return false;
            }
            for (unsigned slot = 0; slot < marker_count; ++slot) {
                if (memory[1][marker_start + slot] != 0) {
                    fputs("voice marker range is not clear at cold boot\n", stderr);
                    return false;
                }
            }
            return compare_boot_records(pages, staged_overlay);
        }
        if (!entered_copy && state.pc == 0x2fdc &&
            state.registers[DSP56300_REG_R7] >= 0x2f5e &&
            state.registers[DSP56300_REG_R7] < 0x3000) {
            fprintf(stderr, "program record would overwrite live loader at P:$%04x\n",
                    state.registers[DSP56300_REG_R7]);
            return false;
        }
        if (state.pc == boot_nand_read) {
            if (pages >= dsp_page_count || state.registers[DSP56300_REG_R5] != pages ||
                state.registers[DSP56300_REG_R0] != page_buffer) {
                fprintf(stderr, "unexpected NAND read: R5=$%04x R0=$%04x after %u pages\n",
                        state.registers[DSP56300_REG_R5], state.registers[DSP56300_REG_R0], pages);
                return false;
            }
            memcpy(&memory[1][page_buffer], nand_pages[pages], sizeof(nand_pages[pages]));
            ++pages;
        }
        dsp56300_step(dsp);
    }
    fprintf(stderr, "cold boot stalled at P:$%04x after %u pages\n", state.pc, pages);
    return false;
}

static bool trace_application(Dsp56300Jit *dsp, bool staged_overlay)
{
    const uint32_t events[] = {0xb0407f, 0x903c64, 0x803c00, 0x903c64, 0x803c00,
                               0x903c64, 0x803c00, 0x903c64, 0xb04000, 0x803c00};
    uint32_t *x = memory[1];
    unsigned last_irq = 0, requests = 0, nand_byte = 0, tick = 0;
    Dsp56300State state;
    for (unsigned step = 0; step < 12000000; ++step) {
        dsp56300_get_state(dsp, &state);
        /* Drive the storage timer and let the original interrupt handler run. */
        if (state.pc == 0x19bf)
            io[0][timer_control] |= 1u << 12;
        if (io[0][timer_control] == 0x300065 && step > last_irq + 64 &&
            !(state.registers[DSP56300_REG_SR] & 0x300)) {
            unsigned vector = 0x58 / 2;
            state.interrupts.pending_bits[0] |= 1ull << vector;
            state.interrupts.ipl[vector] = 1;
            dsp56300_set_state(dsp, &state);
            last_irq = step;
        }
        if (state.pc == 0x1a54) {
            if (requests++ == 0 && (x[0x2918] != 0x360 || x[0x2917] != 528)) {
                fputs("unexpected first application NAND request\n", stderr);
                return false;
            }
            nand_byte = 0;
        }
        if (state.pc == 0x1b49) {
            /* Empty bad-block table first, erased bytes for the remaining reads. */
            io[1][nand_data] = requests == 1 && nand_byte % 3 == 0 ? 0x7f : 0xff;
            ++nand_byte;
        }
        if (state.pc == 0x181 && tick >= 8 && (tick - 8) % 4 == 0) {
            unsigned event = (tick - 8) / 4;
            if (event < sizeof(events) / sizeof(events[0])) {
                /* Synthetic channel and arp settings; erased NAND is not a preset. */
                x[0x75e] |= 1;
                memory[2][0x1780 + 65] = 0;
                x[0x2b55] = 0x2c00;
                x[0x2b56] = 0x2c01;
                x[0x2c00] = events[event];
            }
        }
        if (state.pc == 0x185) {
            /* Observe after MIDI dispatch and before rendering the next buffer. */
            if (tick == 40) {
                unsigned releasing = 0;
                for (unsigned voice = 0; voice < 4; ++voice) {
                    unsigned slot = 0xc500 + voice * 0x106;
                    if (x[0x6d2 + 3 - voice] != slot || x[slot + 9] != 0x3c0000 ||
                        (voice == 3 && x[slot + 62] <= 0x1776)) {
                        fputs("expected four C4 slots with the newest still gated at pedal-up\n",
                              stderr);
                        return false;
                    }
                    releasing += x[slot + 62] == 0x1776;
                }
                printf("application pedal-up: %u of 3 older voices releasing; newest gated\n",
                       releasing);
                if (releasing != (staged_overlay ? 3u : 0u))
                    return false;
            }
            if (tick == 44) {
                if (x[0xc812 + 62] != 0x1776) {
                    fputs("newest voice failed to release on final Note Off\n", stderr);
                    return false;
                }
                printf("application final Note Off released newest voice after %u audio iterations\n",
                       tick);
                return true;
            }
            io[0][dma_source] = x[5] ^ 0x20;
            ++tick;
        }
        dsp56300_step(dsp);
    }
    fprintf(stderr, "application stalled at P:$%04x after %u audio iterations\n", state.pc, tick);
    return false;
}

int main(int argc, char **argv)
{
    bool startup = argc > 3 && strcmp(argv[argc - 1], "--startup") == 0;
    int boot_argc = argc - startup;
    bool staged_overlay = boot_argc == 4 && strcmp(argv[3], "--staged-overlay") == 0;
    if (boot_argc != 3 && !staged_overlay) {
        fprintf(stderr, "usage: %s section-2-word-view.bin section-3-word-view.bin "
                "[--staged-overlay] [--startup]\n",
                argv[0]);
        return EXIT_FAILURE;
    }
    if (!read_words(argv[1], section, main_words) ||
        !read_words(argv[2], &memory[0][helper_entry], 399) ||
        memory[0][helper_entry] != 0x221700 || memory[0][nand_write] != 0x60f400) {
        fputs("expected stock 2.5.2 section 2 and final helper words\n", stderr);
        return EXIT_FAILURE;
    }
    memcpy(&memory[2][main_base], section, sizeof(section));

    Dsp56300MemoryRegion regions[3][2] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        regions[i][0] = (Dsp56300MemoryRegion){
            .start = 0, .end = memory_words - 1, .kind = DSP56300_REGION_BUFFER,
            .data.buffer = {.base = memory[i]},
        };
    }
    for (unsigned i = 0; i < 2; ++i) {
        regions[i + 1][1] = (Dsp56300MemoryRegion){
            .start = io_base,
            .end = 0xffffff,
            .kind = DSP56300_REGION_BUFFER,
            .data.buffer = {.base = io[i]},
        };
    }
    Dsp56300CreateInfo info = {
        .memory_map = {
            .p_regions = regions[0], .p_count = 1,
            .x_regions = regions[1], .x_count = 1 + startup,
            .y_regions = regions[2], .y_count = 1 + startup,
        },
    };
    Dsp56300Jit *dsp = dsp56300_create(&info);
    if (!dsp)
        return EXIT_FAILURE;

    bool passed = trace_checksum(dsp, "stock", 0, 0x2e16) &&
                  trace_checksum(dsp, "first word outside checksum", checksum_end, 0x2e16) &&
                  trace_checksum(dsp, "last word inside checksum", checksum_end - 1, 0x2e13);

    /* Capture real DSP pages for the cold boot. Use distinct source words
       for the second pass to expose skipped or duplicated staging bytes. */
    memory[0][nand_write] = 0x00000c;
    passed = passed && trace_pages(dsp, 0x2e1c, 0x2e33, 0xfb81, 0, dsp_page_count, true);
    for (unsigned word = main_base; word < memory_words; ++word)
        memory[2][word] = word;
    passed = passed && trace_pages(dsp, 0x2e33, 0x2e4b, main_base, 0x320, 64, false) &&
              trace_cold_boot(dsp, staged_overlay);
    if (passed && startup)
        passed = trace_application(dsp, staged_overlay);
    dsp56300_destroy(dsp);
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
