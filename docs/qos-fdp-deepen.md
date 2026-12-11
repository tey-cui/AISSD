# WP2 deepen: QoS / FDP / multi-NS

> Stacks on design-kickoff credit WRR + AXI-Lite ICD.  
> Related: [`prototype-design.md`](./prototype-design.md) · [`hw-sim-prototype.md`](./hw-sim-prototype.md) · [`register-map.md`](./register-map.md) · Project kickoff `docs/ssd-design-kickoff.md`

## What deepened

| Area | C twin | RTL / TB |
|------|--------|----------|
| RUH→region→PBA | `region_for_io`, `pba_in_region`, `selfcheck`, region `alloc_count` | `qos_fdp_place` RUH map + bump bases 64/128 |
| Namespace | `ns <id> <home_region>`; NS-scoped L2P `(nsid,lba)` | `nsid` into placer; ruh=0 uses NS home |
| Isolation | Same LBA on NS1/NS2 → disjoint PBAs in region1/2 | TB asserts RUH1→reg1, RUH2→reg2, NS homes |
| WRR + GC | Eligible credit WRR in `proto_drain`; GC blocked while LAT_READ batches run | Mixed TC0/TC2 window + GC suspend self-check |

## Config lines

```text
wrr <tc> <weight>
ruh <id> <region>
region <id> <pba_base> <pba_count>
ns <nsid> <home_region>    # used when ruh==0
```

Resolution order: **RUH map wins**, else **NS home**, else fallback.

## Verification

```bash
make smoke    # WRR credit ratio, FDP selfcheck, NS L2P/placement, GC block
make proto    # mixed AI traffic + NS isolation + WRR/GC mid-drain
make hw-sim   # RTL twin: NS home, RUH regions, WRR window, GC suspend
make fpga-lint
```

No Cosmos+ GPL RTL/firmware is vendored.
