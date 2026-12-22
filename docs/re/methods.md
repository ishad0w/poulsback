# Methods

The reverse engineering (RE) and provenance pages show how the hardware knowledge was obtained and
where each claim comes from.

A hardware claim identifies the chip, the operation and what the evidence
establishes. A register value helps explain a frame only when it belongs to
the program, object and device that produced it. This guide explains how to
follow those connections and use the [hardware register](./register.md).

## Evidence classes

| Class | What it records | Example | Claim |
| --- | --- | --- | --- |
| T | A device trace we collected or an experiment we ran, scoped to its hardware, software and workload. | The [LOOX](../devices/umpc/fujitsu-loox-u-c50n.md#graphics) LINEAR comparisons bound the observed error by sampled size and coordinate path. | [HW-TEX-007](./register.md#hw-tex-007--linear-sub-texel-step) |
| S | A public specification, open source or a host fixture checking our open implementation. | The task encoder checks bank-relative address, alignment and code extent. | [HW-LINK-003](./register.md#hw-link-003--task-entries) |
| B | A behavior observed in a matched vendor driver, its firmware or captured bus activity. | A matched Windows producer changes coupled raster settings by target class. | [HW-RASTER-002](./register.md#hw-raster-002--vendor-target-state) |
| H | An unresolved mechanism with an observation that can distinguish it from an alternative. | Timestamps of the programmed timer, its broadcast and the CPU wake could distinguish a missed HPET broadcast from a delayed device interrupt. | [HW-IRQ-H001](./register.md#hw-irq-h001) |

Inspection of the public PSB source is S. Matched closed PSB components and
captured legacy PSB behavior are B.

Keep the observation and the explanation separate. If two models give
the same result for every literal you can supply, choose a different
observable. [Interpolation and packing](findings/interpolation-pack-contract.md)
works through this case: exact nearest-even and nearest-up ties agree
over the same binary32 literal domain but can disagree on interpolated
inputs.

## Checking a hardware claim

Identify the producer, the units and representation it writes, and the consumer. Record what the
chosen source or observation covers, including any unresolved consumer. Check artifact and device
identity before joining records from different layers.

Static analysis can establish what the selected producer constructs. Arithmetic precision and device
completion require observables at their own boundaries. Scope source and trace claims by profile,
using [source families](sources.md).

The hardware register assigns stable [claim IDs](./register.md). Inspecting
another driver explains its selected path. Qualifying Poulsback requires evidence
from the corresponding Poulsback path. Raw capture and analysis records have a
separate identity from these explanations. The
[licensing notices](../../NOTICES.md#vendor-material) state that vendor
material is not distributed.

## Address domains

An address needs the component, its version and size, its address domain
and the mapping that connects it to bytes. Identify the selected range and the
known coverage. A short validated window establishes only those bytes. Label
inferred function names and unknown mappings as such.

| Domain | Mapping and bounds |
| --- | --- |
| File offset | Byte position in the named file. Identify whether the file is a carrier or an extracted child. |
| ELF virtual address | Use the matching load segment and the full file-backed range. For a relocatable object, use the section and its relocations. |
| PE relative virtual address | Use the matching section and raw-data range. Add the image base only when an address is expressed as a static VA. |
| Analysis address | Use the import's retained mapping, including any analysis-only rebase. |
| Runtime address | Bind the process or module load mapping to the capture and matching component. |

For an ELF load segment, the file offset is `p_offset + (elf_va - p_vaddr)`. Require the full range
to fit in the segment's `p_filesz`. The rest of its `p_memsz` can be zero-initialized memory.

For a PE section, the file offset is `PointerToRawData + (rva - VirtualAddress)` within the raw-data
extent. Section alignment padding and virtual-only tails do not provide executable file bytes.
Special sections and headers have their own mappings.

Hardware locators also bind the requester and representation. A byte address in
SGX's address space, a physical page, a display GTT offset, an MMIO byte offset,
a PDS command field and a ring cursor have separate translations or units.

[Memory and address spaces](../hardware/memory.md#address-spaces) and
[program addresses](../hardware/shaders.md#program-addresses-and-data) explain them.

## Firmware identity

A decompressed firmware module or extracted child has a range within a carrier and its own hash.
Keep the extraction method and parent and child identities. Check the complete child extent
independently of a decompressor's reported length.

A 16:16 option-ROM address needs the analysis segment mapping. A firmware program can use a
different instruction set from the host file that carries it.

The selected [Linux EMGD initializer](sources.md#linux-emgd-18) illustrates why
this matters (B). Its unpatched SGX child and the upload after runtime patching
have distinct identities. Cold start and runtime wake also have distinct
requirements for memory translation, code banks and scheduling state. Confirm
which bytes are uploaded, then verify the selected entry and device execution.

The project [SGX microkernel](../hardware/microkernel.md) and
[MSVDX firmware](../hardware/video-firmware.md) describe the built-in programs.

In the selected Windows retail bootstrap, code-bank programming, mapped owner
and instruction fetch also need their own observations (B). An optional query
can fail before an outer initialization call returns success. Identify the bank
the consumer actually selected and the allocation the bank covers. The selected
reset address interpretation remains unresolved.

[HW-BOOT-003](./register.md#hw-boot-003--source-specific-reset-addresses) and
[HW-LINK-001](./register.md#hw-link-001--code-bank-units).

## Source anchors

The [PSB 4.41 profile](sources.md#psb-source-and-runtime-profiles) identifies the open
sources used to follow normal-success resource lifetime (S). Start with
`psb_buffer.c` (`psb_fence_types`) and `psb_schedule.c` (`psb_dispatch_raster`,
`psb_raster_done`). Follow `drm_bo_cleanup_refs` and `drm_destroy_ttm` for BO
references and backing release, `psb_mmu_remove_pages` and `psb_mmu_flush` for
translation, and `drm_regs_alloc` and `psb_use_reg_set` for bank replacement.

Keep the source of the running build distinct from a nearby source release.
Report the loaded component and trace identity for a runtime observation.

## Observing resource retirement

In the selected PSB 4.41 normal-success source, a submission associates use with a resource
generation. An ordinary BO needs the software submission, TA and raster events. A proven whole-owner
TA-only allocation can omit raster. A scene allocation also waits for scene completion.

In the selected scheduler, PB_END can mark raster while deallocation is still active. Scene
completion joins both conditions. The DPM table and geometry share that scene lifetime.

Following successful completion through resource management reaches PTE
withdrawal, cache publication, the selected translation transition and page
freeing. Compatible USE-bank leases can share a base and data master. An
incompatible replacement waits for the prior resource fence and records the new
generation.

The normal-success consumer has no separate global idle step (S).
Error, timeout and failed invalidation need separate proof. A fence error path
can set all signaled types while preserving an error.

[Current buffer lifetime](../internals/kernel/memory.md#memory-locking-and-lifetime)
owns Poulsback's retirement rules.

### Windows cleanup acknowledgement

A host acknowledgement has a narrower meaning. A selected Windows retail 8.14.10.2030 analysis
identifies host recognition of an acknowledgement (B). The task terminator, a page release and a
job-completion event have different scopes. A host queue counter can advance before the engine runs.

Match the generation, every user of the backing and any fixed-function writes through the last-use
observation. The selected analysis leaves that join unresolved.

[Retail source identity](sources.md#windows-retail-2030),
[HW-RET-002](./register.md#hw-ret-002--windows-cleanup-acknowledgement) and
[completion and release](../internals/kernel/execution.md#observing-completion-and-release).

## Publication

Write the result so the hardware contract can stand without private
research files. Identify its source class and bound the claim to the
observation. Keep procedure-level evidence in its topic chapter. Follow
the [publication rules](publication.md) and the
[attribution and implementation rules](sources.md#attribution-and-implementation-boundaries).
