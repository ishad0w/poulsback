# Security policy

Thank you for helping keep Poulsback and its users safe.

Send suspected vulnerabilities privately to **Alex** at
[alex@kmn.io](mailto:alex@kmn.io), with a subject such as
`[poulsback security] brief description`.

Please give us an opportunity to review the finding and coordinate disclosure
before posting details publicly.

If you are unsure whether a finding is security-sensitive, email is a good place
to start.

## Scope and maintenance

Reports about Poulsback's kernel module, UAPI, GPU memory isolation, Mesa
driver, Xorg DDX, libraries and repository build tools are welcome.

Examples include unauthorized memory access, information disclosure, privilege
escalation and failures that untrusted input can use to disrupt other clients or
the system.

Poulsback is experimental.

Fixes are developed against current code; there is no maintained stable-branch
or long-term security-backport programme.

Please report findings in older public snapshots too, naming the exact revision.

You do not need to reproduce a suspected vulnerability on newer code or physical
hardware before reporting a source finding.

The [supported configurations](docs/using/limits.md) describe implementation and
qualification limits.

Three known limits need no report, and a fourth only in part
([isolation between clients](docs/using/limits.md#isolation-between-clients)):

- Any local user who can open the render node can make the driver reset the GPU core, for
  example with a job that runs past the job timeout or a stray GPU access in its own address
  space. Every client with a job on the GPU at that moment, a display server's 2D blit
  included, then loses its GPU access until it opens the device again; a client with a job
  waiting in the engine loses its GL context (an X server's 2D turns off until X restarts, a
  GL compositor's session has to restart);
  and the memory the jobs on the GPU could reach stays held until reboot. Doing that more than
  five times within 60 s, or past 16 held address spaces in a boot, stops 3D and 2D
  acceleration for every client until reboot
  ([recovery](docs/architecture/lifetime.md#sgx-recovery)); the display goes on without
  acceleration.
- A crafted 3D job can read pages of the shared parameter buffer that another client's scene
  wrote, that client's transformed geometry.
- On SGX545 a crafted 3D job that leaves state out draws with what another client's scene left
  ([limits](docs/using/limits.md#a-3d-job-on-sgx545-can-take-over-another-clients-state)).
- The kernel checks a client's shader code before the GPU can run it, but not its PDS programs
  or the code bank they select. The missing check itself needs no report. Whether it lets a local
  user who can open the render node run code on the GPU outside their own work is not measured:
  please report a finding that shows it.

An effect beyond these, such as writing another client's memory, reading other data or crashing
the kernel, is in scope.

Findings in external Linux, Mesa or vendor components may need coordination with
their maintainers; include the dependency identity so we can determine scope.

**Kernel.** The kernel packages are Poulsback's own Linux 6.1.y build, with
`poulsback.ko` in place of `gma500_gfx`. Fixes for upstream Linux vulnerabilities reach
users only through new Poulsback kernel packages; a report that one is missing from the
current packages is welcome. Upstream maintains Linux 6.1 until December 2027.

## What to include

- A description of the issue, affected component and suspected security impact.
- The release or commit, local changes and relevant build or runtime versions.
- Required privileges and access: for example, root, a DRM device node, a local
  graphics client or an input file.
- Reproduction steps, a small test case, or a source-level explanation. Include
  machine model and PCI ID/revision when the finding depends on hardware.
- Relevant logs or traces, and whether the behavior was observed or inferred.
- Your preferred contact and whether you want public credit, and under what name.

An initial explanation is enough to start a report.

Arrange transfer of large or sensitive attachments by email.

Remove unrelated personal information, credentials and other people's data.

Test only on systems you control or are authorized to test; reproducing damage
is not required to establish a useful report.

## Handling reports

The maintainer works with the reporter to understand the finding and coordinate
a fix and disclosure with affected upstream projects.

Response and fix timing depend on the finding and available maintenance
capacity.

We will agree with you how you would like to be credited before publishing
reporter credit.

For ordinary bug reports and questions, use [Support](SUPPORT.md).

A crash or hang can be security-relevant when untrusted input crosses a
protection boundary; report it privately when that is suspected.
