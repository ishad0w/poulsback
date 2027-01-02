# Kernel memory

Client memory for the GPU and the decoder is [buffer
objects](../../reference/glossary.md#buffer-object) (BOs) in per-file SGX address spaces; the
[engine](engine.md#p3-engine) runs jobs against these spaces. The display also shows gma500's own
objects: the console and dumb buffers.

## Buffer objects and per-file address spaces

Typed XRGB8888 and ARGB8888 primary and cursor framebuffers use `SCANOUT` BOs. Overlay
framebuffers also accept page-backed CPU_WC BOs (XRGB8888 and YUV) and, for YUV, eligible
non-stolen gma500 objects ([display](overlay.md#overlay-plane)).

### Address space

**Address space (`kernel/memory/poulsback_vm.c`).** Every open file owns one SGX page
directory and a `drm_mm` VA allocator.

- Jobs and scenes hold VM references after file close. A frozen VM or one with
  retained mappings stays held for the boot.
- Page tables are allocated on the first mapping in their 4 MiB and freed with the
  last.
- PTEs and PDEs are written, then flushed with `clflush`.
- The [engine](engine.md#p3-engine) installs the 3D job's directory in BIF slot 0 and
  the 2D job's in slot 1, and pulses `INVALDC` after routing changes.

**Unmapping under the GPU.** A job holds only the BOs it lists, but may reach any VA of its
file's space. So an unmap also pulses `INVALDC` while a job of that space is on the GPU, or is a
chained job the microkernel may start on its own. It pulses the decoder's `INVALDC` too while a
decode job of that space runs.

The pulse comes after the PTEs are cleared and an emptied table is unlinked, and before the table
or the BO's pages may be freed (PSB's `psb_mmu_remove_pages` → `psb_mmu_flush`).

A failed pulse stops the unit it was for (HOLD) and keeps the mapping's node, table and pages.
So does a loss during the clear, which the check after the engine's pulse sees. A failed
map's clear keeps its node the same way.

**Mapping lifetime.** A BO's mapping in a file goes with the last of its handles there and of the
jobs that resolved it through one (`kernel/gem/poulsback_bo_use.c`, host-tested).

A job holds the mapping from `SUBMIT`'s resolution until the job is released, so its VA stays
mapped even when the last handle closes before the job's fence is published. Closing the last
handle therefore waits for nothing: other files' jobs use their own mappings.

A frozen mapping, or one whose invalidation failed, stays held rather than being unmapped under
the GPU.

### Address-space locking

Two locks protect an address space:

- **The VM mutex** serializes mapping writers.
- **An inner raw spinlock** protects the CPU's PDE/PTE fault snapshot against table
  publication, PTE changes and table detachment. Each critical section copies or stores
  only those words and the table pointer; allocation, cache flushing and freeing run
  outside it.

An IRQ reader holds a VM reference through its job and never takes the VM mutex.

The HOLD decision is serialized with PDE and PTE stores: a held space receives no later
table store, though a flush of an earlier store may finish. Which spaces are held:
[lifetime](#memory-locking-and-lifetime).

Detached tables are freed only after the snapshot lock is released. At final VM release
no reference-owning reader remains. The lock nests inside the VM mutex or the engine IRQ
lock and never calls back into either. The snapshot describes CPU page-table memory, not
the contents of the GPU's BIF cache.

### Fixed layout

**Fixed layout (`kernel/memory/poulsback_vm_layout.c`, host-tested).** One layout for
every file. The [core](../../architecture/gpu-cores.md#the-core-profile) sets three things: how many
code windows there are, where the depth and the 2D class lie, and where the space ends. The table is
that of SGX535.

The last page of PDS, depth, general and 2D is never mapped, as EMGD leaves
one at the end of every heap. So an access past a class's last BO faults instead of
reaching the next range (2D: a wrap onto the scratch page). The 1 MiB scene slot
likewise keeps its last page unmapped.

Nothing is mapped in the megabyte below the USE code, which a relative branch of SGX545 could reach
from the first window. The [check](#checked-code) refuses such a branch; the layout holds if it ever
misses one. A task's start lies up to 2 MiB above a code base: below `0x40480000`, or below
`0x200000` for a [bank that no task uses](engine.md#bring-up). Neither range maps anything but
checked code.

| Range | Class | Constraint |
| --- | --- | --- |
| `0x20000000`–`0x2FFFEFFF` | PDS programs | MTE PDS pointers are 28-bit offsets from `PDS_EXEC_BASE` |
| `0x30000000`–`0x33FFFFFF` | device: parameter buffer, kernel objects | TA/3D request base `0x30000000`, 256 MiB window |
| `0x34000000`–`0x3FEFFFFF` | parameter: background objects | `BGOBJTAG` holds a 24-bit offset in 16-byte units from the 3D request base |
| `0x40000000`–`0x402FFFFF` | USE code | six 512 KiB windows; window *w* is USE code bank 3 + 2*w* for the vertex data master and 4 + 2*w* for the pixel one, so any code BO serves both; a code BO never crosses a window. A core with fewer [code banks](../../architecture/gpu-cores.md#the-core-profile) has only the first windows |
| `0x48000000`–`0x49FFFFFF` | device: DPM tables | 4 MiB aligned so its page tables can be shared; the free list's links in them are those of the space whose list is loaded, out of reach of another space's jobs ([owner change](engine.md#bring-up)) |
| `0x4C000000`–`0x4FFFFFFF` | device: scene buffers | scene in `0x4xxxxxxx` (heap layout policy) |
| `0x50000000`–`0x5FFFEFFF` | depth | ZLS takes the top four address bits once and 28-bit bases, so a depth buffer stays in one 256 MiB window; a BO takes at most 20 MiB, our own limit, which fits the largest [draw-mask scratch](../mesa/frames.md#draw-mask-across-partial-renders) (2048 × 2048 pixels at 5 bytes) |
| `0x60000000`–`0xCFFFEFFF` | general | TA and texture pointers are full 32-bit |
| `0xD0000000`–`0xD0000FFF` | device: 2D scratch page | the file's own page at `TWOD_REQ_BASE`, which ends every 2D job ([HW-2D-004](../../re/register.md)). Only with a 2D core |
| `0xD0001000`–`0xDFFFEFFF` | 2D | the 2D core addresses `TWOD_REQ_BASE` + 256 MiB; Mesa's window-system images and the X front live here, and the 3D core renders into them ([HW-ADDR-005](../../re/register.md)) |

**The 2D class is the class of images.** SGX545 has no 2D core, and there images and depth buffers
share `0xF0000000`–`0xFFFFEFFF`, up to the end of the address space. Its texture unit may lose bits of
an address and then read elsewhere; an address whose upper bits are ones is the least exposed. On two
tablets 41.8 million texel reads from `0xF0100000` to `0xFFFF0000` were all right. So were 10.5 million
from `0x60043000` to `0x64043000`: we have not seen the loss outside the range either, which does not
prove that it cannot happen there. The planes of a job still lie in one 256 MiB
window. A client asks for the class and takes the address it gets. Mesa's own images, the X server's
pixmaps, the targets the VA driver draws into and, without a 2D core, its decoded pictures are of this
class. A buffer that Mesa imports may be of the general class: it has no such protection, and a job
that samples it is not refused yet.

Device ranges are never handed to a BO. Everything below `0x20000000` and from the core's end of the
space stays unmapped, `0xE0000000` on SGX535. The microkernel's code lies at `0xE0000000` on both cores, in
directories that no file's space uses; on SGX545 no class of a file's space covers `0xE0000000`–`0xEFFFFFFF` either. The 4 MiB at `0x4A000000` belongs to no class either: only the
video decoder's own directory maps it, for its private RENDEC, command and codec-state pages
([video](../video/va-driver.md#command-and-codec-state-storage)).

**Pages below 4 GiB.** Page-table words, directory bases and the overlay's register-image address hold
32 bits, and SGX, MSVDX and the display fetch with them. Every such page that the driver's own code
allocates therefore takes `POULSBACK_VM_GFP` (`poulsback_vm_layout.h`); gma500's own pages take
`GFP_DMA32` or lie under a 32-bit mapping mask, and probe sets a 32-bit DMA mask. On i686 kernel memory is below 4 GiB anyway; on x86_64
an ordinary page can lie above, and `poulsback_vm_pte` refuses its address with EFAULT. The
`alloc_page` of the vm, scene, engine, BO and video suites gives a page without the flag an address
above 4 GiB, so a flag forgotten there fails them; the overlay's suite does not check it.

**The 2D request base.** Probe programs `TWOD_REQ_BASE` from this private SGX VA layout
after reset; 2D packets and per-file scratch mappings use the same base. The physical
PCI GATT aperture used for CPU/display mappings is separate and does not select a
requester VA. The engine still validates that the programmed base matches its layout
before taking ownership.

### Checked code

**The check (`kernel/memory/poulsback_code_check.c`, host-tested).** A shader runs with the access of
its GPU task, so the kernel looks at a client's shader code before the GPU can fetch it. The rule is
an allow-list over each 8-byte instruction. Every core has its own, which its
[profile](../../architecture/gpu-cores.md#the-core-profile) names:

- Arithmetic, texture, load and store instructions pass: their memory accesses go through the
  client's own page tables. A load or store with a reserved address mode, increment or size is
  refused. Stores cannot be refused: indexed local arrays and the loop witness need them.
- Of the special instructions (opcode 31) only the forms our compiler and frame programs use pass:
  `ba`, `br`, `nop`, `idf`, `wdf`, `limm`, `pcoeff`, `ptoff`, `atst8`, `depthf`, and `emit` to a
  pixel, to the MTE as state or as a vertex. Each is an exact form: a bit it does not define must be
  zero.
- Opcodes that the core does not have are refused: 26 and 27 on SGX535.

Every other special form is refused, those our [decoder](../../development/tools.md) cannot name
included, so a compiler that starts to use one needs a new row here first. For the other
ordinary opcodes the check looks at the opcode alone: it does not refuse their reserved fields.
On SGX535 the high word alone decides, so an instruction whose two words come from different writes is
still one that was checked. `tests/unit/test_code_check.py` holds both lists to the decoder.

**SGX545** has more to refuse, and the low word decides too:

| Instruction | What passes | Why |
| --- | --- | --- |
| `ba`, `phas` | a target below 65,536, counted from the code window's base; `phas` waiting for nothing, with wait 1 or 2, or as the last phase | the field has 18 bits, four windows |
| `br` | a target inside its own BO, counted from its place there | the same; a BO never crosses a window |
| Both branches | predicates 0 to 6 | 7 is none of a branch |
| `idf`, `wdf`, `nop`, `wop`, `emit` to the MTE and to the vertex cache block | the exact low word; counters 0 and 1, partition 0 | what the other bits do is not known |
| Opcode 26 | the multiply-add `ima32`, with no predicate | the divide by zero and the predicate's place are not known. Opcode 27 stays refused |
| Sample | one that returns a colour or a comparison | how many registers the others write is not known |
| Load, store | 8, 16 or 32 bits, linear; a store goes past the data cache | a written line would stay in the cache after the job and could reach the next client's memory, or be read by it |
| Any that names the special bank | as a destination number 0, the sink. As a source the constants, and of the core's registers the triangle's face and the pipe, one at a time | what a shader can do to the others is not known. A repeat may not run from the constants into them |

The registers of a task are not in this list: no word says how many the task has, and whether the core
stops a number beyond them is not known.

The check sees shader code only. The TA's control stream, the tasks' PDS programs and the state words of
an object lie in buffers that the client writes, and the kernel reads none of them. A word that the core
does not know there, as the shape or the pass type of an object, can stop the TA or the raster: that is a
loss, which the [recovery](../../architecture/lifetime.md#sgx-recovery) answers on both cores.

**The write (`BO_CODE_WRITE`, `poulsback_bo_code_write_ioctl`).** Each page's part is copied from the
client into one kernel page of the open file, checked there and stored from there, so what the client
does to its own memory during the call changes nothing. A part with a refused instruction is not
stored. Words are stored whole: a GPU task that fetches meanwhile sees an old or a new high word, both
checked. On SGX545 each instruction is stored whole, by one write of 8 bytes, because an old low word
beside a new high one could be a branch that nobody checked. That the core also fetches 8 bytes at
once is an assumption. The kernel page is made at the file's first write and has a lock of its own, so a client
whose memory is slow to read delays no other.

**Other writers.** The check holds only while nothing else changes the buffer. The CPU has no way but
`BO_CODE_WRITE`. The GPU has: a shader's stores and a job's pixels go to addresses that the client
chooses, and only the MMU's [read-only page bit](../../hardware/memory.md#read-only-pages) keeps them
out of a CODE BO. Its effect on these writes is not measured.

| Way into a CODE BO | What stops it |
| --- | --- |
| The client's CPU, by a map | `mmap` answers `EINVAL`, for a read-only map too |
| Another device or process, by a dma-buf | the export answers `EOPNOTSUPP` |
| A job's pixels and a shader's stores | the read-only bit in its PTEs, in every address space; not measured |
| A job's depth and stencil planes and mask scratch, and the counters the kernel writes for a query | `SUBMIT` answers `EINVAL` to a CODE BO listed `WRITE`, which each of them must be |
| The 2D core | its addresses are offsets from `TWOD_REQ_BASE`, above every CODE BO |
| The video decoder | takes only BOs of the general class and, without a 2D core, of the range of images and depth buffers |
| The display | reads only, and a CODE BO is no framebuffer or overlay image |
| What the pages held before | new pages are cleared, and a zero word is an instruction that passes |

A client cannot move a code bank to other memory: the code base registers are not in `SUBMIT`'s
[register table](engine.md#submit-limits-and-zls-bases).

**Known limit.** The check covers shader code. PDS programs, and the code bank each one selects, come
from the client unchecked. Whether a client can make the GPU run code it did not write this way is not
measured ([isolation between clients](../../using/limits.md#pds-programs-are-not-checked)).

### Backing budget

The live backing budget is the smaller of 320 MiB and a third of the RAM the kernel
manages (`totalram_pages()`):

| Machine | Budget |
| --- | --- |
| 1 GiB (MemTotal about 988 MiB) | 320 MiB, which holds from 960 MiB up |
| 512 MiB | about 165 MiB |

**Why 320 MiB.** One picture of 1920x1080 takes 8 MiB, twice one of 1366x768 and more than three
times one of 1024x600, and each window and the compositor hold several. With 256 MiB, five windows
stacked over a 1920x1080 screen filled the budget: frames were dropped and a program ended. With
320 MiB the same desktop ran without a refusal of the budget (measured on a device). The third of
the RAM leaves the rest to programs, as these pages stay pinned.

**One file's 2D range.** Window images live in the 2D range, which spans 256 MiB in each file. A file
maps the buffers it imports there too, so a compositor or an X server can fill its range before the
budget; on SGX545 its depth buffers are in there, too. Its next creation, 2D view or import then
gets `-ENOSPC`. No charge was refused, so `bo.refusals` does not count it, and the kernel log has no
line for it.

It is not an all-device memory bound. These stay outside it:

- the engine's fixed allocation: the 32 MiB parameter pool, the 256 KiB DPM page table area and
  the page tables and directory that map them;
- per-VM directories/scratch/page tables, object metadata and workqueue/scheduler
  overhead.

**Display reserve.** The budget keeps 32 MiB of headroom for display backing, enough for
two maximum-sized `SCANOUT` BOs. The reserve is capped at the total budget on a smaller
machine.

Only a valid `SCANOUT` allocation made by the current top-level DRM master file can use
it. These use ordinary capacity instead:

- lease files, including empty and revoked leases;
- authenticated nonmaster files;
- all scene pages.

A wlroots compositor allocates on such an empty lease, so its primary and hardware
cursor `SCANOUT` BOs are ordinary 2D charges.

The owner check holds the device's master mutex and captures eligibility before charging
or waiting for capacity. Ordinary admission subtracts the unused reserve from the
budget's remaining bytes. Eligible display backing consumes the reserve first and can use
other free capacity, but every allocation still fits under the same total cap.

**Eligibility lifetime.** Eligibility belongs to the backing allocation until its final
release:

- PRIME sharing, display pins and master handoff do not charge it again or change its
  category;
- creation rollback refunds both counters;
- HOLD, including failed WC-to-WB restoration, retains both;
- reclaim checks the projected total and display charges after job-owned backing is
  released, so it cannot promise ordinary capacity that would restore the display
  reserve instead.

**Limits.** This reserves budget capacity, not physical pages. Page allocation can still
fail. There are no per-client quotas, and a display master that retains buffers can
exhaust the budget. The [run metrics](diagnostics.md#run-metrics) distinguish total free
capacity from the capacity available to ordinary allocations.

**What a client is told.** `BO_BUDGET` (`poulsback_bo_budget_ioctl`) answers two sums, both read under the
account lock at once. The limit is the budget less the display reserve, what ordinary charges can
come to together on an idle machine: 288 MiB from 960 MiB of RAM up. The room is what is left of it at
that moment, whoever holds the rest. One buffer cannot have it all: each is bound by its address
class's limit, too. Mesa reports the two as the
[size of the video memory and the free part of it](../mesa/index.md#video-memory).

Neither is a figure of a single client, but the room is the sum of all of them, exact to the page. So
any client that may open the render node can ask again and again, and see when the others allocate and
free GPU memory, and how much. That is accepted: it names no client and shows no content.

### Buffer objects

**Buffer objects (`kernel/gem/poulsback_bo.c`).** A private GEM BO owns its pinned page
array, VA mappings and PRIME operations.

**Charging.** BOs and scenes share one budget. Scenes charge their page-rounded backing
before the physical allocation; a failure rolls it back once.

**Over the budget.** A charge over the budget is a capacity error, `-ENOSPC`, never a
stop. Before refusing, it waits up to 2 s ([the job timeout](execution.md#deciding-the-loss)), only
while the backing that unreleased jobs alone hold could make room.

That backing is BOs with no handle, export, CPU map, display pin or kept mapping, and scenes whose
context is gone. The charge checks again at each release, until it fits or that is no longer so.

- Live handles are never reclaimed.
- After a HOLD nothing waits, as held jobs are never released. What a recovery holds stays charged,
  but no charge waits for it.
- A `BO_CREATE` with `POULSBACK_BO_NO_WAIT` never waits: its caller frees what it holds
  and retries without the flag, so the kernel then waits only for other jobs.
- A mapped scene releases its charge only after successful unmap; HOLD retains its
  node/pages/charge.

**Module lease.** Every BO acquires one backing module lease before GEM/page/cache-attribute
initialisation. Normal final release returns its pages and charge, frees metadata, then drops
that lease.

A retained mapping keeps its BO reference, lease and charge even after all file/job/export owners
vanish. If final WC→WB restoration fails, pages, charge and the same lease stay held for the
boot; metadata cleanup does not refund the allocation or permit module reload.

**Cache modes.**

| Mode | Pages and PTEs |
| --- | --- |
| Default CPU cache mode | write-back pages with snooped SGX PTEs |
| `CPU_WC` | write-combined pages with non-snooped PTEs |

A CODE BO takes only `CPU_WC` (`EINVAL` without it): whether the GPU's instruction fetch snoops the
CPU's cache is not measured, and write-combined code does not depend on it. Its PTEs are read-only
(bit 2).

`POULSBACK_BO_SCANOUT` (only with `CPU_WC`, GENERAL or 2D class, at most 16 MiB) lets a
KMS framebuffer be made of the BO ([display](display.md#typed-display-lifetime-foundation)).
Its pages are WC for its life, so the display needs no cache flush, and the display's
claim is a GEM reference plus a display pin count.

**Per-file mappings.** A BO gets one VA in each file that holds handles to it
(`drm_gem_object_funcs.open`). The mapping goes with the last handle in that file
(`.close`) or, when a job still holds it, with that job's release, subject to the HOLD
rules above. [PRIME and CPU access](#buffer-object-prime-and-cpu-access) are described
below.

### 2D views

- **What.** `BO_CREATE` with `POULSBACK_BO_VIEW_2D` makes a second object of the 2D class over
  the pages of a `CPU_WC` GENERAL BO of the same file (the `parent` handle; size equal to the
  parent's). The view's PTEs point at the parent's pages, non-snooped like the parent's.
    - The view holds a reference on the parent for its life and uses the parent's reservation, so a
      job that lists it orders after the parent's writers (a decode's write fence) and its own fence
      lands where the parent's users see it.
    - It takes no budget and pins no page the parent does not; a parent that only its view's jobs
      hold counts as reclaimable, and one a HOLD keeps through its view counts once in the held
      bytes.
    - A parent has at most one live view; a view has no CPU map, export, framebuffer or display pin,
      and the decoder refuses it (2D class of a core with a 2D core).
    - `BO_INFO` reports it with `CPU_WC | VIEW_2D` and announces the feature as
      `POULSBACK_BO_FEATURE_2D_VIEW`.
- **Why.** The 2D core addresses only `TWOD_REQ_BASE` plus 256 MiB, the 2D class
  ([requester base](../../hardware/2d.md#requester-base)), and MSVDX targets must be GENERAL there
  ([video submission](../video/va-driver.md#submission-and-validation)).

    A view lets the 2D core copy a decoded surface into write-back memory without moving the
    surface: decode, overlay, exports and importers keep the GENERAL BO as before
    ([reading decoded surfaces](../video/va-driver.md#reading-decoded-surfaces)).

- **How we know.** The vendor's services map an existing allocation into another heap of the
  same device context (EMGD 1.18's device-memory mapping call, which wraps the source's pages in
  the destination heap), and its 2D library uses that call. The 2D core's copies between
  write-combined and write-back storage are verified
  ([rectangle execution](../../hardware/2d.md#rectangle-execution)). The `bo` host suite checks the
  view's fields, refusals, PTEs, reservation, references, lifetime and fault unwinding.
- **What it costs.** A kernel object and the page tables of its 2D-class VA in the file, the
  surface's size of the file's 256 MiB 2D range.

**Tests.** The `vm-layout` host suite checks ranges, limits, code-bank alignment and
PTE/PDE words. The `vm` host suite checks maps, unmaps and releases, both healthy and
frozen by the loss; see [kernel tests](../../../tests/kernel/README.md).

### SCH DRAM placement

The page allocator can prefer physical pages by DRAM address bits, separately for the
DISPLAY (`SCANOUT` BOs), GPU (every other BO, and scenes) and DPM (the parameter pool)
classes.

#### When placement applies

The page allocator enables Intel SCH (`8086:8100`) placement when:

- the graphics stolen range and Linux memory counts agree on 512 MiB, 1 GiB or 2 GiB
  installed; and
- there is more than 256 MiB of managed low memory.

DISPLAY prefers the set value of the primary bit. GPU and DPM prefer the clear value.

#### Address bits

- At 512 MiB, A28 can be bank bit B2 on a single ×16 rank or row bit R13 on a single ×8
  rank. For two 256 MiB ×16 ranks, it separates the ranks only with a contiguous rank map.
- Two 512 MiB ×8 ranks can also make A28 a row bit at 1 GiB.
- A29 and A30 can select a row or a rank depending on the layout.

| Installed | Rule |
| --- | --- |
| 512 MiB and 1 GiB (general) | the common bank bit A18 (B1) |
| 2 GiB | A28 (B2), with no secondary bit |

Source: Intel SCH 319537-003US, Tables 20–21 ([public documents](../../reference/public-documents.md#chipset-and-processor)).

The exact recorded Dell Inspiron 1210 and Fujitsu FMV-BIBLO LOOX U/C50N firmware board
identities retain their measured A28 physical-address preference at 1 GiB. Their DPM
pool also prefers A29 set when more than 512 MiB of low memory is managed. Other and
missing firmware identities use the bank-bit rules above.

#### Search passes

A matched aligned block has one value of every selected bit for all of its pages. The
buddy search and its reclaimable cache can therefore classify it by its first PFN.

- The A18 search uses order 4 and order 0.
- On 2 GiB SCH, the order-8 DISPLAY pass tries up to the number of whole 1 MiB blocks
  still needed plus 32. Smaller passes can fill the remainder.
- The allocator can relax a DPM secondary preference, then take any low-memory page.
- When placement is disabled, it uses ordinary order-0 allocation.

#### Recycled pages

A freed page stays in the cache under its own colour when the pool holds its last reference and
no memory cgroup is charged for it. (A charged page goes back to the allocator, which uncharges
it.)

An uncharged recycled page may serve a later accounted BO uncharged, as the order-8 and order-4
passes already do; the BO charge still bounds the total. The next allocation of that colour takes
it before any search and zeroes it.

A kernel that zeroes every allocation (`init_on_alloc`) zeroes each wrong-colour block
the search takes too. So reuse replaces the rejected order-8, order-4 and order-0
allocations a BO costs with one `clear_page` per page.

Cache limits:

- The cache holds at most 64 MiB, or a sixteenth of low memory if that is less.
- Each colour keeps at most 1,024 cached entries, so at most 4 MiB of recycled order-0
  pages per colour.
- A freed page may evict a cached block of the other colour while that colour holds
  more cached pages.
- The cache's page cap covers recycled pages as it covers stashed blocks, and the
  shrinker releases first from the colour holding more pages.

`poulsback_placement` in debugfs counts recycled and evicted pages, `recycle_released`
(no room) and `recycle_charged` (charged, still referenced elsewhere or highmem), and
each class's `rejected_pages`.

#### Splitting cached blocks

A request smaller than every cached entry of its colour splits the smallest larger one instead of
searching. It takes the pages it needs, and the rest stays in the same slot as one run of order-0
pages (an aligned block's pages share its colour bits), still zeroed if the block was.

A display search that stashes GPU-colour order-8 blocks therefore serves later small GPU BOs,
such as a lightmap rename's 64 pages.

A GPU order-8 pass rejects at most 8 blocks beyond the ones it needs, stashed or given back, before
it continues at order 4 and 0: each rejected block is 1 MiB that `init_on_alloc` zeroed. DISPLAY
and DPM keep their budgets.

debugfs counts `split` and `split_released` and prints each colour bucket's pages and
its entries by kind (order-0 pages and runs, order-4 and order-8 blocks). Split pages
come from stashed blocks, which are never charged. So a small accounted BO is usually
served uncharged rather than by the charged order-0 pass, as the order-8 and order-4
passes serve theirs.

#### Order-0 rejects

The order-0 pass rejects at most 4 pages per page it still needs (at most 256). Its
rejects go back to the page allocator when the pass ends and are the first pages it
hands out next, so a larger budget only repeats the same misses.

#### Stuck stash

The stash is stuck when it has no room for one more order-8 block and holds more of the
other colour than of the GPU's. A GPU search then cannot stash its rejects. It searches
through the same freed display-colour pages and falls back to them anyway.

So a GPU search that ends in the any-page fallback while the stash is stuck makes the
next 16 GPU allocations skip the search. They take their own colour's cached pages,
then the other colour's, then plain pages.

- The run ends as soon as the stash is no longer stuck.
- Each further futile search doubles it, up to 1,024.
- A search that needs no fallback resets it.
- A fallback while the stash has room starts no run.

While the stash is stuck, a GPU search also skips its order-8 pass, and its order-4 pass stops
after 4 rejects.

In any state, a GPU order-8 pass stops at the first reject the stash refuses and an order-4 pass
after 4: a refused reject comes back first from the page allocator, and a 1-4 MB create otherwise
zeroed up to 12 wrong-colour MiB for nothing.

Skipped allocations use up the display colour's cached pages, which frees the cap, so
stashing works again. Those pages were never charged, so an accounted GPU BO served this
way is not charged for them. DISPLAY and DPM always search. debugfs counts each class's
`skipped_allocs`.

### WC page pool

Changing a page's cache attribute is the main cost of a `CPU_WC` BO's create
(`set_pages_array_wc`) and free (`set_pages_array_wb`). `kernel/memory/poulsback_wcpool.c`
keeps the pages of freed `CPU_WC` BOs write-combined for the next `CPU_WC` create of the
same colour class (DISPLAY for SCANOUT, GPU otherwise; one class with placement off).
Only `BO_CREATE` and the BO's final free use it; scene and DPM pages do not.

- **Free.** A `CPU_WC` BO whose pages have no other reference hands them to the pool
  still WC, with no attribute call, and its charge and class totals in `metrics` drop as
  for any free. The pool then evicts its oldest pages beyond the bound. These take the
  WB path instead:
    - a BO larger than the bound;
    - a page referenced elsewhere;
    - a pool being torn down;
    - a pool after a failed WB restore.
- **Create.** The create first takes pooled pages of its class whose memory cgroup is the
  caller's (the one `__GFP_ACCOUNT` charges) or none, both read under one RCU read
  section. A kernel without `CONFIG_MEMCG` has none, so every pooled page fits. The colour pool supplies the rest, and only those get `set_pages_array_wc`.
    - If that allocation or attribute call fails, the create fails with `-ENOMEM`. The
      taken pages go back to the pool, where the re-add may evict its oldest pages, or, if
      the pool is being torn down or a WB restore has failed meanwhile, they are restored
      to WB and freed.

        When a restore on this path fails, its pages stay held for the boot and the failed BO keeps
        its whole charge and module reference, as a BO whose free fails its restore does; otherwise
        the create holds nothing.

    - Taken pages are zeroed through their WC direct-map address, then `wmb()`, before the
      BO has a handle.
    - A reused page stays charged to the memory cgroup that first allocated it; an
      uncharged one stays uncharged.

- **Bound and release.** At most min(4,096 pages, low memory / 48) are pooled: 16 MiB with
  1 GiB of RAM.
    - Pages older than 2 s (a work item every second while the pool holds pages),
      eviction, the shrinker (oldest first) and teardown restore WB on a whole batch in
      one call, then free the pages: the shrinker's to the page allocator, the others to
      the colour pool.
    - Pages whose restore fails stay held for the boot, and the pool takes no more pages.
      Their BOs' charges and module leases are already gone, so the first such failure
      takes one module reference that keeps the module from reloading. The shrinker
      reports such a batch as not freed.
    - In the driver's unload that reference makes the [module's exit](engine.md#hold-during-an-unload)
      wait until reboot. In the exit's own drain, after that check, it stops nothing: the pages stay
      held, unaccounted, while the module goes.
- **Teardown.** The colour pool's teardown (driver unload, module exit, a
  re-initialisation) first stops the pool taking pages, unregisters its shrinker,
  cancels the age work and drains it. A BO still alive frees later through the WB path.
- **Locking.** One spinlock guards the page list and counters; allocation, attribute
  calls, zeroing and frees run outside it, so reclaim during a create may enter the
  shrinker. A mutex serialises the age, shrink and teardown batches; the shrinker skips
  while one runs.
- **Memory cgroups.** The shrinker is not memory-cgroup aware: a capped cgroup's charged
  pages can stay pooled for up to 3 s while it reclaims for its own limit.

`poulsback_placement` in debugfs prints one `wcpool` line, all in pages except the times:

| Field | Meaning |
| --- | --- |
| `pages`, `bound` | Pooled pages and the bound |
| `hit_pages`, `miss_pages` | Hit and miss pages of successful WC creates |
| `memcg_skip_pages` | Pooled pages of the class a create skipped for another memory cgroup, counted once per create that scans past them |
| `adds` | Pages freed into the pool; a failed create's put-back is not one |
| `rel_age`, `rel_evict`, `rel_shrink`, `rel_teardown` | Pages released by each path |
| `restore_fail` | Pages of failed `set_pages_array_wb` calls, a BO's own included |
| `wc_ns`, `wc_pages` | Time and pages of every `set_pages_array_wc` call at create, failed calls included |
| `wb_ns`, `wb_pages` | Time and pages of every `set_pages_array_wb` call at pool release or a BO's WB-path free, failed calls included |

The `wcpool` host suite checks the pool's logic; `page-pools` checks the kernel side of both pools:
setup, shrinkers, the age work, teardown and this file
([kernel tests](../../../tests/kernel/README.md)).

## Memory, locking and lifetime

These rules decide when memory the GPU or the display can reach may be released, and
what happens when the GPU's outcome is unknown. They hold for every such object:

1. Validate handles, sizes and ownership once, where input enters (the ioctl).
2. Release storage only after the GPU and the display are done with it: a job holds
   references on its BOs, their mappings in its file and its file's address space until
   it is released; display pins last until the display releases them.
3. When the GPU's outcome is unknown, nothing it may still reach is released. An SGX loss is either
   a [recovery](execution.md#recovery) or a **HOLD** ([the loss](execution.md#the-loss)); in both,
   the stopped jobs' fences complete with `-EIO`, so waiters return.
    - A recovery resets the core and holds the address spaces of the jobs that may have reached the
      GPU, with those jobs' buffers and scenes. The other spaces go on.
    - A HOLD wedges the engine until reboot and freezes every address space that existed then.
    - A held space keeps every PTE, page table and page it maps, and its directory, through BO
      closes, scene releases and file closes, and its file's `BO_CREATE` returns `-EIO`.
    - A video HOLD holds the current and, when retained, previous address spaces
      named by MSVDX, and freezes nothing else
      ([hardware decode path](../video/va-driver.md#hardware-decode-path)).

`BO_INFO` can still return the retained mapping's VA for an existing BO. This is
metadata, not proof that new SGX work or a new mapping is admitted.

Closing a DRM file drops its contexts and then its address space without waiting: queued
and running jobs keep their context's entities, the address space and their buffers with
their own references ([execution](execution.md)).

## Buffer-object PRIME and CPU access

### Poulsback BOs

A BO exports as a dma-buf ([PRIME](../../reference/glossary.md#other-terms)) with its own
ops (DRM's GEM helpers, the BO's `dma_resv`).
Importing such a dma-buf on this device yields the same object, mapped into the
importing file's address space. The driver uses DRM's PRIME ioctls: the import hook
resolves only this device's own dma-bufs and refuses foreign ones.

CPU access to a BO is a shared `mmap` of the GEM fake offset or of the dma-buf (at any
page offset), with the BO's placement (WB or WC). A private (copy-on-write) map is
refused with `-EINVAL`.

### gma500 dumb buffers

A page-backed gma500 object (a dumb buffer) also exports, with its own dma-buf ops.
Importing it on this device yields the same object, which stays a gma500 object (BO
ioctls refuse its handle; KMS takes it as a legacy framebuffer). wlroots' dumb allocator
depends on this: it exports each dumb buffer from its own DRM file and imports it into
its KMS backend's.

Limits:

- Its rows start at multiples of 64 bytes, and its size with them must fit 32 bits; a larger request
  is refused with `-EINVAL`, on i686 as on x86_64.
- Its pages exist only while pinned, so every device attach is refused (`-EOPNOTSUPP`)
  and it has no kernel `vmap`.
- Both its dumb map offset and its dma-buf map go through gma500's own GEM `mmap`, which
  takes only a shared map from the object's first page. A dma-buf map works at page offset 0
  only, with or without a `MAP_DUMB` call before it. A copy-on-write map or a dma-buf map at
  another offset is refused with `-EINVAL` (counted).
- A client may unmap or reprotect a part of its map: each address keeps its page, because the
  fault counts pages from the object's fake offset. The export makes that offset, so it never
  changes under a dma-buf map.
- A stolen-backed gma500 object (the console's) refuses export before any dma-buf or fd
  exists. The display's master can still map the console through its handle (`GETFB`, then
  `MAP_DUMB`).

The dma-buf holds a GEM reference, a device reference and a module reference until its
release; display pins and HOLD stay with the object. Existing Linux VMAs are not revoked
by HOLD.

## Reading GPU memory on Atom

**What.** `CPU_WC` BOs are write-combined: the X front and the scanout images, the window back
buffers Mesa places there, imports of such BOs, textures that the CPU has finished with
([which](../mesa/resources.md#write-combined-texture-memory)), native depth planes, Mesa's engine
streams, video surfaces, the VA bitstream ring and the Xv overlay ring. The CPU writes them freely:
writes combine into bus bursts, and the `wmb()` before the write that wakes the microkernel
(`mk_ring_kick_locked`) empties the CPU's combining buffers, so a job reads what was stored before
its submit. It avoids reading them:

- the 2D core copies the box into write-back memory first, and the CPU reads that: Mesa's
  [staged reads](../mesa/index.md#staged-reads-of-write-combined-images) and the DDX's
  [staged `GetImage`](../xorg.md#cpu-access-and-readback), both from 4,096 pixels;
- Mesa builds the index lists it rewrites after conversion in cached memory and copies each into
  the stream once ([GPU draws](../mesa/frames.md#what-the-writer-builds));
- the VA MPEG-4 backend scans a VOP for video packets in the client's slice data buffer, of which
  the bitstream ring holds a copy;
- the reads that remain are listed under "Known WC reads left" below.

**Why.** The CPU reads WC memory uncached: every load is its own bus read of about 110 to 220 ns,
whatever its width. Copy speed therefore follows the width of the loads the copy issues, not the
routine's name (rates below):

- On the Atom Z5xx (GMA 500) wider loads are faster, and the `rep movs` forms are the slowest. On
  the Z670 (GMA 600) the `rep movs` forms run at the 16-byte rate.
- Prefetch does nothing on WC memory, and no board has SSE4.1's streaming load (`MOVNTDQA`).
- libc's `memcpy` differs by distribution: glibc (Debian 12, Void) uses 16-byte loads and reads WC
  at 71 to 95 MB/s; musl (Alpine) copies with `rep movsl` on i386, 23 to 35 MB/s on the Atom Z5xx.
  There a `memcpy` out of a WC mapping is therefore about three times slower on Alpine; on the Z670
  both run at about the same rate.
- Compilers may expand a copy into `rep movs` on their own. Every product build calls libc's
  `memcpy` for variable-size copies (the CPU flags in
  [`build_targets.py`](../../../tools/build_targets.py)); the `rep movs` left in the DDX and VA
  libraries copy fixed structures of at most 236 bytes, and Mesa's libraries have none
  ([profile](../../development/building.md#the-profile)).

    In the kernel module every variable-size `memcpy` and `memcpy_fromio` is `rep movsl`. Programs
    built elsewhere may inline `rep movsb` (fortified builds, some distributions' GStreamer): 6 to
    9 MB/s from WC.

- 32-bit glibc serves every allocation above 512 KiB with its own `mmap`, so a buffer allocated and
  freed per frame costs an `mmap`, a `munmap` and a page fault per page each time. Mesa keeps a
  texture map's linear copy for the next map
  ([transfers](../mesa/resources.md#private-mip-chains-and-storage-bounds)).

**How we know.** A probe copied a 720p NV12 frame (rows of 1,280 bytes, stride 2,048) out of a WC
and a write-back BO on each board (Debian 12, 7 runs, median):

| Read from WC, MB/s | Atom Z5xx (Poulsbo) | Atom Z670 (Oak Trail) |
| --- | --- | --- |
| 4-byte loads | 23–36 | 37 |
| 8-byte loads (MMX) | 45–67 | 66 |
| 16-byte loads (SSE2) | 73–99 | 97 |
| `rep movsl` | 23–35 | 94 |
| `rep movsb` | 6–9 | 94 |
| glibc 2.36 `memcpy` (Debian 12) | 71–95 | 91 |

Exact per-board medians
(`video.wc-read.*`) live in each device's **Video** section under
[Devices](../../devices/index.md).

The same copies from a write-back BO run at 460 to 615 MB/s. On the LOOX, Void's glibc 2.41
`memcpy` read WC at 95 MB/s. musl 1.2.6's i386 `memcpy` is `rep movsl` (the `rep movsl` rate
above); the same probe built with Alpine's fortify headers had GCC inline its copy as `rep movsb`
and read 8.7 MB/s.

**Known WC reads left.** These still read WC memory on the CPU; each is rare, or priced where it
is chosen:

- fb's Render composites onto the X front or a promoted root buffer read every destination pixel
  they blend (about 100 to 120 ns per pixel against 13 on write-back memory). The
  [route table](../mesa/index.md#cpu-routes) prices that read when it puts a job on fb.
- A VC-1 skipped picture copies the forward surface and its colocated parameters with `memcpy`, WC
  to WC: about 47 ms for a 1080p surface with glibc and 145 ms with musl on the VAIO P.
- Mesa image reads the 2D core does not stage read the WC pages: boxes under 4,096 pixels, maps for
  both reading and writing, and stages the 2D core refuses.
- A laid-out texture that moved to write-combined memory is read once, by the copy that brings it
  back ([when](../mesa/resources.md#write-combined-texture-memory)): up to 6 MiB for a read, 1 MiB
  for a write, unless that replaces every texel. Without memory for that copy, or while a frame of
  another context draws into it, the CPU reads it where it is.
- A sampled texture of up to 128 KiB is read once when it moves from write-combined storage of its
  own into a [shared BO](../mesa/resources.md#write-combined-texture-memory), at most 256 KiB a
  picture, and once when it leaves that BO because a job is about to write it.
- A `GetImage` under 4,096 pixels reads the WC pixmap through fb's `memcpy`: the glibc rate, or on
  the Atom Z5xx a third of it with musl.
- glReadPixels of depth or stencil reads the WC depth plane per pixel and is never staged; the
  first CPU map of a tiled depth plane detiles the whole plane. On the SGX545 it reads a cached copy
  of its box, which the map converts from the WC planes per pixel.
- The kernel copies a cursor image (16 KiB) out of its WC BO with `rep movsl` on each cursor
  change, mode set and ACTIVE 1, about 0.5 to 0.7 ms on the Z5xx ([display](display.md)).
- 180-degree rotation through the shadow front (Poulsbo, or pipe B) where the 2D core does not turn
  it (an older module, a refused job), the Xv read-back after a paused overlay moves, fb's drawing
  of a refused 2D job, the scanout debugfs dumps and `/dev/fb0` (mapped uncached by gma500) read
  with 4-byte loads or `rep movsl`.

Large buffers still allocated per operation: VA copies each client buffer, slice data included,
into its own allocation; Mesa's CPU copies into unreachable levels, staged copies into twiddled
levels, DXT decodes and depth detiles allocate per call.

fbcon reads nothing back: the kernel configuration leaves `FRAMEBUFFER_CONSOLE_LEGACY_ACCELERATION`
off, so the console redraws text when it scrolls.

## Physical source transaction boundary

### The source epoch

The [source epoch](../../reference/glossary.md#source-epoch)
(`kernel/source/poulsback_source_epoch.c`) binds the SGX at probe.
`poulsback_epoch_external_begin` and `_end` serialize foreign transactions by task and
device; they do not by themselves reject a loss at finalization.

Each display GTT store group checks the source binding and loss under the source lock:

- A typed window also requires its exact epoch.
- Legacy pin and unpin omit the epoch-value comparison. Legacy unpin can proceed after a
  drained REMOVE alone.
- Other loss refuses its stores: a legacy pin after any source loss (fault, sleep, reset
  or removal) is refused and holds its object.

So after a failed system sleep the display goes on only with framebuffers already pinned
or in stolen memory. [Display lifetime](display.md#typed-display-lifetime-foundation).

A foreign transaction has no generic finalization check. Client BO mappings use the
per-file VM above.

### Engine claim admission

| Event | Effect on a later engine claim |
| --- | --- |
| A failed system sleep (its HOLD) or removal | Closes the bound source, refusing a later engine claim |
| A reset or fault | Advances the epoch but alone does not refuse the claim |
| A pre-bind loss | Ignored, because nothing is published yet; the probe's start-up reset precedes the bind |

The engine's claim lasts until successful teardown at unload releases it; system sleep
or a refused unload keeps it. This admission rule does not by itself pin module text or
make unload safe; see the [execution lifecycle boundary](engine.md#p3-engine).
