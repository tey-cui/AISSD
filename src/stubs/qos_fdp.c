/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "qos_fdp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void aissd_qos_fdp_init_defaults(aissd_qos_fdp_t *q)
{
    uint32_t i;

    if (!q) {
        return;
    }
    memset(q, 0, sizeof(*q));
    q->wrr.weight[AISSD_TC_LAT_READ] = 8;
    q->wrr.weight[AISSD_TC_BW_READ] = 4;
    q->wrr.weight[AISSD_TC_BW_WRITE] = 4;
    q->wrr.weight[AISSD_TC_META] = 2;
    q->wrr.weight[AISSD_TC_BG] = 1;
    for (i = 0; i < AISSD_TC_COUNT; i++) {
        q->wrr.remain[i] = 0;
    }
}

int aissd_qos_fdp_apply_line(aissd_qos_fdp_t *q, const char *line)
{
    unsigned tc, weight, ruh, region, nsid;
    unsigned long long base, count;
    uint32_t i;

    if (!q || !line) {
        return -1;
    }
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    if (*line == '#' || *line == '\0' || *line == '\n') {
        return 0;
    }

    if (sscanf(line, "wrr %u %u", &tc, &weight) == 2) {
        if (tc >= AISSD_TC_COUNT) {
            return -1;
        }
        q->wrr.weight[tc] = (uint16_t)weight;
        /* Force refill on next pick so new weights take effect cleanly. */
        for (i = 0; i < AISSD_TC_COUNT; i++) {
            q->wrr.remain[i] = 0;
        }
        return 0;
    }
    if (sscanf(line, "ruh %u %u", &ruh, &region) == 2) {
        if (region >= AISSD_FDP_MAX_REGIONS) {
            return -1;
        }
        for (i = 0; i < q->ruh_count; i++) {
            if (q->ruh_table[i].ruh == (uint16_t)ruh) {
                q->ruh_table[i].region_id = (uint16_t)region;
                q->ruh_table[i].valid = 1;
                return 0;
            }
        }
        if (q->ruh_count >= AISSD_FDP_MAX_RUH) {
            return -1;
        }
        q->ruh_table[q->ruh_count].ruh = (uint16_t)ruh;
        q->ruh_table[q->ruh_count].region_id = (uint16_t)region;
        q->ruh_table[q->ruh_count].valid = 1;
        q->ruh_count++;
        return 0;
    }
    if (sscanf(line, "region %u %llu %llu", &region, &base, &count) == 3) {
        if (region >= AISSD_FDP_MAX_REGIONS || count == 0) {
            return -1;
        }
        q->regions[region].pba_base = (uint64_t)base;
        q->regions[region].pba_count = (uint64_t)count;
        q->regions[region].next_free = 0;
        q->regions[region].alloc_count = 0;
        q->regions[region].valid = 1;
        return 0;
    }
    if (sscanf(line, "ns %u %u", &nsid, &region) == 2) {
        if (nsid == 0 || nsid >= AISSD_FDP_MAX_NS ||
            region >= AISSD_FDP_MAX_REGIONS) {
            return -1;
        }
        q->ns_home[nsid].home_region = (uint16_t)region;
        q->ns_home[nsid].valid = 1;
        return 0;
    }
    return -1;
}

uint16_t aissd_qos_fdp_region_for_ruh(const aissd_qos_fdp_t *q, uint16_t ruh)
{
    uint32_t i;

    if (!q || ruh == 0) {
        return 0;
    }
    for (i = 0; i < q->ruh_count; i++) {
        if (q->ruh_table[i].valid && q->ruh_table[i].ruh == ruh) {
            return q->ruh_table[i].region_id;
        }
    }
    return 0;
}

uint16_t aissd_qos_fdp_region_for_io(const aissd_qos_fdp_t *q, uint32_t nsid,
                                    uint16_t ruh)
{
    uint16_t region;

    if (!q) {
        return 0;
    }
    region = aissd_qos_fdp_region_for_ruh(q, ruh);
    if (region != 0) {
        return region;
    }
    if (nsid > 0 && nsid < AISSD_FDP_MAX_NS && q->ns_home[nsid].valid) {
        return q->ns_home[nsid].home_region;
    }
    return 0;
}

uint64_t aissd_qos_fdp_alloc_pba(aissd_qos_fdp_t *q, uint16_t region_id)
{
    aissd_region_layout_t *r;
    uint64_t pba;

    if (!q || region_id >= AISSD_FDP_MAX_REGIONS) {
        return UINT64_MAX;
    }
    r = &q->regions[region_id];
    if (!r->valid || r->next_free >= r->pba_count) {
        return UINT64_MAX;
    }
    pba = r->pba_base + r->next_free;
    r->next_free++;
    r->alloc_count++;
    return pba;
}

int aissd_qos_fdp_pba_in_region(const aissd_qos_fdp_t *q, uint16_t region_id,
                               uint64_t pba)
{
    const aissd_region_layout_t *r;

    if (!q || region_id >= AISSD_FDP_MAX_REGIONS) {
        return 0;
    }
    r = &q->regions[region_id];
    if (!r->valid || r->pba_count == 0) {
        return 0;
    }
    return (pba >= r->pba_base) && (pba < r->pba_base + r->pba_count);
}

int aissd_qos_fdp_regions_disjoint(const aissd_qos_fdp_t *q, uint16_t a,
                                  uint16_t b)
{
    const aissd_region_layout_t *ra;
    const aissd_region_layout_t *rb;
    uint64_t a0, a1, b0, b1;

    if (!q || a >= AISSD_FDP_MAX_REGIONS || b >= AISSD_FDP_MAX_REGIONS ||
        a == b) {
        return 0;
    }
    ra = &q->regions[a];
    rb = &q->regions[b];
    if (!ra->valid || !rb->valid) {
        return 0;
    }
    a0 = ra->pba_base;
    a1 = ra->pba_base + ra->pba_count;
    b0 = rb->pba_base;
    b1 = rb->pba_base + rb->pba_count;
    return (a1 <= b0) || (b1 <= a0);
}

int aissd_qos_fdp_selfcheck(const aissd_qos_fdp_t *q)
{
    uint32_t i;
    uint32_t j;
    uint16_t rid;

    if (!q) {
        return -1;
    }

    for (i = 0; i < q->ruh_count; i++) {
        if (!q->ruh_table[i].valid) {
            continue;
        }
        rid = q->ruh_table[i].region_id;
        if (rid >= AISSD_FDP_MAX_REGIONS || !q->regions[rid].valid ||
            q->regions[rid].pba_count == 0) {
            return -1;
        }
    }

    for (i = 0; i < AISSD_FDP_MAX_NS; i++) {
        if (!q->ns_home[i].valid) {
            continue;
        }
        rid = q->ns_home[i].home_region;
        if (rid >= AISSD_FDP_MAX_REGIONS || !q->regions[rid].valid) {
            return -1;
        }
    }

    for (i = 0; i < AISSD_FDP_MAX_REGIONS; i++) {
        if (!q->regions[i].valid) {
            continue;
        }
        if (q->regions[i].pba_count == 0) {
            return -1;
        }
        for (j = i + 1; j < AISSD_FDP_MAX_REGIONS; j++) {
            if (!q->regions[j].valid) {
                continue;
            }
            if (!aissd_qos_fdp_regions_disjoint(q, (uint16_t)i, (uint16_t)j)) {
                return -1;
            }
        }
    }
    return 0;
}

static int tc_eligible(const uint8_t *eligible, uint32_t tc)
{
    if (!eligible) {
        return 1;
    }
    return eligible[tc] != 0;
}

static void wrr_refill(aissd_qos_fdp_t *q)
{
    uint32_t i;

    for (i = 0; i < AISSD_TC_COUNT; i++) {
        q->wrr.remain[i] = q->wrr.weight[i];
    }
}

static int wrr_any_ready(const aissd_qos_fdp_t *q, const uint8_t *eligible)
{
    uint32_t i;

    for (i = 0; i < AISSD_TC_COUNT; i++) {
        if (q->wrr.remain[i] > 0 && tc_eligible(eligible, i)) {
            return 1;
        }
    }
    return 0;
}

static int wrr_any_weight(const aissd_qos_fdp_t *q, const uint8_t *eligible)
{
    uint32_t i;

    for (i = 0; i < AISSD_TC_COUNT; i++) {
        if (q->wrr.weight[i] > 0 && tc_eligible(eligible, i)) {
            return 1;
        }
    }
    return 0;
}

aissd_traffic_class_t aissd_qos_fdp_wrr_pick_eligible(aissd_qos_fdp_t *q,
                                                      uint32_t *cursor,
                                                      const uint8_t *eligible)
{
    uint32_t start;
    uint32_t i;
    uint32_t idx;
    int pass;

    if (!q || !cursor) {
        return AISSD_TC_LAT_READ;
    }

    for (pass = 0; pass < 2; pass++) {
        if (!wrr_any_ready(q, eligible)) {
            if (!wrr_any_weight(q, eligible)) {
                *cursor = (*cursor + 1) % AISSD_TC_COUNT;
                return AISSD_TC_LAT_READ;
            }
            wrr_refill(q);
        }
        start = *cursor % AISSD_TC_COUNT;
        for (i = 0; i < AISSD_TC_COUNT; i++) {
            idx = (start + i) % AISSD_TC_COUNT;
            if (q->wrr.remain[idx] > 0 && tc_eligible(eligible, idx)) {
                q->wrr.remain[idx]--;
                *cursor = idx + 1;
                return (aissd_traffic_class_t)idx;
            }
        }
        /* Refill already tried; force another refill path. */
        wrr_refill(q);
    }

    *cursor = (*cursor + 1) % AISSD_TC_COUNT;
    return AISSD_TC_LAT_READ;
}

aissd_traffic_class_t aissd_qos_fdp_wrr_pick(aissd_qos_fdp_t *q, uint32_t *cursor)
{
    return aissd_qos_fdp_wrr_pick_eligible(q, cursor, NULL);
}
