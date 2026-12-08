// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026 Sam Demeulemeester.

#include "cpuinfo.h"
#include "tsc.h"
#include "heap.h"
#include "hwctrl.h"
#include "memctrl.h"
#include "memsize.h"
#include "pmem.h"
#include "rtc.h"
#include "serial.h"
#include "smbios.h"
#include "smp.h"
#include "spd.h"
#include "usbhcd.h"
#include "usbmsd.h"
#include "fat32.h"

#if defined(__x86_64__)
#include "cpuid.h"
#include "pci.h"
#endif

#include "config.h"

#include "display.h"
#include "error.h"
#include "test.h"
#include "tests.h"

#include "string.h"
#include "unistd.h"

#include "reports.h"

#include "build_version.h"

//------------------------------------------------------------------------------
// Constants
//------------------------------------------------------------------------------

#define RESULTS_BUF_SIZE    16384

// Longest events CSV line: run_id 8, pass 10, test 3, cpu 3, address 18,
// expected/actual/xor 3 x 18, error_type 4, word_bits 2, 9 commas, CRLF = 113.
#define EVENTS_LINE_MAX     120
#define EVENTS_BUF_SIZE     (128 + ERROR_EVENT_MAX * EVENTS_LINE_MAX)

#define POP_R       3
#define POP_C       21
#define POP_W       38
#define POP_LI      (POP_C + 5)

#define MILLISEC    1000

#define SERIAL_LOG_INTERVAL     10  // Seconds between serial log progress lines.

#if defined(__x86_64__)
#define SLOG_ARCH   "x64"
#elif defined(__i386__)
#define SLOG_ARCH   "x32"
#elif defined(__loongarch_lp64)
#define SLOG_ARCH   "la64"
#elif defined(__aarch64__)
#define SLOG_ARCH   "arm64"
#endif

//------------------------------------------------------------------------------
// Private Functions
//------------------------------------------------------------------------------

// Minimal buffer printf supporting %s, %i, %u, %x with field width.
// %u and %x consume a uintptr_t argument - cast at every call site: on x86_64
// the upper half of a default-promoted 32-bit vararg register is undefined.

static char *buf_end;
static char run_filename[12];

static char *buf_append_char(char *pos, char c)
{
    if (pos < buf_end) {
        *pos = c;
    }
    return pos + 1;
}

static char *buf_append_str(char *pos, const char *s)
{
    while (*s) {
        pos = buf_append_char(pos, *s++);
    }
    return pos;
}

static char *buf_append_uint(char *pos, uintptr_t value, int base, int min_width)
{
    char digits[20];
    int len = 0;

    if (value == 0) {
        digits[len++] = '0';
    } else {
        while (value > 0) {
            int d = value % base;
            digits[len++] = d < 10 ? '0' + d : 'a' + d - 10;
            value /= base;
        }
    }

    // Pad with leading zeros.
    while (len < min_width) {
        digits[len++] = '0';
    }

    // Output in reverse.
    for (int i = len - 1; i >= 0; i--) {
        pos = buf_append_char(pos, digits[i]);
    }
    return pos;
}

static char *buf_append_int(char *pos, int value, int min_width)
{
    if (value < 0) {
        pos = buf_append_char(pos, '-');
        value = -value;
        if (min_width > 0) min_width--;
    }
    return buf_append_uint(pos, value, 10, min_width);
}

static char *buf_vprintf(char *pos, const char *fmt, va_list args)
{
    while (*fmt) {
        if (*fmt != '%') {
            pos = buf_append_char(pos, *fmt++);
            continue;
        }
        fmt++;

        // Parse width.
        int width = 0;
        bool pad_zero = (*fmt == '0');
        if (pad_zero) fmt++;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }

        switch (*fmt) {
          case 's':
            pos = buf_append_str(pos, va_arg(args, const char *));
            break;
          case 'i':
            pos = buf_append_int(pos, va_arg(args, int), pad_zero ? width : 1);
            break;
          case 'u':
            pos = buf_append_uint(pos, va_arg(args, uintptr_t), 10, pad_zero ? width : 1);
            break;
          case 'x':
            pos = buf_append_uint(pos, va_arg(args, uintptr_t), 16, pad_zero ? width : 1);
            break;
          case '%':
            pos = buf_append_char(pos, '%');
            break;
          default:
            pos = buf_append_char(pos, *fmt);
            break;
        }
        if (*fmt) fmt++;
    }

    return pos;
}

static char *buf_printf(char *pos, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    pos = buf_vprintf(pos, fmt, args);
    va_end(args);
    return pos;
}

// Extract the description text from between the brackets, trailing spaces trimmed.
static int test_desc_text(int n, const char **text)
{
    const char *start = test_list[n].description;
    if (*start == '[') start++;
    int len = 0;
    while (start[len] && start[len] != ']') len++;
    while (len > 0 && start[len - 1] == ' ') len--;
    *text = start;
    return len;
}

#if defined(__x86_64__)
static uint32_t read_matisse_df(unsigned function, unsigned reg, int instance)
{
    // DF3 FICAA/FICAD. A negative instance selects a broadcast read.
    uint32_t selector = (function << 11) | reg;
    if (instance >= 0) {
        selector |= ((uint32_t)instance << 16) | 1;
    }
    pci_config_write32(0, 0x18, 4, 0x5c, selector);
    return pci_config_read32(0, 0x18, 4, 0x98);
}

static char *format_matisse_ppr_snapshot(char *pos)
{
    if (strncmp(cpuid_info.vendor_id.str, "AuthenticAMD", sizeof("AuthenticAMD")) ||
        cpuid_info.version.raw[0] != 0x00870f10 || (cpuid_info.flags.raw[1] >> 31)) {
        return pos;
    }

    int spd_count = 0;
    const spd_info *dimm = NULL;
    for (int i = 0; i < MAX_SPD_SLOT; i++) {
        if (spd_slot_cache[i].isValid) {
            spd_count++;
            dimm = &spd_slot_cache[i];
        }
    }
    if (dmi_num_memory_devices != 1 || spd_count > 1) {
        return buf_printf(pos, "PPR register snapshot: one DIMM required (SMBIOS %i, SPD %i)\r\n",
                          dmi_num_memory_devices, spd_count);
    }
    if (pci_config_read16(0, 0, 0, 0) != 0x1022 || pci_config_read16(0, 0x18, 4, 0) != 0x1022) {
        return buf_printf(pos, "PPR register snapshot: AMD PCI functions unavailable\r\n");
    }

    pos = buf_printf(pos, "\r\nPPR register snapshot v2 (Matisse, CPUID 0x%08x)\r\n",
                     (uintptr_t)cpuid_info.version.raw[0]);
    pos = buf_printf(pos, "PPR DIMM inventory: SMBIOS %i, SPD %i\r\n", dmi_num_memory_devices, spd_count);
    if (dimm && !strncmp(dimm->type, "DDR4", sizeof("DDR4"))) {
        pos = buf_printf(pos, "PPR DDR4 SPD slot %i byte 9: 0x%02x (%s)\r\n", dimm->slot_num,
                         (uintptr_t)dimm->ddr4_ppr, !enable_spd_crc ? "CRC unchecked" :
                         dimm->hasBadCRC ? "bad CRC" : "CRC valid");
    }

    // Dump the whole UMC address-map window (base/mask, AddrCfg, AddrSel, column/rank
    // selects, hashes) rather than guessing which offsets row decoding needs.
    uint32_t saved_smn = pci_config_read32(0, 0, 0, 0x60);
    for (unsigned channel = 0; channel < 2; channel++) {
        uint32_t base = 0x50000 + (channel << 20);
        for (unsigned row = 0; row < 0x200; row += 0x20) {
            pos = buf_printf(pos, "SMN 0x%08x:", (uintptr_t)(base + row));
            for (unsigned reg = row; reg < row + 0x20; reg += 4) {
                pos = buf_printf(pos, " %08x", (uintptr_t)amd_smn_read(base + reg));
            }
            pos = buf_printf(pos, "\r\n");
        }
        pos = buf_printf(pos, "SMN 0x%08x = 0x%08x\r\n",
                         (uintptr_t)(base + 0xdf4), (uintptr_t)amd_smn_read(base + 0xdf4));
    }
    pci_config_write32(0, 0, 0, 0x60, saved_smn);

    uint32_t saved_df = pci_config_read32(0, 0x18, 4, 0x5c);
    pos = buf_printf(pos, "DF broadcast F0 0x104 = 0x%08x\r\n", (uintptr_t)read_matisse_df(0, 0x104, -1));
    pos = buf_printf(pos, "DF broadcast F0 0x3f8 = 0x%08x\r\n", (uintptr_t)read_matisse_df(0, 0x3f8, -1));
    for (int instance = 0; instance < 2; instance++) {
        static const uint16_t map_offsets[] = { 0x110, 0x114, 0x118, 0x11c, 0x1b4 };
        for (unsigned i = 0; i < sizeof(map_offsets) / sizeof(map_offsets[0]); i++) {
            unsigned reg = map_offsets[i];
            pos = buf_printf(pos, "DF instance %i F0 0x%03x = 0x%08x\r\n", instance,
                             (uintptr_t)reg, (uintptr_t)read_matisse_df(0, reg, instance));
        }
        pos = buf_printf(pos, "DF instance %i F1 0x20c = 0x%08x\r\n", instance,
                         (uintptr_t)read_matisse_df(1, 0x20c, instance));
    }
    pos = buf_printf(pos, "DF broadcast F1 0x208 = 0x%08x\r\n", (uintptr_t)read_matisse_df(1, 0x208, -1));
    pos = buf_printf(pos, "DF broadcast F1 0x20c = 0x%08x\r\n", (uintptr_t)read_matisse_df(1, 0x20c, -1));
    pci_config_write32(0, 0x18, 4, 0x5c, saved_df);
    return buf_printf(pos, "End PPR register snapshot\r\n");
}
#endif

static int format_results(char *buf, int bufsize, const char *events_name, const char *pages_name, const char *cells_name, bool automatic)
{
    buf_end = buf + bufsize - 1;
    char *pos = buf;

    pos = buf_printf(pos, "Memtest86+ v" MT_VERSION " Report\r\n");
    pos = buf_printf(pos, "=======================\r\n\r\n");

    // Date & time from RTC (x86 ISA CMOS only).
    rtc_time_t now;
    if (rtc_get_time(&now)) {
        pos = buf_printf(pos, "Date: %04i-%02i-%02i %02i:%02i:%02i\r\n",
                         now.year, now.month, now.day, now.hour, now.min, now.sec);
        pos = buf_printf(pos, "\r\n");
    }

    pos = buf_printf(pos, "Run Settings:\r\n");
    pos = buf_printf(pos, "  Address range (bytes, upper exclusive): 0x%x000 - 0x%x000\r\n",
                     pm_limit_lower, pm_limit_upper);
    pos = buf_printf(pos, "  Full range: %s\r\n",
                     pm_limit_lower == 0 && pm_limit_upper == pm_map[pm_map_size - 1].end ? "yes" : "no");
    pos = buf_printf(pos, "  Enabled tests:");
    for (int i = 0; i < NUM_TEST_PATTERNS; i++) {
        if (test_list[i].enabled) pos = buf_printf(pos, " %i", i);
    }
    pos = buf_printf(pos, "\r\n  CPU sequencing mode: %s\r\n",
                     cpu_mode == PAR ? "parallel" : cpu_mode == SEQ ? "sequential" : "single CPU");
    pos = buf_printf(pos, "  Passes completed: %i\r\n  Save: %s\r\n\r\n",
                     pass_num, automatic ? "automatic" : "manual");

    // System info.
    if (cpu_model) {
        pos = buf_printf(pos, "CPU: %s\r\n", cpu_model);
    }

    // Motherboard (DMI) info.
    const char *board_mfg, *board_prod;
    get_smbios_board_info(&board_mfg, &board_prod);
    if (board_mfg && board_prod) {
        pos = buf_printf(pos, "Motherboard: %s %s\r\n", board_mfg, board_prod);
    }

    const char *system_serial, *baseboard_serial;
    get_smbios_serial_info(&system_serial, &baseboard_serial);
    if (system_serial) {
        pos = buf_printf(pos, "System Serial: %s\r\n", system_serial);
    }
    if (baseboard_serial) {
        pos = buf_printf(pos, "Baseboard Serial: %s\r\n", baseboard_serial);
    }

    pos = buf_printf(pos, "Memory: %u MB\r\n", (uintptr_t)(num_pm_pages / 256));

    // IMC or RAM spec line.
    if (imc.freq) {
        if (imc.type[3] == '5') {
            pos = buf_printf(pos, "IMC: %s-%u / CAS %u%s-%u-%u-%u\r\n",
                             imc.type, (uintptr_t)imc.freq, (uintptr_t)imc.tCL,
                             imc.tCL_dec ? ".5" : "",
                             (uintptr_t)imc.tRCD, (uintptr_t)imc.tRP, (uintptr_t)imc.tRAS);
        } else {
            pos = buf_printf(pos, "IMC: %uMHz (%s-%u) CAS %u%s-%u-%u-%u\r\n",
                             (uintptr_t)(imc.freq / 2), imc.type, (uintptr_t)imc.freq,
                             (uintptr_t)imc.tCL, imc.tCL_dec ? ".5" : "",
                             (uintptr_t)imc.tRCD, (uintptr_t)imc.tRP, (uintptr_t)imc.tRAS);
        }
    } else if (ram.freq > 0 && ram.tCL > 0) {
        if (ram.freq <= 166) {
            pos = buf_printf(pos, "RAM: %uMHz (%s PC%u) CAS %u-%u-%u-%u\r\n",
                             (uintptr_t)ram.freq, ram.type, (uintptr_t)ram.freq,
                             (uintptr_t)ram.tCL,
                             (uintptr_t)ram.tRCD, (uintptr_t)ram.tRP, (uintptr_t)ram.tRAS);
        } else {
            pos = buf_printf(pos, "RAM: %uMHz (%s-%u) CAS %u%s-%u-%u-%u\r\n",
                             (uintptr_t)(ram.freq / 2), ram.type, (uintptr_t)ram.freq,
                             (uintptr_t)ram.tCL, ram.tCL_dec ? ".5" : "",
                             (uintptr_t)ram.tRCD, (uintptr_t)ram.tRP, (uintptr_t)ram.tRAS);
        }
    }

    pos = buf_printf(pos, "\r\n");

    // SPD information (from boot-time cache).
    pos = buf_printf(pos, "Memory SPD Information:\r\n");
    bool found_spd = false;
    for (int i = 0; i < MAX_SPD_SLOT; i++) {
        const spd_info *spdi = &spd_slot_cache[i];
        if (!spdi->isValid) continue;

        found_spd = true;
        pos = buf_printf(pos, "  Slot %i: %u MB %s-%u",
                         spdi->slot_num, (uintptr_t)spdi->module_size,
                         spdi->type, (uintptr_t)spdi->freq);

        if (spdi->hasBadCRC) {
            pos = buf_printf(pos, " [BAD CRC]");
        }

        if (spdi->hasECC) {
            pos = buf_printf(pos, " ECC");
        }

        const char *mfg = get_jep106_name(spdi->jedec_code);
        if (mfg) {
            pos = buf_printf(pos, " - %s", mfg);
        } else if (spdi->jedec_code != 0) {
            pos = buf_printf(pos, " - Unknown (0x%x)", (uintptr_t)spdi->jedec_code);
        }

        if (spdi->sku[0]) {
            pos = buf_printf(pos, " %s", spdi->sku);
        }

        pos = buf_printf(pos, "\r\n");
    }
    if (!found_spd) {
        pos = buf_printf(pos, "  No SPD data available\r\n");
    }
    pos = buf_printf(pos, "\r\n");

    // Per-test results.
    pos = buf_printf(pos, "Per-Test Results:\r\n");
    for (int i = 0; i < NUM_TEST_PATTERNS; i++) {
        if (!test_list[i].enabled) {
            continue;
        }
        const char *start;
        int len = test_desc_text(i, &start);

        pos = buf_printf(pos, "  Test %02i: [", i);
        for (int j = 0; j < len; j++) {
            pos = buf_append_char(pos, start[j]);
        }
        for (int j = len; j < 38; j++) {
            pos = buf_append_char(pos, ' ');
        }
        pos = buf_printf(pos, "]  Errors: %i\r\n", test_list[i].errors);
    }
    pos = buf_printf(pos, "\r\n");

    // Test summary.
    pos = buf_printf(pos, "Passes completed: %i\r\n", pass_num);
    pos = buf_printf(pos, "Errors: %u\r\n", (uintptr_t)error_count);
    pos = buf_printf(pos, "ECC Errors: %u\r\n", (uintptr_t)error_count_cecc);
    pos = buf_printf(pos, "\r\n");

    // Elapsed time.
    int elapsed_secs = 0;
    if (clks_per_msec > 0 && run_start_time > 0) {
        elapsed_secs = (int)((get_tsc() - run_start_time) / (1000 * (uint64_t)clks_per_msec));
    }
    int el_hours = elapsed_secs / 3600;
    int el_mins  = (elapsed_secs % 3600) / 60;
    int el_secs  = elapsed_secs % 60;

    // Status.
    if (pass_num == 0) {
        pos = buf_printf(pos, "Final Result: In progress (running for %02i:%02i:%02i)\r\n",
                         el_hours, el_mins, el_secs);
    } else if (error_count == 0) {
        pos = buf_printf(pos, "Final Result: PASS (running for %02i:%02i:%02i)\r\n",
                         el_hours, el_mins, el_secs);
    } else {
        pos = buf_printf(pos, "Final Result: FAIL (running for %02i:%02i:%02i)\r\n",
                         el_hours, el_mins, el_secs);
    }

    // Error summary, as shown on screen in summary mode.
    pos = buf_printf(pos, "\r\n");
    if (error_count > 0) {
        int mask_bits = 0;
        for (int i = 0; i < TESTWORD_WIDTH; i++) {
            if (error_info.bad_bits >> i & 1) {
                mask_bits++;
            }
        }
        pos = buf_printf(pos, "Lowest Error Address: 0x%x%03x\r\n",
                         (uintptr_t)error_info.min_addr.page, (uintptr_t)error_info.min_addr.offset);
        pos = buf_printf(pos, "Highest Error Address: 0x%x%03x\r\n",
                         (uintptr_t)error_info.max_addr.page, (uintptr_t)error_info.max_addr.offset);
        pos = buf_printf(pos, "Bits in Error Mask: 0x%0" TESTWORD_DIGITS_STR "x\r\n", (uintptr_t)error_info.bad_bits);
        pos = buf_printf(pos, "Bits in Error: Total %i Min %i Max %i Avg %i\r\n",
                         mask_bits, error_info.min_bits, error_info.max_bits,
                         (int)(error_info.total_bits / error_count));
        pos = buf_printf(pos, "Max Contiguous Errors: %u\r\n", (uintptr_t)error_info.max_run);
        pos = buf_printf(pos, "Per-Bit Error Counts:\r\n");
        for (int i = 0; i < TESTWORD_WIDTH; i++) {
            if (error_info.bit_errors[i] > 0) {
                pos = buf_printf(pos, "  Bit %02i: %u\r\n", i, (uintptr_t)error_info.bit_errors[i]);
            }
        }
    }
    pos = buf_printf(pos, "Error Events Recorded: %i (limit %i)\r\n", error_event_count, ERROR_EVENT_MAX);
    pos = buf_printf(pos, "Error Events Dropped: %u\r\n", (uintptr_t)error_events_dropped);
    pos = buf_printf(pos, "Error Events File: %s\r\n", events_name);
    pos = buf_printf(pos, "Bad Pages Recorded: %i (limit %i)\r\n", error_page_count, ERROR_PAGE_MAX);
    pos = buf_printf(pos, "Bad Page Hits Dropped: %u\r\n", error_page_hits_dropped);
    pos = buf_printf(pos, "Bad Pages File: %s\r\n", pages_name);
    pos = buf_printf(pos, "Cells Recorded: %i (limit %i)\r\nCell limit reached: %s\r\nCells File: %s\r\n",
                     direct_signature_count, SIGNATURE_LIMIT, signature_limit_reached ? "yes" : "no", cells_name);
    int recurring_pages = 0;
    for (int i = 0; i < ERROR_PAGE_SLOTS; i++) {
        const error_page_t *entry = &error_pages[i];
        if (entry->hits && (entry->first_pass != entry->last_pass ||
                           (entry->test_mask & (entry->test_mask - 1)))) {
            recurring_pages++;
        }
    }
    pos = buf_printf(pos, "Windows blacklist candidates: %i observed 4 KiB pages; %i across tests or passes\r\n",
                     error_page_count, recurring_pages);
    char chip_label[ERROR_CHIP_LABEL_SIZE];
    const char *chips = error_chip_candidates(chip_label);
    pos = buf_printf(pos, "Likely affected chips: %s%s\r\n", chips,
                     chips == chip_label ? " (layout assumed)" : "");
    pos = buf_printf(pos, "Fault pattern: %s\r\n", error_fault_pattern());
#if defined(__x86_64__)
    pos = format_matisse_ppr_snapshot(pos);
#endif

    // Null-terminate.
    if (pos >= buf_end) pos = buf_end;
    *pos = '\0';

    return (int)(pos - buf);
}

// One CSV line per recorded error; run_id ties the lines to the matching report.
static int format_events(char *buf, int bufsize, const char *run_id)
{
    buf_end = buf + bufsize - 1;
    char *pos = buf;

    pos = buf_printf(pos, "run_id,pass,test,cpu,address,expected,actual,xor,error_type,word_bits\r\n");
    for (int i = 0; i < error_event_count; i++) {
        const error_event_t *event = &error_events[i];
        pos = buf_printf(pos, "%s,%i,%i,%i,0x%x%03x,0x%0" TESTWORD_DIGITS_STR "x,0x%0" TESTWORD_DIGITS_STR "x,0x%0" TESTWORD_DIGITS_STR "x,%s,%i\r\n",
                         run_id, event->pass, event->test, event->cpu,
                         (uintptr_t)(event->addr >> PAGE_SHIFT), (uintptr_t)(event->addr & (PAGE_SIZE - 1)),
                         (uintptr_t)event->expected, (uintptr_t)event->actual,
                         (uintptr_t)(event->expected ^ event->actual),
                         error_type_name[event->type], TESTWORD_WIDTH);
    }

    if (pos >= buf_end) pos = buf_end;
    *pos = '\0';

    return (int)(pos - buf);
}

static int format_error_pages(char *buf, int bufsize)
{
    buf_end = buf + bufsize - 1;
    char *pos = buf_printf(buf, "pfn,hits,test_mask,first_pass,last_pass,pass_mask_0_63\r\n");
    for (int i = 0; i < ERROR_PAGE_SLOTS; i++) {
        const error_page_t *entry = &error_pages[i];
        if (entry->hits) {
            pos = buf_printf(pos, "0x%x,%u,0x%x,%i,%i,0x%08x%08x\r\n",
                             entry->pfn, entry->hits, (uintptr_t)entry->test_mask,
                             entry->first_pass, entry->last_pass,
                             (uintptr_t)(entry->pass_mask >> 32),
                             (uintptr_t)(uint32_t)entry->pass_mask);
        }
    }
    *pos = '\0';
    return (int)(pos - buf);
}

//------------------------------------------------------------------------------
// Serial Log
//------------------------------------------------------------------------------

static char     slog_buf[256];

static uint64_t log_start_time = 0;
static uint64_t next_log_time  = 0;
static bool     log_running    = false;
static bool     log_error_seen = false;

static int      log_test_ticks = 0;
static int      log_pass_ticks = 0;

// Start a log line with the "MTLOG ts=<sec>.<decisec> ev=<event>" prefix.
static char *slog_begin(const char *event)
{
    uintptr_t ds = 0;

    buf_end = slog_buf + sizeof(slog_buf) - 3;  // Reserve space for CR, LF, NUL.

    if (clks_per_msec > 0) {
        ds = (uintptr_t)((get_tsc() - log_start_time) / (100 * (uint64_t)clks_per_msec));
    }
    return buf_printf(slog_buf, "MTLOG ts=%u.%u ev=%s", ds / 10, ds % 10, event);
}

static void slog_end(char *pos)
{
    if (pos > buf_end) pos = buf_end;
    *pos++ = '\r';
    *pos++ = '\n';
    *pos   = '\0';
    tty_send_string(slog_buf);
}

// Emit a complete log line in one call.
static void slog(const char *event, const char *fmt, ...)
{
    char *pos = slog_begin(event);

    va_list args;
    va_start(args, fmt);
    pos = buf_vprintf(pos, fmt, args);
    va_end(args);

    slog_end(pos);
}

static int slog_pct(int ticks, int total)
{
    if (total <= 0) return 0;
    int pct = 100 * ticks / total;
    return pct > 100 ? 100 : pct;
}

static int format_cells(char *buf, int bufsize)
{
    buf_end = buf + bufsize - 1;
    char *pos = buf_printf(buf, "address,bit,expected,hits,first_pass,last_pass,first_test,test_mask\r\n");
    for (int i = 0; i < direct_signature_count; i++) {
        const error_signature_t *entry = &direct_signatures[i];
        int bit = 0;
        while (!(entry->mask >> bit & 1)) bit++;
        pos = buf_printf(pos, "0x%x%03x,%i,%i,%u,%i,%i,%i,0x%x\r\n",
                         (uintptr_t)(entry->address >> PAGE_SHIFT), (uintptr_t)(entry->address & (PAGE_SIZE - 1)),
                         bit, entry->expected_one, (uintptr_t)entry->hits,
                         entry->first_pass, entry->last_pass, entry->first_test, (uintptr_t)entry->test_mask);
    }
    *pos = '\0';
    return (int)(pos - buf);
}

static void save_status(bool automatic, const char *message)
{
    if (automatic) {
        display_pinned_message(13, 1, "Autosave: %-52s", message);
    } else {
        prints(POP_R+14, POP_LI, message);
    }
}

//------------------------------------------------------------------------------
// Public Functions
//------------------------------------------------------------------------------

#ifdef DRAMDIAG_INJECT_ERRORS
void reports_inject_errors(void)
{
    // Overflow the signature table before repeating a tracked failure.
    static testword_t inject_buf[67][PAGE_SIZE / sizeof(testword_t)] __attribute__((aligned(PAGE_SIZE)));
    spd_slot_cache[0].isValid = true;
    spd_slot_cache[0].is_ddr4_1rx8_udimm = true;
    spd_slot_cache[0].module_size = (num_pm_pages + 255) / 256;
    dmi_num_memory_devices = 1;
    error_mode = ERROR_MODE_SUMMARY;
    int saved_test = test_num;
    for (int i = 0; i < ERROR_EVENT_MAX; i++) {
        test_num = 5 + (i & 1);
        data_error(&inject_buf[i < 65 ? i : 0][0], i == 1 ? (testword_t)1 << 8 : 0,
                   i == 1 ? 0 : (testword_t)1 << 8, true);
    }
    data_error(&inject_buf[65][0], 0, 1, false);
    test_num = 5;
    for (int i = 0; i < 4; i++) {
        data_error(&inject_buf[66][i], 0, (testword_t)1 << 8, true);
    }
    test_num = saved_test;
}
#endif

static void save_results(bool automatic)
{
    bool reenumerated = false;
    bool saved = false;

    // The drive may have been plugged in after boot - scan for it now. This must be
    // done before the heap mark below is recorded, so that anything allocated for a
    // newly found drive is not freed when the save completes.
  restart:
    if (!usb_mass_storage_found) {
        save_status(automatic, "Scanning for USB drive...   ");
        (void)usb_scan_for_msd();
    }

    // Save heap state so we can free everything when done.
    uintptr_t heap_lm_mark = heap_mark(HEAP_TYPE_LM_1);

    save_status(automatic, "Searching for USB drive...  ");

    // Find a mass storage device.
    usb_msd_t msd;
    if (!find_usb_mass_storage(&msd)) {
        save_status(automatic, "No USB drive found.         ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    save_status(automatic, "Initializing USB drive...   ");

    if (!msd_init(&msd)) {
        // A port reset + re-enumeration is the last-resort recovery for a wedged drive, so retry once.
        if (!reenumerated && msd.hcd->methods->scan_for_msd != NULL) {
            reenumerated = true;
            usb_forget_msd();
            goto restart;
        }
        save_status(automatic, "USB drive init failed.      ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    // Allocate a sector buffer.
    uintptr_t sec_buf_addr = heap_alloc(HEAP_TYPE_LM_1, msd.block_size, 64);
    if (sec_buf_addr == 0) {
        save_status(automatic, "Memory allocation failed.   ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    save_status(automatic, "Mounting FAT32 filesystem...");

    fat32_fs_t fs;
    if (!fat32_mount(&fs, &msd, (uint8_t *)sec_buf_addr)) {
        save_status(automatic, "No FAT32 filesystem found.  ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    // Generate filename.
    if (!run_filename[0] && !fat32_next_filename(&fs, run_filename)) {
        save_status(automatic, "All filename slots full.    ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    // Format results into a buffer.
    uintptr_t res_buf_addr = heap_alloc(HEAP_TYPE_LM_1, RESULTS_BUF_SIZE, 64);
    if (res_buf_addr == 0) {
        save_status(automatic, "Memory allocation failed.   ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    char display_name[16];
    memcpy(display_name, run_filename, 8);
    display_name[8] = '.';
    display_name[9] = 'T';
    display_name[10] = 'X';
    display_name[11] = 'T';
    display_name[12] = '\0';

    char events_display_name[16];
    memcpy(events_display_name, display_name, 9);
    memcpy(events_display_name + 9, "CSV", 4);

    char events_filename[12];
    memcpy(events_filename, run_filename, 8);
    memcpy(events_filename + 8, "CSV", 4);

    char pages_display_name[13];
    memcpy(pages_display_name, display_name, 9);
    memcpy(pages_display_name + 9, "PGS", 4);

    char pages_filename[12];
    memcpy(pages_filename, run_filename, 8);
    memcpy(pages_filename + 8, "PGS", 4);

    char cells_display_name[13];
    memcpy(cells_display_name, display_name, 9);
    memcpy(cells_display_name + 9, "CEL", 4);
    char cells_filename[12];
    memcpy(cells_filename, run_filename, 8);
    memcpy(cells_filename + 8, "CEL", 4);

    char run_id[9];
    memcpy(run_id, run_filename, 8);
    run_id[8] = '\0';

    char *results_buf = (char *)res_buf_addr;
    int results_len = format_results(results_buf, RESULTS_BUF_SIZE, events_display_name, pages_display_name, cells_display_name, automatic);

    save_status(automatic, "Writing report files...     ");

    if (!fat32_write_file(&fs, run_filename, results_buf, results_len)) {
        save_status(automatic, "Write failed!               ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    // Static, as the low-memory heap is too small for a full table.
    static char export_buf[EVENTS_BUF_SIZE];
    int events_len = format_events(export_buf, sizeof(export_buf), run_id);

    save_status(automatic, "Writing report files...     ");

    if (!fat32_write_file(&fs, events_filename, export_buf, events_len)) {
        save_status(automatic, "Write failed!               ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    int pages_len = format_error_pages(export_buf, sizeof(export_buf));
    save_status(automatic, "Writing report files...     ");
    if (!fat32_write_file(&fs, pages_filename, export_buf, pages_len)) {
        save_status(automatic, "Bad pages write failed!     ");
        if (!automatic) usleep(2000 * MILLISEC);
        goto cleanup;
    }

    int cells_len = format_cells(export_buf, sizeof(export_buf));
    if (!fat32_write_file(&fs, cells_filename, export_buf, cells_len)) {
        save_status(automatic, "Cells write failed!         ");
        goto cleanup;
    }
    saved = true;
    if (!automatic) {
        printf(POP_R+14, POP_C + (POP_W - 31) / 2, "Saved %s successfully.", display_name);
    }
    if (!automatic) usleep(2000 * MILLISEC);

cleanup:
    // Re-arm keyboard interrupt TRBs that may have been consumed
    // by the bulk transfer event handling.
    usb_rearm_keyboards();
    heap_rewind(HEAP_TYPE_LM_1, heap_lm_mark);
    if (automatic && saved) {
        display_pinned_message(13, 1, "Autosave: %s pass %i saved                   ", run_filename, pass_num);
    }
}

void reports_reset(void)
{
    run_filename[0] = '\0';
}

void save_results_to_usb(void)
{
    save_results(false);
}

void autosave_results_to_usb(void)
{
    if (usb_mass_storage_found && (error_count || error_count_cecc)) save_results(true);
}

void serial_log_start(void)
{
    if (!enable_tty_log) return;

    if (clks_per_msec > 0) {
        log_start_time = get_tsc();
    }

    slog("start", " version=" MT_VERSION "." GIT_HASH " arch=" SLOG_ARCH);
}

void serial_log_run_start(void)
{
    if (!enable_tty_log) return;

    rtc_time_t now;
    if (rtc_get_time(&now)) {
        slog("info", " rtc=\"%04i-%02i-%02i %02i:%02i:%02i\"", now.year, now.month, now.day, now.hour, now.min, now.sec);
    }

    if (cpu_model) {
        slog("info", " cpu=\"%s\"", cpu_model);
    }

    const char *board_mfg, *board_prod;
    get_smbios_board_info(&board_mfg, &board_prod);
    if (board_mfg && board_prod) {
        slog("info", " board=\"%s %s\"", board_mfg, board_prod);
    }

    const char *system_serial, *baseboard_serial;
    get_smbios_serial_info(&system_serial, &baseboard_serial);
    if (system_serial) {
        slog("info", " sys_serial=\"%s\"", system_serial);
    }
    if (baseboard_serial) {
        slog("info", " board_serial=\"%s\"", baseboard_serial);
    }

    slog("info", " mem_mb=%u", (uintptr_t)(num_pm_pages / 256));

    if (imc.freq) {
        slog("info", " imc=%s-%u cas=%u%s-%u-%u-%u",
             imc.type, (uintptr_t)imc.freq, (uintptr_t)imc.tCL, imc.tCL_dec ? ".5" : "",
             (uintptr_t)imc.tRCD, (uintptr_t)imc.tRP, (uintptr_t)imc.tRAS);
    } else if (ram.freq > 0 && ram.tCL > 0) {
        slog("info", " ram=%s-%u cas=%u%s-%u-%u-%u",
             ram.type, (uintptr_t)ram.freq, (uintptr_t)ram.tCL, ram.tCL_dec ? ".5" : "",
             (uintptr_t)ram.tRCD, (uintptr_t)ram.tRP, (uintptr_t)ram.tRAS);
    }

    for (int i = 0; i < MAX_SPD_SLOT; i++) {
        const spd_info *spdi = &spd_slot_cache[i];
        if (!spdi->isValid) continue;

        char *pos = slog_begin("spd");
        pos = buf_printf(pos, " slot=%i size_mb=%u type=%s freq=%u ecc=%i",
                         spdi->slot_num, (uintptr_t)spdi->module_size,
                         spdi->type, (uintptr_t)spdi->freq, spdi->hasECC ? 1 : 0);

        const char *mfg = get_jep106_name(spdi->jedec_code);
        if (mfg) {
            pos = buf_printf(pos, " mfg=\"%s\"", mfg);
        } else if (spdi->jedec_code != 0) {
            pos = buf_printf(pos, " mfg_id=0x%x", (uintptr_t)spdi->jedec_code);
        }

        if (spdi->sku[0]) {
            pos = buf_printf(pos, " sku=\"%s\"", spdi->sku);
        }
        slog_end(pos);
    }

    log_running = true;
}

void serial_log_event(slog_event_t event)
{
    if (!log_running) return;

    switch (event) {
      case SLOG_PASS_START:
        log_pass_ticks = 0;
        slog("pass_start", " pass=%i", pass_num);
        break;
      case SLOG_PASS_END:
        slog("pass_end", " pass=%i errors=%u status=%s",
             pass_num, (uintptr_t)error_count, error_count == 0 ? "pass" : "fail");
        // Hooked before main() increments pass_num, so completed passes = pass_num + 1.
        if (log_max_passes > 0 && pass_num + 1 >= log_max_passes) {
            slog("done", " passes=%i status=%s", pass_num + 1, error_count == 0 ? "pass" : "fail");
            usleep(100 * MILLISEC);  // Let the UART drain the last line.
            reboot();
        }
        break;
      case SLOG_TEST_START: {
        log_error_seen = false;
        log_test_ticks = 0;
        const char *text;
        int len = test_desc_text(test_num, &text);
        char name[40];
        memcpy(name, text, len);
        name[len] = '\0';
        slog("test_start", " test=%i name=\"%s\"", test_num, name);
        break;
      }
      case SLOG_TEST_END:
        slog("test_end", " test=%i errors=%i", test_num, test_list[test_num].errors);
        break;
    }
}

void serial_log_tick(void)
{
    if (!log_running || clks_per_msec == 0) return;

    log_test_ticks++;
    log_pass_ticks++;

    uint64_t now = get_tsc();
    if (now < next_log_time) return;
    next_log_time = now + SERIAL_LOG_INTERVAL * 1000 * (uint64_t)clks_per_msec;

    // Same progress calculation as do_tick(), from our own tick counters.
    pass_type_t pass_type = (pass_num == 0) ? FAST_PASS : FULL_PASS;

    slog("tick", " pass=%i pass_pct=%i test=%i test_pct=%i errors=%u",
         pass_num, slog_pct(log_pass_ticks, ticks_per_pass[pass_type]),
         test_num, slog_pct(log_test_ticks, ticks_per_test[pass_type][test_num]),
         (uintptr_t)error_count);
}

void serial_log_error(const char *type, testword_t page, testword_t offset, testword_t expect, testword_t actual)
{
    if (!log_running || log_error_seen) return;

    log_error_seen = true;

    slog("error", " type=%s test=%i cpu=%i addr=0x%x%03x expect=0x%x actual=0x%x",
         type, test_num, smp_my_cpu_num(),
         (uintptr_t)page, (uintptr_t)offset, (uintptr_t)expect, (uintptr_t)actual);
}
