// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2020-2022 Martin Whitaker.
//
// Derived from memtest86+ error.c
//
// error.c - MemTest-86  Version 4.1
//
// Released under version 2 of the Gnu Public License.
// By Chris Brady

#include <stdbool.h>
#include <stdint.h>

#include <limits.h>

#include "smp.h"

#include "pmem.h"
#include "smbios.h"
#include "vmem.h"

#include "badram.h"
#include "config.h"
#include "display.h"
#include "test.h"

#include "tests.h"
#include "serial.h"
#include "spd.h"
#include "string.h"
#include "memctrl.h"
#include "error.h"
#include "reports.h"

//------------------------------------------------------------------------------
// Constants
//------------------------------------------------------------------------------

#ifndef USB_WORKAROUND
#define USB_WORKAROUND 1
#endif

#define DISTRIBUTED_PAGE_MIN 64

//------------------------------------------------------------------------------
// Types
//------------------------------------------------------------------------------

typedef enum { ADDR_ERROR,
               DATA_ERROR,
               PARITY_ERROR,
               UECC_ERROR,
               CECC_ERROR,
               NEW_MODE
} error_type_t;



//------------------------------------------------------------------------------
// Private Variables
//------------------------------------------------------------------------------

static error_mode_t     last_error_mode = ERROR_MODE_NONE;
static testword_t       direct_error_bits;
static uint64_t         direct_error_hits;
error_signature_t direct_signatures[SIGNATURE_LIMIT];
int                     direct_signature_count;
bool                    signature_limit_reached;

//------------------------------------------------------------------------------
// Public Variables
//------------------------------------------------------------------------------

error_info_t            error_info;

error_event_t           error_events[ERROR_EVENT_MAX];
int                     error_event_count    = 0;
uint64_t                error_events_dropped = 0;

error_page_t            error_pages[ERROR_PAGE_SLOTS];
int                     error_page_count;
uintptr_t               error_page_hits_dropped;

const char * const      error_type_name[] = { "addr", "data", "parity", "uecc", "ecc" };

uint64_t                error_count      = 0;
uint64_t                error_count_cecc = 0;

//------------------------------------------------------------------------------
// Private Functions
//------------------------------------------------------------------------------

static bool update_error_info(testword_t page, testword_t offset, uintptr_t addr, testword_t xor)
{
    bool update_stats = false;

    // Update address range.

    if (error_info.min_addr.page > page) {
        error_info.min_addr.page   = page;
        error_info.min_addr.offset = offset;
        update_stats = true;
    } else if (error_info.min_addr.page == page && error_info.min_addr.offset > offset) {
        error_info.min_addr.offset = offset;
        update_stats = true;
    }
    if (error_info.max_addr.page < page) {
        error_info.max_addr.page   = page;
        error_info.max_addr.offset = offset;
        update_stats = true;
    } else if (error_info.max_addr.page == page && error_info.max_addr.offset < offset) {
        error_info.max_addr.offset = offset;
        update_stats = true;
    }

    // Update bits in error.

    int bits = 0;
    for (int i = 0; i < TESTWORD_WIDTH; i++) {
        if ((xor >> i) & 1) {
            bits++;
            error_info.bit_errors[i]++;
        }
    }
    if (bits > 0 && error_count < ERROR_LIMIT) {
        error_info.total_bits += bits;
    }
    if (bits > error_info.max_bits) {
        error_info.max_bits = bits;
        update_stats = true;
    }
    if (bits < error_info.min_bits) {
        error_info.min_bits = bits;
        update_stats = true;
    }
    if (error_info.bad_bits ^ xor) {
        update_stats = true;
    }
    error_info.bad_bits |= xor;

    // Update max contiguous range.

    if (error_info.max_run > 0) {
        if (addr == error_info.last_addr + sizeof(testword_t)
        ||  addr == error_info.last_addr - sizeof(testword_t)) {
            error_info.run_length++;
        } else {
            error_info.run_length = 1;
        }
    } else {
        error_info.run_length = 1;
    }
    if (error_info.run_length > error_info.max_run) {
        error_info.max_run = error_info.run_length;
        update_stats = true;
    }

    return update_stats;
}

static void record_error_page(uintptr_t pfn)
{
    unsigned int slot = (pfn ^ (pfn >> 13)) & (ERROR_PAGE_SLOTS - 1);
    while (error_pages[slot].hits && error_pages[slot].pfn != pfn) {
        slot = (slot + 1) & (ERROR_PAGE_SLOTS - 1);
    }

    error_page_t *entry = &error_pages[slot];
    if (!entry->hits) {
        if (error_page_count == ERROR_PAGE_MAX) {
            error_page_hits_dropped++;
            return;
        }
        entry->pfn = pfn;
        entry->first_pass = pass_num;
        error_page_count++;
    }
    if (entry->hits < UINTPTR_MAX) {
        entry->hits++;
    } else {
        error_page_hits_dropped++;
    }
    entry->last_pass = pass_num;
    entry->test_mask |= UINT32_C(1) << test_num;
    if (pass_num < 64) {
        entry->pass_mask |= UINT64_C(1) << pass_num;
    }
}

static void record_direct_signature(uint64_t address, testword_t mask, testword_t expected)
{
    direct_error_bits |= mask;
    direct_error_hits++;
    if (mask & (mask - 1)) {
        return;
    }

    const bool expected_one = (expected & mask) != 0;
    for (int i = 0; i < direct_signature_count; i++) {
        error_signature_t *entry = &direct_signatures[i];
        if (entry->address == address && entry->mask == mask && entry->expected_one == expected_one) {
            entry->hits++;
            entry->last_pass = pass_num;
            entry->test_mask |= UINT32_C(1) << test_num;
            entry->repeated_across_tests_or_passes |= entry->first_test != test_num || entry->first_pass != pass_num;
            return;
        }
    }
    if (direct_signature_count == SIGNATURE_LIMIT) {
        signature_limit_reached = true;
        return;
    }
    direct_signatures[direct_signature_count++] = (error_signature_t){
        .address = address, .mask = mask, .expected_one = expected_one,
        .hits = 1, .first_test = test_num, .first_pass = pass_num,
        .last_pass = pass_num, .test_mask = UINT32_C(1) << test_num
    };
}

static void common_err(error_type_t type, uintptr_t addr, testword_t good, testword_t bad, bool use_for_badram)
{
    spin_lock(error_mutex);

    restore_big_status();

    bool new_header = (error_count == 0 && error_count_cecc == 0) || (error_mode != last_error_mode);
    if (new_header) {
        clear_message_area();
        badram_init();
    }
    last_error_mode = error_mode;

    testword_t xor = good ^ bad;

    bool new_stats = false;
    testword_t page   = page_of((void *)addr);
    testword_t offset = addr & (PAGE_SIZE - 1);

    switch (type) {
      case ADDR_ERROR:
        new_stats = update_error_info(page, offset, addr, 0);
        break;
      case DATA_ERROR:
        new_stats = update_error_info(page, offset, addr, xor);
        if (use_for_badram && xor) {
            record_error_page(page);
            if (TESTWORD_WIDTH == 64) {
                record_direct_signature(((uint64_t)page << PAGE_SHIFT) | offset, xor, good);
            }
        }
        break;
      case NEW_MODE:
        new_stats = (error_count > 0);
      default:
        break;
    }

    bool new_address = (type != NEW_MODE);

    bool new_badram = false;
    if (error_mode >= ERROR_MODE_BADRAM && use_for_badram) {
        new_badram = badram_insert(page, offset);
    }

    if (new_address) {
        if (type == CECC_ERROR) {
            if ((error_count_cecc + ecc_status.count) < 999999) {
                error_count_cecc += ecc_status.count;
            }
        } else {
            if (error_count < ERROR_LIMIT) {
                error_count++;
            }
            if (test_list[test_num].errors < INT_MAX) {
                test_list[test_num].errors++;
            }
        }
        if (type == ADDR_ERROR || type == DATA_ERROR) {
            if (error_event_count < ERROR_EVENT_MAX) {
                error_event_t *event = &error_events[error_event_count++];
                event->addr     = (uint64_t)page << PAGE_SHIFT | offset;
                event->expected = good;
                event->actual   = bad;
                event->pass     = pass_num;
                event->cpu      = smp_my_cpu_num();
                event->test     = test_num;
                event->type     = type;
            } else {
                error_events_dropped++;
            }
        }
        serial_log_error(error_type_name[type], page, offset, good, bad);
    }

    switch (error_mode) {
      case ERROR_MODE_SUMMARY:
        if (type == PARITY_ERROR) {
            break;
        }
        if (new_header) {
            display_pinned_message(0, 1,  "  Lowest Error Address:");
            display_pinned_message(1, 1,  " Highest Error Address:");
            display_pinned_message(2, 1,  "    Bits in Error Mask:");
            display_pinned_message(3, 1,  " Bits in Error - Total:");
            display_pinned_message(4, 1,  " Max Contiguous Errors:");

            display_pinned_message(0, 64, "Test  Errors");
            for (int i = 0; i < NUM_TEST_PATTERNS; i++) {
                display_pinned_message(1 + i, 65, "%2i:", i);
            }

        }
        if (new_stats) {
            int bits = 0;
            for (int i = 0; i < TESTWORD_WIDTH; i++) {
                if (error_info.bad_bits >> i & 1) {
                    bits++;
                }
            }
            display_pinned_message(0, 25, "%09x%03x (%kB)",
                                          error_info.min_addr.page,
                                          error_info.min_addr.offset,
                                          error_info.min_addr.page << 2);
            display_pinned_message(1, 25, "%09x%03x (%kB)",
                                          error_info.max_addr.page,
                                          error_info.max_addr.offset,
                                          error_info.max_addr.page << 2);
            display_pinned_message(2, 25, "%0*x", TESTWORD_DIGITS,
                                          error_info.bad_bits);
            display_pinned_message(3, 25, " %2i Min: %2i Max: %2i Avg: %2i",
                                          bits,
                                          error_info.min_bits,
                                          error_info.max_bits,
                                          (int)(error_info.total_bits / error_count));
            display_pinned_message(4, 25, "%u",
                                          error_info.max_run);

            for (int i = 0; i < NUM_TEST_PATTERNS; i++) {
                display_pinned_message(1 + i, 69, "%c%i",
                                       test_list[i].errors == INT_MAX ? '>' : ' ',
                                       test_list[i].errors);
            }

            display_error_count();
        }
        if (new_header || (type == DATA_ERROR && use_for_badram)) {
            char label[ERROR_CHIP_LABEL_SIZE];
            display_pinned_message(5, 1, "Likely affected chips: %-40s", error_chip_candidates(label));
            display_pinned_message(6, 1, "Fault pattern: %-46s", error_fault_pattern());
            int recurring = 0, lanes = 0;
            for (int i = 0; i < direct_signature_count; i++) {
                recurring += direct_signatures[i].repeated_across_tests_or_passes;
            }
            for (int i = 0; i < TESTWORD_WIDTH; i += 8) {
                lanes += ((direct_error_bits >> i) & 0xff) != 0;
            }
            display_pinned_message(7, 1, "Cells: %i recurring / %i seen, lanes %i    ",
                                   recurring, direct_signature_count, lanes);
        }
        break;

      case ERROR_MODE_ADDRESS:
        // Skip duplicates.
        if (!new_header && addr == error_info.last_addr && xor == error_info.last_xor) {
            break;
        }
        if (new_header) {
#if TESTWORD_WIDTH > 32
            //                  columns:  0---------1---------2---------3---------4---------5---------6---------7---------
            display_pinned_message(0, 0, "pCPU  Pass  Test  Failing Address        Expected          Found           ");
            display_pinned_message(1, 0, "----  ----  ----  ---------------------  ----------------  ----------------");
            //                  fields:    NN   NNNN   NN   PPPPPPPPPOOO (N.NN?B)  XXXXXXXXXXXXXXXX  XXXXXXXXXXXXXXXX
#else
            //                  columns:  0---------1---------2---------3---------4---------5---------6---------7---------
            display_pinned_message(0, 0, "pCPU  Pass  Test  Failing Address        Expected  Found     Err Bits");
            display_pinned_message(1, 0, "----  ----  ----  ---------------------  --------  --------  --------");
            //                  fields:    NN   NNNN   NN   PPPPPPPPPOOO (N.NN?B)  XXXXXXXX  XXXXXXXX  XXXXXXXX
#endif
        }
        if (new_address) {
            // Only the master CPU may poll the keyboard: polling from other
            // CPUs would race the master's polling.
            if (smp_my_cpu_num() == master_cpu) {
                check_input();
            }
            scroll();

            set_foreground_colour(YELLOW);

            display_scrolled_message(0, " %2i   %4i   %2i   %09x%03x (%kB)",
                                     type != CECC_ERROR ? smp_my_cpu_num() : ecc_status.core,
                                     pass_num, test_num, page, offset, page << 2);

            if (type == PARITY_ERROR) {
                display_scrolled_message(41, "%s", "Parity error detected near this address");
            } else if (type == CECC_ERROR) {
                display_scrolled_message(41, "%s%2i", "Correctable ECC Error - CH#", ecc_status.channel);
            } else {
#if TESTWORD_WIDTH > 32
                display_scrolled_message(41, "%016x  %016x", good, bad);
#else
                display_scrolled_message(41, "%08x  %08x  %08x  %i", good, bad, xor, error_count);
#endif
            }

            set_foreground_colour(WHITE);

            display_error_count();
        }
        break;

      case ERROR_MODE_BADRAM:
      case ERROR_MODE_MEMMAP:
      case ERROR_MODE_PAGES:
        if (new_badram) {
            badram_display();
        }
        break;

      default:
        break;
    }

    if (type != PARITY_ERROR && type != CECC_ERROR) {
        error_info.last_addr = addr;
        error_info.last_xor  = xor;
    }

    spin_unlock(error_mutex);
}

//------------------------------------------------------------------------------
// Public Functions
//------------------------------------------------------------------------------

void error_init(void)
{
    error_info.min_addr.page    = UINTPTR_MAX;
    error_info.min_addr.offset  = PAGE_SIZE - 1;
    error_info.max_addr.page    = 0;
    error_info.max_addr.offset  = 0;
    error_info.bad_bits         = 0;
    error_info.min_bits         = 255;
    error_info.max_bits         = 0;
    error_info.total_bits       = 0;
    error_info.run_length       = 0;
    error_info.max_run          = 0;
    error_info.last_addr        = 0;
    error_info.last_xor         = 0;
    for (int i = 0; i < TESTWORD_WIDTH; i++) {
        error_info.bit_errors[i] = 0;
    }

    error_event_count    = 0;
    error_events_dropped = 0;
    memset(error_pages, 0, sizeof(error_pages));
    error_page_count = 0;
    error_page_hits_dropped = 0;
    direct_error_bits = 0;
    direct_error_hits = 0;
    direct_signature_count = 0;
    signature_limit_reached = false;

    error_count = 0;
}

static const char *diagnostic_topology_error(void)
{
    const spd_info *module = NULL;
    for (int i = 0; i < MAX_SPD_SLOT; i++) {
        if (spd_slot_cache[i].isValid) {
            if (module) {
                return "multiple DIMMs detected";
            }
            module = &spd_slot_cache[i];
        }
    }
    if (!module || !module->is_ddr4_1rx8_udimm || !enable_spd_crc || module->hasBadCRC) {
        return "DDR4 1Rx8 UDIMM required";
    }
    if (dmi_num_memory_devices != 1 ||
        !num_pm_pages || num_pm_pages > (uint64_t)module->module_size << (20 - PAGE_SHIFT)) {
        return "single DIMM not confirmed";
    }
    return NULL;
}

const char *error_chip_candidates(char label[ERROR_CHIP_LABEL_SIZE])
{
    if (TESTWORD_WIDTH != 64) {
        return "requires 64-bit build";
    }
    if (!direct_error_bits) {
        return "no direct data errors";
    }
    const char *reason = diagnostic_topology_error();
    if (reason) {
        return reason;
    }

    // Package labels follow the conventional DDR4 1Rx8 layout.
    char *end = label;
    for (int byte = 0; byte < TESTWORD_WIDTH / 8; byte++) {
        if ((direct_error_bits >> (8 * byte)) & 0xFF) {
            if (end != label) {
                *end++ = ',';
            }
            *end++ = 'P';
            *end++ = '1' + byte;
        }
    }
    *end = '\0';
    return label;
}

const char *error_fault_pattern(void)
{
    if (TESTWORD_WIDTH != 64 || !direct_error_hits) {
        return "no direct data errors";
    }
    const char *reason = diagnostic_topology_error();
    if (reason) {
        return reason;
    }
    int lanes = 0;
    for (int byte = 0; byte < TESTWORD_WIDTH / 8; byte++) {
        lanes += ((direct_error_bits >> (8 * byte)) & 0xFF) != 0;
    }
    if (lanes > 1) {
        return "errors on multiple byte lanes";
    }
    // A weak-cell fault spreads its hits over several fixed cells, so count them together.
    uint64_t recurring_hits = 0;
    for (int i = 0; i < direct_signature_count; i++) {
        if (direct_signatures[i].repeated_across_tests_or_passes) {
            recurring_hits += direct_signatures[i].hits;
        }
    }
    if (recurring_hits > direct_error_hits / 2) {
        return "fixed address/bit; array fault possible";
    }
    if (signature_limit_reached) {
        return "incomplete pattern capture";
    }
    if (error_page_count >= DISTRIBUTED_PAGE_MIN) {
        return "spread across pages; check DQ/DQS and power";
    }
    return "no distinct pattern";
}

void addr_error(testword_t *addr1, testword_t *addr2, testword_t good, testword_t bad)
{
    common_err(ADDR_ERROR, (uintptr_t)addr1, good, bad, false); (void)addr2;
}

void data_error(testword_t *addr, testword_t good, testword_t bad, bool use_for_badram)
{
#if USB_WORKAROUND
    /* Skip any errors that appear to be due to the BIOS using location
     * 0x4e0 for USB keyboard support.  This often happens with Intel
     * 810, 815 and 820 chipsets.  It is possible that we will skip
     * a real error but the odds are very low.
     */
    if ((uintptr_t)addr == 0x4e0 || (uintptr_t)addr == 0x410) {
        return;
    }
#endif
    common_err(DATA_ERROR, (uintptr_t)addr, good, bad, use_for_badram);
}

void ecc_error()
{
    common_err(CECC_ERROR, ecc_status.addr, 0, 0, false);
    error_update();
}

#if REPORT_PARITY_ERRORS
void parity_error(void)
{
    // We don't know the real address that caused the parity error,
    // so use the last recorded test address.
    common_err(PARITY_ERROR, test_addr[my_cpu_num()], 0, 0, false);
}
#endif

void error_update(void)
{
    if (error_count > 0 || error_count_cecc > 0) {
        if (error_mode != last_error_mode) {
            common_err(NEW_MODE, 0, 0, 0, false);
        }
        if (error_mode == ERROR_MODE_SUMMARY && test_list[test_num].errors > 0) {
            display_pinned_message(1 + test_num, 69, "%c%i",
                                   test_list[test_num].errors == INT_MAX ? '>' : ' ',
                                   test_list[test_num].errors);
        }
        display_error_count();

        // Only fail if error is uncorrected
        if (error_count > 0) {
            display_status("Failed!");

            // Display FAIL banner on first uncorrectable error
            if (error_count == 1) {
                display_big_status(false);
            }
        }

        if (enable_tty) {
            tty_error_redraw();
        }
    }

    serial_log_tick();
}
