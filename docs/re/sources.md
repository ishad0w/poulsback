# Evidence sources

This reference identifies the legacy implementations used to derive selected Poulsbo contracts. A
filename, API name or common library version does not identify bytes. Match the component hash,
source family and address domain before using an offset or combining two findings.

The content hashes of closed vendor components are kept with the separately held evidence, not in
this public reference; package names, versions and byte sizes identify them here.

These identities describe source inputs. They do not imply that every function
ran, that a captured vendor result qualifies poulsback, or that a carrier hash
identifies relocated or patched device memory. The [address guide](methods.md#address-domains)
explains how to resolve the locations quoted in the chapters.

## Choosing an applicable source

Choose the profile that covers the producer, consumer and device ID
in question.

- **Poulsbo:** the Linux EMGD profile identifies the captured stack. The Windows retail and
  embedded profiles supply separate static comparisons.
- **Oak Trail:** the findings (`8086:4102` on the
  [Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#identity)) combine the matched
  display and power sources with the observations in the affected board configuration.

    The vendor comparison is Intel's Lincroft graphics driver for Android, taken from the system
    images of two tablets, one of them the Cisco Cius
    ([other vendor material](#other-vendor-material)).

    EMGD's Poulsbo behavior can help interpret a difference. It supplies no Oak Trail qualification.

[Platform identity](../hardware/platforms.md#graphics-identity)

### Open reference sources

The [Linux gma500 driver](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/drivers/gpu/drm/gma500?h=linux-6.1.y) of the 6.1 stable series
supplies independently inspectable platform, display, GTT and
interrupt code. It describes that kernel tree's supported paths.
The pinned Mesa sources in [Building](../development/building.md) describe
Gallium state and state-tracker transforms. The
[OpenGL registry](https://registry.khronos.org/OpenGL/) defines API
requirements. Public source assigns field semantics and expected
behavior within its own profile. Published datasheets, standards and
manuals are listed in [public documents](../reference/public-documents.md).

The open [AOSP psb_video source](https://android.googlesource.com/platform/hardware/intel/img/psb_video/)
supplies MSVDX command fields, register packing and command order
for later Intel platforms; the VA-API codecs follow it. The video
chapter distinguishes what it says from project validation and
matching Poulsbo captures.

| Source | Licence | Use |
| --- | --- | --- |
| Linux gma500 (the pinned kernel release) | GPL-2.0-only; some files MIT-style | Platform, display, GTT and interrupt code; the base of `kernel/gma500/`; `poulsback_hdmi.c` follows parts of `oaktrail_hdmi.c`, `poulsback_sgx.c` follows `psb_drv.c` and `psb_irq.c`, `poulsback_display_gate.c` and `poulsback_sleep.c` follow `power.c`, `poulsback_atomic.c` follows `psb_intel_display.c` and `gma_display.c`, `poulsback_lvds.c` follows `psb_intel_lvds.c`, `poulsback_acpi_backlight.c` follows `backlight.c`, `poulsback_lid.c` follows `psb_lid.c`, `poulsback_connector.c` follows `gma_display.c`, `poulsback_irq.c` follows `psb_irq.c`, `poulsback_gem_object.c` follows `gem.c`, `poulsback_engine_power.c` follows `psb_drv.c`, `poulsback_chip_power.c` follows `oaktrail_device.c` and `poulsback_tunnel_creek.c` follows `oaktrail_crtc.c`, `oaktrail_device.c` and `gtt.c` ([notices](../../NOTICES.md#source-and-build-boundaries)) |
| Mesa (the pinned release) | MIT, with per-file notices | Gallium state and state-tracker transforms; the host tree of the driver overlay |
| X.Org server and xf86-video-modesetting, XLibre, Xwayland | MIT and X11-style | DDX interfaces, DRI3 and Present behaviour; `poulsback_display.c` follows parts of `drmmode_display.c` ([notices](../../NOTICES.md#source-and-build-boundaries)) |
| libva and GStreamer's VA-API elements | MIT (libva); LGPL-2.1-or-later (GStreamer) | The VA-API interface and how applications call it |
| AOSP `psb_video` | MIT | MSVDX command fields for later Intel platforms; `src/va/codec_*.c` follow its register packing and command order and `src/video/msvdx_cmd.c` its DMA profile table ([notices](../../NOTICES.md#source-and-build-boundaries)); Oak Trail's overlay scaling and filter rules |
| PSB 4.41 kernel source | GPL-2.0-only, with MIT-style DRM headers | Normal-success resource lifetime ([PSB profiles](#psb-source-and-runtime-profiles)) |
| Intel's Linux kernel drivers for Moorestown, Oak Trail and Medfield, as released in MeeGo, Tizen and Yocto kernels | GPL-2.0-only, some files MIT | Oak Trail power-island order and the MSVDX reset and fault sequences of later platforms, kept as hints until checked on our devices |
| Intel's Linux kernel driver for Cedar Trail, as patched into Ubuntu's [cedarview-drm-drivers](http://old-releases.ubuntu.com/ubuntu/pool/multiverse/c/cedarview-drm-drivers/) 20120717 | GPL-2.0-only, some files MIT | SGX545 register names, core features and errata, address-space layout and reset order; Cedar Trail's display, power and MSVDX sequences, all by source reading; [the core profile](../architecture/gpu-cores.md#the-core-profile) and [Cedarview](../internals/kernel/display.md#cedarview) say what a board has confirmed |
| GNU binutils `metag` target | GPL-3.0-or-later | Cross-check of the 32-bit META core encodings; nothing of it is built in |

[MSVDX command-register evidence](findings/msvdx-command-registers.md)

### Artifact and runtime identity

A package version identifies a release. Its component hash identifies
bytes. A raw range, the loaded image and runtime-patched GPU or
MTX memory may differ. A matching package name or relocation address
cannot substitute for the relevant hash and observed execution.
Normal builds and CPU checks use declared project inputs independently
of these comparison artifacts. See [address domains](methods.md#address-domains)
and [notices](../../NOTICES.md).

## EMGD versions and their use

Intel's Embedded Media and Graphics Driver (EMGD) is the vendor driver family this project studied
most.

Versions this reference cites, their form and how they were used:

| Version | Form and licence | Use |
| --- | --- | --- |
| [Linux EMGD 1.8](#linux-emgd-18) Build 2032 | Ubuntu 11.04 packages: the `emgd-dkms` kernel source (MIT, some files dual MIT/GPL) and the `xorg-emgd` userspace binaries (proprietary, Intel licence) | Source reading of the kernel module; reverse engineering of the userspace binaries; runtime traces of the installed stack on the project's Poulsbo boards (the captured observations the findings cite) |
| EMGD 1.13 (build 3320) | Kernel DRM source tree, MIT | Source reading: the overlay's register words for Poulsbo and Tunnel Creek ([HW-OVL-002](register.md#hw-ovl-002), [HW-OVL-003](register.md#hw-ovl-003)) and the display FIFO split and arbitration settings |
| EMGD 1.18 (3398) | Kernel source and headers, as preserved from Intel's release (MIT, some files dual MIT/GPL) | Source reading: MSVDX command registers ([findings](findings/msvdx-command-registers.md)), device-memory mapping and Tunnel Creek's chip setup ([HW-TNC-001](register.md#hw-tnc-001) to [HW-TNC-009](register.md#hw-tnc-009)), its decoder ([HW-TNC-011](register.md#hw-tnc-011)) and its overlay ([HW-TNC-016](register.md#hw-tnc-016)) |
| [Windows EMGD 3398](#windows-emgd-3398), `8.14.1100.2208` and XP `1.14.0.2443` | Closed driver packages (proprietary, Intel licence) | Static analysis and comparison; we did not run the drivers. The MSVDX firmware embedded in the 3398 and 2208 kernel components was analysed and ran under Poulsback for comparison ([vendor MSVDX firmware](#vendor-msvdx-firmware)) |

Facts from every version are expressed in the project's own code and text and attributed; to our
knowledge no EMGD code is copied ([boundaries](#attribution-and-implementation-boundaries)).

## Linux EMGD 1.8

The primary runtime-matched reference is EMGD 1.8 Build 2032 on Ubuntu 11.04
i386 with kernel `2.6.38-16-generic`.
The observed device is [Dell Inspiron 1210](../devices/netbooks/dell-inspiron-1210.md#identity), PCI
`8086:8108`, subsystem `1028:02b1`. These libraries and the module were identified in retained
runtime captures. That observation selects the stack, not all of its code paths.

The OGL, Services UM and initializer members match
`xorg-emgd_1.8.0-2032-0ubuntu1~ppa1_i386.deb`. The matching source package is
`emgd-dkms_1.8.0.2032-0ubuntu1~ppa9_all.deb`.
Package, component, kernel and runtime version strings are separate domains.

| Component | Bytes | Role |
| --- | ---: | --- |
| `libEMGDOGL.so` | 2791512 | OpenGL state, geometry/state serialization and submission producer |
| `libemgdsrv_um.so` | 136548 | Services userspace component |
| `libemgdsrv_init.so` | 120740 | Initialization scripts, service-offset producer and embedded program carrier |
| `emgd.ko` | 548032 | Matching Services kernel, MMU, scheduler and resource callbacks |
| `emgd_drv.so` | 210520 | Xorg boundary; presence does not identify the engine used by each operation |

The matched stack supplies separate [render-state/clock/presentation](findings/runtime-render-state.md),
[vertex](findings/vertex-fetch-and-output.md), [X11 routing](../hardware/2d.md#captured-x11-routing)
and [fragment/texture/FBO](findings/fragment-state-and-textures.md) contracts. Captured
layouts do not automatically recover a compiler producer or its numerical model.

ELF segments determine file offsets in the shared objects. The kernel module
is ET_REL. Its section offsets, file offsets and runtime binding are separate. See
[address domains](methods.md#address-domains).

### Linux comparison variants

The following payloads retain similar library names but differ from the
runtime-matched 1.8 stack and from each other (their content hashes differ).
No corresponding Dell run is selected here. Check chipset dispatch, firmware
patches and errata options before reusing a field or address.

| Package variant | OGL bytes | Initializer bytes |
| --- | --- | --- |
| F14 `3398-1.18` | 2794172 | 119108 |
| MeeGo 1.2 `3398-1.18` | 2794172 | 119108 |
| MeeGo Wayland `3398-1.18` | 2794188 | 119124 |
| Tizen `3398-1.16` | 2794188 | 119124 |

Tizen's original 1.16 label is intentional. OEM repackaging or another build of
the same vendor build does not provide an independent observation of the silicon.

## Windows EMGD 3398

The selected Windows 7 kit is `win7_video_IEMGD_130630.zip`, 11,211,960 bytes.
Its display version is `8.14.1180.3398`; the INF selects `8086:8108` and
`8086:4108`. The installation declares `igdogl32.dll` as its OpenGL driver.

| Component | Bytes | Established role |
| --- | ---: | --- |
| `igdogl32.dll` | 2,040,320 | OpenGL ICD; selected context, viewport and clipping paths. |
| `igdsgl32.dll` | 699,904 | State publication component. |
| `igdkmd32.sys` | 1,745,152 | Kernel component. |
| `LPCO/igdlh32.inf` | 33,040 | Display version, device selection and OpenGL ICD registration. |
| `igdumd32.dll` | 1,719,808 | Retained user-mode D3D component. Its complete draw and DXVA paths are outside these recovered chains. |

The binary components are PE32/i386 with preferred image base `0x10000000`.
The same static VA can identify different code in each file. These
profiles describe static Windows artifacts (B).

Windows 7 EMGD `8.14.1100.2208` and XP EMGD `1.14.0.2443` are separate inputs.
The retained 2208 carrier is `win7_video_IEMGD_120203.zip`, 11,547,286 bytes.

The [configuration controls chapter](../hardware/display.md#display-control-and-observation) covers
the limits of conclusions drawn from software requests.

## Windows retail 2030

The Intel `win7.zip` carrier is 30,857,148 bytes.
Its package label `5.0.0.2030` and paired driver version `8.14.10.2030` are
both retained; neither is Windows EMGD 3398.

| Component | Bytes |
| --- | ---: |
| `LPCO/igdkmd32.sys` | 648,832 |
| `LPCO/igdumd32.dll` | 1,418,752 |
| `LPCO/igdlh32.inf` | 32,402 |

The INF selects `8086:8108` and `8086:8109`. Intel and fit-PC copies of the
selected KMD/UMD are byte-identical, so those packages are one implementation
for this comparison. The selected INF has no `OpenGLDriverName` entry; this
bounded registration fact says nothing about other packages' OpenGL paths.

The [retail bootstrap notes](methods.md#firmware-identity) cover code banks, and the
[cleanup acknowledgement](methods.md#windows-cleanup-acknowledgement) covers completion-marker
limits. The separate
[Windows decoder contracts](../internals/video/va-driver.md#windows-decoder-contracts)
cover queue and callback boundaries.

A decoder callback or successful EndFrame does not
prove decoded output, retirement or throughput. The retained
vendor release notes describe failures as well as features; the kit is a source
of contracts rather than a universal correctness oracle.

## PSB source and runtime profiles

PSB supplies direct packet constructors and a normal-success resource-fence consumer. The selected
source is `psb-kernel-source-4.41`; the
[resource retirement observations](methods.md#observing-resource-retirement) describe generation,
completion and withdrawal.

The original `psb-kernel-source_4.41.orig.tar.gz` carrier has SHA-256
`f4ab6ba2d97a97edf6dbb5905796cdbcf36d5e6c9f8c7694e81aa143b41fcc0f`. The reference catalog identifies
its unpacked files as package `linux-psb-kernel-source_4.41.orig`. The
[source lookup](methods.md#source-anchors) describes how to bind a selected file to the source
profile.

Its source identity
is separate from the Ubuntu 10.04 runtime module below. That captured stack
uses kernel `2.6.32-74-generic`, PSB kernel package 4.42.0, DDX 0.36,
firmware package 0.30 and libva 0.31.
It is not a runtime qualification of the analyzed 4.41 source.
Exact deployed DRI/kernel pairing is not established
by a source-directory label or compatible API.

| Component | Bytes |
| --- | ---: |
| `psb_dri.so` | 2921100 |
| `Xpsb.so` | 58888 |
| `psb.ko` | 202832 |
| `psb_drv.so` | 136188 |

In `psb_dri.so`, ELF segments control file ranges. Source functions have
byte/line locators; they do not acquire invented runtime addresses. The normal-success source path
is useful independently of incomplete EMGD firmware cleanup attribution, but
its ACKs and object model cannot be spliced into EMGD Services or WDDM.

## Other vendor material

Beside EMGD, these vendor and device materials were studied. None of them is in this tree
or in a Poulsback package ([vendor material](../../NOTICES.md#vendor-material)).

| Material | Form and licence | Use |
| --- | --- | --- |
| Intel Windows 7 GMA 600 drivers `8.14.6.3067` (Fujitsu's package for the STYLISTIC Q550) and `8.14.6.3077` | Closed driver packages (proprietary, Intel licence) | Static analysis and comparison for Oak Trail; we did not run the drivers. Their kernel components carry the same MSVDX firmware as Windows EMGD |
| [Windows retail 2030](#windows-retail-2030) and other Intel Windows GMA 500 packages | Closed driver packages (proprietary, Intel licence) | Static analysis and comparison; we did not run them |
| The Ubuntu 10.04 PSB stack ([profiles](#psb-source-and-runtime-profiles)) | Kernel source GPL-2.0-only; userspace binaries and the `psb-firmware` package proprietary (Intel) | Source reading; runtime traces of the installed stack on our Poulsbo boards; its MSVDX firmware ran under Poulsback in early bring-up ([vendor MSVDX firmware](#vendor-msvdx-firmware)) |
| Android system images of the Cisco Cius and one other tablet | Closed vendor and OEM binaries (proprietary) | Static analysis of Intel's Lincroft graphics driver; the primary vendor comparison for Oak Trail; we did not run them |
| Intel's closed drivers for Cedar Trail: Windows 7 `8.14.8.1065` and `8.14.8.1096`, and the Linux user space `1.0.2` in Ubuntu 12.04's `cedarview-graphics-drivers` | Closed driver packages (proprietary, Intel licence) | Static analysis and comparison for the SGX545: its instructions, formats, register values and the order of its steps; we did not run the drivers |
| BIOS, VBIOS, ACPI and VBT images and register dumps, from our machines and contributed by users of other GMA 500 and GMA 600 machines | Vendor firmware (proprietary) and recorded device state | Panel, backlight, OpRegion and board configuration contracts; static inspection |

Other comparison material is held separately and is not part of this reference.

### Vendor MSVDX firmware

During development the kernel module had a developer option that loaded Intel's MSVDX firmware in
place of Poulsback's own, so that both could be compared on the same board, build and stream. The
image was version `0x0858`, 15,384 bytes of MTX code and data, embedded byte-identical in the kernel
component (`igdkmd32.sys`) of the Windows 7 EMGD `8.14.1180.3398` and `8.14.1100.2208` packages and
of the GMA 600 `8.14.6.3067` and `8.14.6.3077` packages. It was taken from those
packages for comparison on the project's machines.

Earlier, during the first MSVDX bring-up, the Ubuntu 10.04 `psb-firmware` 0.30 image
(`msvdx_fw.bin`, 15,564 bytes) was run the same way.

The `0x0858` image was also analysed statically, to learn the framing of MTX instructions, the
order of the hardware steps with their register values, and the replies the host expects. The
results are restated as behaviour on the [firmware page](../hardware/video-firmware.md).
Poulsback's firmware has its own structure, routines and data layout. No listing of the image is
published.

Results measured with the Intel image are marked as such where they are published
(for example the [memory bus](../hardware/memory-bus.md) comparison). Neither image was
ever part of this tree or of a Poulsback package, and the developer option has been
removed: the module loads only the [Poulsback MSVDX firmware](../hardware/video-firmware.md),
built from sources in this repository.

## Firmware, platform and observations

- [SGX carrier](methods.md#firmware-identity): the initializer, extracted child programs and
  runtime patches have separate identities and address units.
- [MTX firmware identities](../internals/video/protocol.md#firmware-and-ring-identities)
  explain the separate embedded EMGD image and PSB file container.
- [Dell BIOS, display and power](../hardware/display.md#panel-descriptions): update carriers,
  decompressed modules, option ROMs, VBT/EDID and ACPI have separate roles.
- [TA producer example](../hardware/3d.md#ta-publication) and
  [video output example](../internals/video/protocol.md#nv12-surface-bounds): selected retained
  observations explain particular fields and limits. Two captures do not share
  an object lifetime merely because a pointer or GPU VA is equal.

Chapters mark the basis of each conclusion: source text, static binary analysis, CPU checks or
retained hardware observation. Knowledge may be established within that profile, inferred,
unresolved or conflicting.

These labels are independent: a complete static record can still have unresolved indirect calls, and
a correct image can coexist with failed cleanup.

## Provenance and scope

This documentation contains project-authored explanations and selected
artifact/field identities. Vendor payloads, source collections and firmware/ROM
bytes are kept outside the tree and are not distributed
([vendor material](../../NOTICES.md#vendor-material)). The [evidence methods](methods.md#checking-a-hardware-claim)
explain how to match an artifact with its observation. Original device captures
and analysis databases are held separately.

Normal builds and public CPU checks
use the declared project inputs. Where the final consumer or matching reply is
unresolved, the chapter states that boundary.

A content hash identifies bytes; it is not a check of a publisher's signature
or proof that an extracted child was executed. Keep package authentication,
selected byte ranges and runtime correspondence as separate checks.

### Attribution and implementation boundaries

The project studies matched EMGD and PSB drivers and public driver sources to identify device
behavior, and expresses that behavior in its own code and structure. Values, layouts and sequences
that the hardware dictates are necessarily the same.

Some files follow parts of open MIT-licensed code and keep its notice:
`src/xorg/poulsback_display.c` (xf86-video-modesetting), `kernel/display/poulsback_hdmi.c`,
`kernel/display/poulsback_display_gate.c` and `kernel/integration/poulsback_sleep.c`
(Linux gma500), and the VA-API driver's `src/va/codec_*.c` and `src/video/msvdx_cmd.c`
(AOSP `psb_video`).

`kernel/engine/poulsback_sgx.c` (`psb_drv.c`, `psb_irq.c`),
`kernel/display/poulsback_atomic.c` (`psb_intel_display.c`, `gma_display.c`),
`kernel/display/poulsback_lvds.c` (`psb_intel_lvds.c`), `kernel/display/poulsback_acpi_backlight.c`
(`backlight.c`), `kernel/display/poulsback_lid.c` (`psb_lid.c`),
`kernel/display/poulsback_connector.c` (`gma_display.c`), `kernel/integration/poulsback_irq.c`
(`psb_irq.c`), `kernel/gem/poulsback_gem_object.c` (`gem.c`),
`kernel/integration/poulsback_engine_power.c` (`psb_drv.c`),
`kernel/integration/poulsback_chip_power.c` (`oaktrail_device.c`) and
`kernel/integration/poulsback_tunnel_creek.c` (`oaktrail_crtc.c`, `oaktrail_device.c`, `gtt.c`), each
with its header, follow the Linux gma500 files named beside them, keep their notices and stay GPL-2.0-only.

Source attribution and applicable notices remain with their materials. See
[licensing and source notices](../../NOTICES.md#authorship-and-redistribution).

Closed comparison material stays outside the build and the public tree. Vendor
drivers ran on their own operating systems, for the runtime traces named above;
vendor MSVDX firmware run under Poulsback for comparison is described in
[vendor MSVDX firmware](#vendor-msvdx-firmware).

The project may separately cite authorized captures of
an installed legacy stack. Source checks catch known forms. Review the origin of a claim
before publishing it. See the [publication rules](publication.md).
Implementation and test acceptance have their existing owners in
[component documentation](../../MAP.md) and the [test guide](../development/tests.md).
