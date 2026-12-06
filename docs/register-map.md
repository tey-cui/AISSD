# AISSD AXI-Lite Register Map (FPGA Stage A / HW-sim ICD)

> Clean-room MMIO map for `rtl/fpga/axi_lite_mmio.sv`.  
> Not NVMe BAR0; used by soft CPU / JTAG-AXI / TB until a real PCIe EP lands.  
> Related: [`hw-sim-prototype.md`](./hw-sim-prototype.md) · Project kickoff `ssd-design-kickoff.md`

Address space: **8-bit byte address**, **32-bit data**, AXI4-Lite slave.

## Command / completion path

| Offset | Name | R/W | Fields |
|--------|------|-----|--------|
| `0x00` | `CMD_CTRL` | R/W | `[1:0]` op (`0` read, `1` write); `[10:8]` traffic class; write with `[31]=1` doorbells into WRR ingress |
| `0x04` | `CMD_LBA` | R/W | `[15:0]` LBA |
| `0x08` | `CMD_IDS` | R/W | `[7:0]` NSID; `[15:8]` RUH; `[23:16]` tag |
| `0x0C` | `CMD_WDATA` | R/W | 32-bit write payload (sim data word) |
| `0x10` | `STATUS` | R | `[0]` cmd_ready; `[1]` cpl_valid; `[2]` gc_may_run |
| `0x14` | `CPL_META` | R | `[7:0]` tag; `[9:8]` status; `[18:16]` FDP region |
| `0x18` | `CPL_RDATA` | R | completion read data |
| `0x1C` | `GC_CTRL` | R/W | write `[0]` pulse `gc_resume`; `[1]` sticky `tg_enable` |
| `0x20` | `NAND_READS` | R | NAND model read count |
| `0x24` | `NAND_WRITES` | R | NAND model write count |
| `0x28` | `NAND_BUSY` | R | busy cycle accumulator |
| `0x2C` | `GC_SUSP_CNT` | R | GC suspend events |
| `0x30` | `TG_ISSUED` | R | on-chip traffic-gen issued |
| `0x34` | `TG_COMPLETED` | R | on-chip traffic-gen completed |
| `0x38` | `CPL_POP` | W | any write → one-cycle `cpl_ready` |

## WRR (credit-based, mirrors C `qos_fdp`)

| Offset | Name | R/W | Fields |
|--------|------|-----|--------|
| `0x3C` | `WRR_CFG` | R/W | `[0]` `use_default_wrr` (1 = C defaults 8/4/4/2/1) |
| `0x40` | `WRR_W01` | R/W | `[7:0]` weight TC0; `[23:16]` weight TC1 — writing clears `use_default` |
| `0x44` | `WRR_W23` | R/W | `[7:0]` TC2; `[23:16]` TC3 |
| `0x48` | `WRR_W4` | R/W | `[7:0]` TC4 |
| `0x4C` | `WRR_LAST` | R | `[2:0]` last granted TC |
| `0x50` | `WRR_G0` | R | grant count TC_LAT_READ |
| `0x54` | `WRR_G1` | R | grant count TC_BW_READ |
| `0x58` | `WRR_G2` | R | grant count TC_BW_WRITE |
| `0x5C` | `WRR_G3` | R | grant count TC_META |
| `0x60` | `WRR_G4` | R | grant count TC_BG |

Unmapped reads return `0xDEAD_A15D`.

## Module boundary notes

```
axi_lite_mmio ──cmd/cpl/wrr──► aissd_ctrl_top
                                   │
                                   ├─ mq_wrr_ingress (per-TC FIFOs + credit WRR)
                                   ├─ qos_fdp_place
                                   ├─ ftl_l2p
                                   └─ nand_timing_model
```

Self-check: `make hw-sim` runs `tb/tb_axi_lite_regs.sv` after the main datapath TB.
