/*
 * SPDX-License-Identifier: Apache-2.0
 * Sim-first smoke: io_desc → FTL stub → NAND model write/readback.
 * Also self-checks credit WRR, RUH/NS→region placement, and GC suspend.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ftl_hooks.h"
#include "io_desc.h"
#include "nand_model.h"
#include "qos_fdp.h"

#define PAGE_SIZE 4096
#define PAGE_COUNT 256

static int fail(const char *msg)
{
    fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

int main(void)
{
    aissd_nand_timing_t timing = {.read_us = 10, .prog_us = 20, .erase_us = 30};
    aissd_nand_model_t *nand;
    aissd_ftl_t *ftl;
    aissd_qos_fdp_t qos;
    aissd_io_desc_t wr, rd;
    aissd_io_desc_t wr_ns1, wr_ns2;
    aissd_io_desc_t *done[8];
    uint8_t *wbuf;
    uint8_t *rbuf;
    uint8_t *ns1_buf;
    uint8_t *ns2_buf;
    uint32_t n;
    uint32_t cursor = 0;
    aissd_traffic_class_t tc;
    uint64_t pba1;
    uint64_t pba2;
    uint64_t blocked_before;

    nand = aissd_nand_create(PAGE_COUNT, PAGE_SIZE, &timing);
    if (!nand) {
        return fail("nand create");
    }
    ftl = aissd_ftl_create(nand);
    if (!ftl) {
        aissd_nand_destroy(nand);
        return fail("ftl create");
    }

    aissd_qos_fdp_init_defaults(&qos);
    if (aissd_qos_fdp_apply_line(&qos, "wrr 0 16") != 0) {
        return fail("qos wrr");
    }
    if (aissd_qos_fdp_apply_line(&qos, "region 1 64 32") != 0 ||
        aissd_qos_fdp_apply_line(&qos, "region 2 128 32") != 0 ||
        aissd_qos_fdp_apply_line(&qos, "ruh 1 1") != 0 ||
        aissd_qos_fdp_apply_line(&qos, "ruh 2 2") != 0 ||
        aissd_qos_fdp_apply_line(&qos, "ns 1 1") != 0 ||
        aissd_qos_fdp_apply_line(&qos, "ns 2 2") != 0) {
        return fail("qos fdp/ns config");
    }
    if (aissd_qos_fdp_selfcheck(&qos) != 0) {
        return fail("qos selfcheck");
    }
    if (aissd_qos_fdp_region_for_ruh(&qos, 1) != 1 ||
        aissd_qos_fdp_region_for_io(&qos, 1, 1) != 1 ||
        aissd_qos_fdp_region_for_io(&qos, 2, 2) != 2 ||
        aissd_qos_fdp_region_for_io(&qos, 2, 0) != 2) {
        return fail("ruh/ns region resolve");
    }
    if (!aissd_qos_fdp_regions_disjoint(&qos, 1, 2)) {
        return fail("regions not disjoint");
    }
    tc = aissd_qos_fdp_wrr_pick(&qos, &cursor);
    if (tc != AISSD_TC_LAT_READ) {
        return fail("wrr pick");
    }

    /* Credit WRR: weights LAT=2, BW_WRITE=1 → over 12 picks expect 8:4 */
    {
        aissd_qos_fdp_t wq;
        uint32_t wcur = 0;
        uint32_t si;
        uint32_t c_lat = 0;
        uint32_t c_bw = 0;

        aissd_qos_fdp_init_defaults(&wq);
        for (si = 0; si < AISSD_TC_COUNT; si++) {
            wq.wrr.weight[si] = 0;
            wq.wrr.remain[si] = 0;
        }
        wq.wrr.weight[AISSD_TC_LAT_READ] = 2;
        wq.wrr.weight[AISSD_TC_BW_WRITE] = 1;
        for (si = 0; si < 12; si++) {
            tc = aissd_qos_fdp_wrr_pick(&wq, &wcur);
            if (tc == AISSD_TC_LAT_READ) {
                c_lat++;
            } else if (tc == AISSD_TC_BW_WRITE) {
                c_bw++;
            } else {
                return fail("wrr credit unexpected tc");
            }
        }
        if (c_lat != 8 || c_bw != 4) {
            fprintf(stderr, "FAIL: wrr credit ratio lat=%u bw=%u expect 8:4\n",
                    c_lat, c_bw);
            return 1;
        }
    }

    /* Direct bump alloc self-check against region ranges. */
    pba1 = aissd_qos_fdp_alloc_pba(&qos, 1);
    pba2 = aissd_qos_fdp_alloc_pba(&qos, 2);
    if (pba1 == UINT64_MAX || pba2 == UINT64_MAX) {
        return fail("region alloc");
    }
    if (!aissd_qos_fdp_pba_in_region(&qos, 1, pba1) ||
        !aissd_qos_fdp_pba_in_region(&qos, 2, pba2) ||
        aissd_qos_fdp_pba_in_region(&qos, 1, pba2) ||
        aissd_qos_fdp_pba_in_region(&qos, 2, pba1)) {
        return fail("pba region membership");
    }

    aissd_ftl_set_qos(ftl, &qos);

    wbuf = malloc(PAGE_SIZE);
    rbuf = malloc(PAGE_SIZE);
    ns1_buf = malloc(PAGE_SIZE);
    ns2_buf = malloc(PAGE_SIZE);
    if (!wbuf || !rbuf || !ns1_buf || !ns2_buf) {
        return fail("alloc");
    }
    memset(wbuf, 0xA5, PAGE_SIZE);
    memset(rbuf, 0, PAGE_SIZE);
    memset(ns1_buf, 0x11, PAGE_SIZE);
    memset(ns2_buf, 0x22, PAGE_SIZE);

    /* NS isolation: same LBA on NS1 vs NS2 must not share media. */
    aissd_io_desc_init(&wr_ns1, AISSD_IO_WRITE, 7, 0, 1);
    wr_ns1.ruh = 1;
    wr_ns1.traffic_class = AISSD_TC_BW_WRITE;
    wr_ns1.buf = ns1_buf;
    wr_ns1.buf_len = PAGE_SIZE;
    wr_ns1.host_tag = 0x1001;

    aissd_io_desc_init(&wr_ns2, AISSD_IO_WRITE, 7, 0, 2);
    wr_ns2.ruh = 2;
    wr_ns2.traffic_class = AISSD_TC_BW_WRITE;
    wr_ns2.buf = ns2_buf;
    wr_ns2.buf_len = PAGE_SIZE;
    wr_ns2.host_tag = 0x2002;

    if (aissd_ftl_submit(ftl, &wr_ns1) != AISSD_OK ||
        aissd_ftl_submit(ftl, &wr_ns2) != AISSD_OK) {
        return fail("ns write submit");
    }
    pba1 = aissd_ftl_l2p_lookup(ftl, 1, 7);
    pba2 = aissd_ftl_l2p_lookup(ftl, 2, 7);
    if (pba1 == pba2) {
        return fail("ns l2p collision");
    }
    if (!aissd_qos_fdp_pba_in_region(&qos, 1, pba1) ||
        !aissd_qos_fdp_pba_in_region(&qos, 2, pba2)) {
        return fail("ns placement region");
    }
    (void)aissd_ftl_poll_complete(ftl, done, 8);

    aissd_io_desc_init(&wr, AISSD_IO_WRITE, 9, 0, 1);
    wr.ruh = 1;
    wr.buf = wbuf;
    wr.buf_len = PAGE_SIZE;
    wr.host_tag = 0x1111;

    if (aissd_ftl_submit(ftl, &wr) != AISSD_OK) {
        return fail("write submit");
    }
    if (aissd_ftl_gc_may_run(ftl) != 1) {
        return fail("gc should still be allowed after BW_WRITE");
    }

    aissd_io_desc_init(&rd, AISSD_IO_READ, 9, 0, 1);
    rd.buf = rbuf;
    rd.buf_len = PAGE_SIZE;
    rd.host_tag = 0x2222;
    /* io_desc_init already sets LAT_READ for reads; suspend GC on submit. */

    if (aissd_ftl_submit(ftl, &rd) != AISSD_OK) {
        return fail("read submit");
    }
    if (aissd_ftl_gc_may_run(ftl) != 0) {
        return fail("gc should be suspended after LAT_READ");
    }

    blocked_before = aissd_ftl_stats(ftl)->gc_blocked_ticks;
    if (aissd_ftl_gc_tick(ftl) != 0) {
        return fail("gc tick should be blocked under LAT_READ");
    }
    if (aissd_ftl_stats(ftl)->gc_blocked_ticks <= blocked_before) {
        return fail("gc blocked ticks did not increase");
    }

    n = aissd_ftl_poll_complete(ftl, done, 4);
    if (n != 2) {
        return fail("expected 2 completions for wr+rd");
    }
    if (memcmp(wbuf, rbuf, PAGE_SIZE) != 0) {
        return fail("readback mismatch");
    }
    if (aissd_nand_sim_time_us(nand) == 0) {
        return fail("sim time not advanced");
    }

    free(wbuf);
    free(rbuf);
    free(ns1_buf);
    free(ns2_buf);
    aissd_ftl_destroy(ftl);
    aissd_nand_destroy(nand);

    puts("smoke_io_desc: PASS");
    return 0;
}
