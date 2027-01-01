# Address translation

The SGX graphics engines and the display fetch through separate translation
systems. This chapter explains the addresses the units consume, how requesters
choose a directory, and when a mapping can be withdrawn. [Kernel memory](../internals/kernel/memory.md)
owns buffer creation and the shared-memory API. [Shared memory bus](memory-bus.md) covers how
the CPU, SGX, display and decoder compete for DRAM.

<a id="address-spaces"></a>

## Translation systems

Display PGETBL is at BAR0 + `0x2020`. The SGX directory base (`BIF_BASE0`) on Poulsbo
is at BAR0 + `0x40000` + `0xc84`. Display GTT has one 32-bit PTE per
4096-byte aperture page. These are independent translation systems.

Linux derives stolen-memory and aperture limits from PCI configuration
and validates them before constructing display mappings. See
[display GTT geometry](#display-aperture) and the
[display handoff](../internals/kernel/display.md#firmware-and-display-handoff).

The [Q550/C](../devices/tablets/fujitsu-stylistic-q550.md#display) displays through a table at `0x7fec0000`
after the driver writes
`0x7fec0001`. Its control register reads the address with the enable bit
clear ([HW-GMA600-008](../re/register.md#hw-gma600-008)). The driver
therefore compares only the table's base on Oak Trail, and the base and the
enable bit on Poulsbo. [Display validation and aperture
checks](../internals/kernel/display.md#static-source-and-cache-custody)

## USE code banks

[Shader code banks](shaders.md#code-banks-and-entry-units) owns the
bank-base and task-entry units.

## Display aperture

Display aperture size, GTT backing size and active PTE count have distinct units. For example, at
four bytes per entry, a 256 MiB aperture with 4 KiB pages needs 65,536 active entries in a 64-page
GTT. A loop bounded by the count of storage pages writes just 64 entries.

One base comes from no BAR ([HW-ADDR-011](../re/register.md#hw-addr-011)): a device that reports
no aperture BAR gets `0x40000000`, 128 MiB long. That is Linux gma500's value. Of the supported
chips only Cedar Trail takes it.

Rebuild and restore must cover the active entries before display and IRQ setup advances. This
geometry describes the active translation range. A live pipe needs its own last-fetch witness.
[Display address and ownership](../internals/kernel/display.md#typed-display-lifetime-foundation)

## SGX pages and VA windows

SGX VAs are byte addresses. Physical PFNs index 4096-byte pages. Each directory has 1024 PDEs and
each table 1024 PTEs, covering 4 MiB per PDE.

On SGX535 the driver's depth class starts at `0x50000000`, with `0x5ffff000` as the exclusive end and a 20-MiB
per-object ceiling. A ZLS span must fit in one 256-MiB window because of its high-4/low-28 address
split; the kernel refuses a job whose span crosses one. See the project's [page and class
definitions](../../kernel/memory/poulsback_vm_layout.c).

## Requester routing

`BIF_BANK0` routes requesters to directory slots. The 3D route selects
pixel writes, pixel USE fetches and pixel PDS fetches. A remapped PTE needs
`INVALDC` before reuse. Routing, code fetch and data visibility remain
separate checks.

The 2D core writes through `BANK0.TA` and reads through `BANK0.2D`.
Both must name the job's directory for a copy. The driver programs
`TWOD_REQ_BASE = 0xd0000000` for the 256-MiB offset window.
A 2D copy in another file's directory may overlap a raster pass using the
3D directory. The driver keeps directory slots and scene owners pinned
during their use.

A TA-requester access can follow the observed TA-finished/TPC-flush event boundary during TA/raster
overlap. A completion event alone cannot establish that the scene pages are no longer reachable
([HW-ADDR-007](../re/register.md#hw-addr-007--late-ta-requester-access)).

`BANK0.TA` and `BANK0.3D` name the 3D jobs' slot while a TA pass runs or a raster is queued or runs.
A running 2D job moves `BANK0.TA` and `BANK0.2D` to its own slot, during a raster too; it never runs
during a TA pass. [Engine scheduling](../internals/kernel/engine.md#p3-engine)

## Visibility and handoffs

With snooped PTEs, the 2D core reads CPU-written WB source data and writes WB
destinations without explicit cache maintenance. The checked cases include
CPU-dirty and evicted source/destination cache lines.

PDS DMA and index fetch read CPU-written WB BOs through snooped PTEs. Checked
VBO/IBO application images match the CPU vertex path. Other GPU requesters
and writes need their own visibility rules.

The pixel back end can write a target in the 2D VA class using WB pages with
snooped PTEs or WC SCANOUT pages with non-snooped PTEs. A 2D job in another
file can then copy the frame, ordered by the target's `dma_resv` and the
executor's directory-cache invalidation. The
[windowed Present path](../internals/kernel/engine.md#clients) uses this handoff.

## Resident program protection

The project sets PTE bit 4 for Event data master (EDM) protection on
the microkernel's snooped data pages; its code pages carry no protection.
The program runs so on every chip with an SGX535. On one Poulsbo machine, a 2D write to
the protected scratch page reported BIF interrupt status `0x4` and the page
address, and left the word unchanged. The next reset recovered.
Other requesters need their own evidence.

## Fault causes

The driver reads bit 14 of the fault status (`BIF_INT_STAT`) as one of two causes; bits 13:0 name the
requester. It prints the cause in words beside the status in the kernel log, in debugfs and in the
hang dump ([diagnostics](../internals/kernel/diagnostics.md#hang-dump)):

| Status | Words | Basis |
| --- | --- | --- |
| Bit 14 set | `no valid page` | Recorded faults at unmapped addresses, `0x4002` among them, on Poulsbo machines |
| Bit 14 clear, a requester bit set | `the page likely refused the access` | One observed case: the write to an EDM-protected page [above](#resident-program-protection) |
| Neither | `unknown cause` | |

Recorded faults support the first meaning. The second is a hypothesis that rests on the one case: a
read-only page or another requester may report differently. The page entries printed with the fault
show whether the page was valid when the driver looked.

On the SGX545 bits 15:0 name the requester. Bits 18:16 tell the kind of the fault, in values that are
not known, so its cause reads `unknown cause`; bit 19 stands at rest, too.

## Read-only pages

Linux's gma500 driver names PTE bit 2 read-only (`PSB_PTE_RO` in `psb_drv.h`) and bit 14 of the
fault status `PF_N_RW` (`_PSB_CBI_STAT_PF_N_RW` in `psb_reg.h`). The driver sets bit 2 on
[CODE buffers](../internals/kernel/memory.md#checked-code) and on nothing else; it reads bit 14 as
[above](#fault-causes).

This is not measured: neither that a write to such a page is refused, nor what it reports, nor that
every requester obeys the bit. A GPU write to such a page would decide it: the page unchanged and a
fault with bit 14 clear.

## Withdrawal and last use

An allocated page can remain reachable through an outstanding job, a code bank or scanout after
another user stops using it. The open [PSB retirement
path](../re/methods.md#observing-resource-retirement) follows recorded uses through completion, PTE
withdrawal, cache and translation changes, and page freeing.

A shared Windows cleanup acknowledgement gives a narrower observation. The host wait and counter do
not identify the last device write.

The project retains all reachable mappings when the GPU outcome is unknown. [Kernel memory locking
and lifetime](../internals/kernel/memory.md#memory-locking-and-lifetime)

## Limits

Bank selection, valid PTEs, coherency and access protection describe
different requirements. Successful rendering or readback does not establish
the last use of an exported BO or displayed framebuffer.

## How we know this

[Translation and pages](../re/register.md#hw-addr-001--display-and-sgx-translation),
[routing](../re/register.md#hw-addr-003--directory-routing-and-invalidation),
[coherency](../re/register.md#hw-cache-002--wb-coherence-on-the-2d-core),
[protection](../re/register.md#hw-addr-008--edm-protected-pages) and
[last use](../re/register.md#hw-ret-001--resource-last-use).
