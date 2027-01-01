# Publication

Poulsback studies how the SGX535 graphics engine and the MSVDX video decoder behave. Public
chipset documentation and open drivers describe parts of these systems. The public sources we
cite cover only parts of SGX535 submission, its microkernel interface and the MSVDX firmware
interface. To implement those interfaces, we needed evidence from the devices and the drivers
that used them.

We observed PCI and MMIO activity on our machines, examined register changes and measured the
results of graphics and video operations. We also studied vendor drivers to understand what the
hardware accepted.

Most of Poulsback was written by its [project author](../../AUTHORS.md#project-contributors),
who also studied the hardware and other drivers and works with AI coding assistants. Other parts were
written by or together with contributors. The project does not claim a clean room in the sense of two separated teams. As a
rule it works in two steps instead:

1. **Contract.** We record the observable behaviour, its scope and the evidence behind it, under a
   claim ID in the [register](register.md) or on its owner page.
   Where an explanation is still a hypothesis, its owner describes what would test it.
2. **Implementation.** The driver is written to those contracts, in the project's own
   structure and code. The source refers to the contracts by topic or claim ID. Our
   resident graphics microkernel and our video firmware are built from sources in this
   repository.

The order was not always strict: some facts were settled while the code was being written and
recorded afterwards.

Our publication rules exclude vendor code, vendor instruction listings and memory dumps
(unit tests hold some short observed command and PDS words as expected values) and private vendor
implementation layouts. Names of registers, fields and instructions are labels for hardware
facts. Many of ours are those of open kernel headers: `psb_regs.h` and `msvdx.h` of
Intel's EMGD, `psb_reg.h` of the PSB driver, the hardware headers of psb_video and the SGX headers
of Intel's GPL driver for Cedar Trail. Where a name was
already in use elsewhere, we often keep it.

Review compares the documentation with its evidence. Text checks look for known prohibited forms.
When a question about the origin of a particular form comes up, we resolve it, or we do not present
the form as independently established.

[Source provenance](sources.md#provenance-and-scope),
[resident microkernel](../hardware/microkernel.md) and
[video firmware](../hardware/video-firmware.md).
