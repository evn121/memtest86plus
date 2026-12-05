// SPDX-License-Identifier: GPL-2.0
#ifndef ERROR_H
#define ERROR_H
/**
 * \file
 *
 * Provides functions that can be called by the memory tests to report errors.
 *
 *//*
 * Copyright (C) 2020-2022 Martin Whitaker.
 */

#include <stdbool.h>
#include <stdint.h>

#include "test.h"

#define SIGNATURE_LIMIT     64

typedef struct {
    uint64_t address;
    testword_t mask;
    bool expected_one;
    uint64_t hits;
    int first_test;
    int first_pass;
    int last_pass;
    uint32_t test_mask;
    bool repeated_across_tests_or_passes;
} error_signature_t;

extern error_signature_t direct_signatures[SIGNATURE_LIMIT];
extern int direct_signature_count;
extern bool signature_limit_reached;

/**
 * The maximum number of individual address/data errors kept in error_events.
 */
#define ERROR_EVENT_MAX     4096
#define ERROR_PAGE_MAX      4096
#define ERROR_PAGE_SLOTS    (2 * ERROR_PAGE_MAX)
#define ERROR_CHIP_LABEL_SIZE sizeof("P1,P2,P3,P4,P5,P6,P7,P8")

typedef struct {
    uintptr_t           pfn;
    uintptr_t           hits;
    uint64_t            pass_mask;
    uint32_t            test_mask;
    int                 first_pass;
    int                 last_pass;
} error_page_t;

typedef struct {
    uintptr_t           page;
    uintptr_t           offset;
} page_offs_t;

/**
 * The error summary statistics shown on screen in summary mode.
 */
typedef struct {
    page_offs_t         min_addr;
    page_offs_t         max_addr;
    testword_t          bad_bits;
    int                 min_bits;
    int                 max_bits;
    uint64_t            total_bits;
    uintptr_t           run_length;
    uintptr_t           max_run;
    uintptr_t           last_addr;
    testword_t          last_xor;
    uint64_t            bit_errors[TESTWORD_WIDTH];
} error_info_t;

/**
 * One recorded address or data error.
 */
typedef struct {
    uint64_t            addr;       // physical byte address
    testword_t          expected;
    testword_t          actual;
    int                 pass;
    uint16_t            cpu;
    uint8_t             test;
    uint8_t             type;       // index into error_type_name
} error_event_t;

/**
 * The error summary statistics for the current run.
 */
extern error_info_t error_info;

/**
 * The first ERROR_EVENT_MAX address and data errors of the current run.
 */
extern error_event_t error_events[ERROR_EVENT_MAX];

/**
 * The number of valid entries in error_events.
 */
extern int error_event_count;

/**
 * The number of address and data errors not recorded because error_events was full.
 */
extern uint64_t error_events_dropped;

extern error_page_t error_pages[ERROR_PAGE_SLOTS];
extern int error_page_count;
extern uintptr_t error_page_hits_dropped;

/**
 * The error type names, as used in the serial log ("addr", "data", ...).
 */
extern const char * const error_type_name[];

/**
 * The number of errors recorded during the current run.
 */
extern uint64_t error_count;

/**
 * The number of correctable ECC errors recorded during the current run.
 */
extern uint64_t error_count_cecc;

/**
 * Initialises the error records.
 */
void error_init(void);

/**
 * Adds an address error to the error reports.
 */
void addr_error(testword_t *addr1, testword_t *addr2, testword_t good, testword_t bad);

/**
 * Adds a data error to the error reports.
 */
void data_error(testword_t *addr, testword_t good, testword_t bad, bool use_for_badram);

/**
 * Adds an ECC error to the error reports.
 * ECC Error details are stored in ecc_status
 */
void ecc_error();

#if REPORT_PARITY_ERRORS
/**
 * Adds a parity error to the error reports.
 */
void parity_error(void);
#endif

/**
 * Refreshes the error display after the error mode is changed.
 */
void error_update(void);

const char *error_chip_candidates(char label[ERROR_CHIP_LABEL_SIZE]);
const char *error_fault_pattern(void);

#endif // ERROR_H
