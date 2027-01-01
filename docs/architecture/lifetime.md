# Job and resource lifetime

A buffer can outlive its client handle. A queued job holds the resources it needs for execution,
and a display plane can keep reading a buffer after its producer finishes. The driver releases
each owner's references when that owner's use is known to have ended.

## Mapping and publication

A handle identifies a buffer in a DRM file. For a graphics job, the kernel resolves the handles
and takes references to the buffers and their mappings before publishing the job.

A request rejected during preparation can unwind without publishing. An ambiguous return after
possible publication leaves the caller without that guarantee. For example, DRM can return
`EFAULT` while copying out ioctl arguments after the job was queued.

See [kernel memory](../internals/kernel/memory.md#memory-locking-and-lifetime) and [submission
results](../internals/kernel/execution.md#submission-results).

## Completion, loss and reuse

Successful completion lets the engine retire its job references. A job that was queued but
rejected before reaching hardware can release its job references normally. Any HOLD on an
address space that hardware could already reach still applies. A fence error wakes the waiter
while hardware ownership can persist.

```mermaid
flowchart TD
    A[Validate and take job references] --> B{Job queued}
    B -->|Refused before publication| C[Unwind unpublished job references]
    B -->|Accepted| D[Wait for the engine result]
    D -->|Successful completion| E[Retire job references]
    D -->|Rejected before hardware use| N[Release unstarted job references]
    D -->|Recoverable CMD_FAILED or MMU fault of the running job| F[Retain picture resources then fail fence]
    D -->|bit-26 timeout of an MPEG-2 or picture-start job, up to two resubmits; a VC-1 picture's decode error, one| R[Keep picture references, reset, feed it again]
    R --> D
    F -->|Successful admitted reset or suspend| I[Release retained picture resources]
    F -->|Recovery outcome unknown| J[Keep decoder owners until reboot]
    D -->|Unknown MSVDX outcome| K[Keep decoder owners then fail active fence]
    K --> J
    D -->|SGX job timeout, BIF fault, out of memory that cannot split or follows the TA's end, or scene without end| S[Hold the spaces of jobs that reached the GPU, fail every engine job, reset the SGX core]
    S -->|Reset and program succeed| T[Engine ready: clients idle at the loss go on, held spaces kept until reboot]
    S -->|Recovery fails or repeats too often| L
    D -->|Other unknown SGX outcome| L[Retain SGX jobs and reachable mappings then fail lost fences]
    L --> M[Keep SGX owners until reboot]
```

After a job timeout, a BIF fault, an out of memory the engine cannot split or that follows the end of a
split scene's TA, or a scene that never ends, the driver resets the SGX core
([SGX recovery](#sgx-recovery)). Any other unknown SGX outcome, and a recovery that fails, is a HOLD:
the driver freezes address spaces the engine could still reach before signalling lost fences.

Host job-programming writes and page-table stores are admitted under their corresponding loss
checks. A cache writeback can finish after the decision for a store made before it. The engine can
attempt one chain cancellation as it enters HOLD, and already-published hardware work may continue.
A held space keeps its directory, tables and mappings even when the client closes its file.

See [SGX loss](../internals/kernel/execution.md#the-loss) and [kernel memory
lifetime](../internals/kernel/memory.md#memory-locking-and-lifetime).

An MPEG-2 job, or a job of another codec that starts its picture, that ends with the bit-26 timeout
alone is fed again whole after a reset, at most twice. So is, once, a VC-1 picture that ends with a
[decode error of its own](../internals/video/va-driver.md#completion-recovery-and-hold). The fence
stays unsignalled until the last attempt ends.

After a recoverable MSVDX error, including an MMU fault of the running job on a page its directory
maps, the decoder takes custody of the picture's buffers, address space and codec-state page before
the kernel signals the fence error. A successful admitted reset or suspend can release those
resources once the writers are known to have stopped.

On an unknown outcome the decoder keeps its hardware, the active or already retained picture
resources, and the address spaces its current or previous directory may still name. Other address
spaces remain available unless separately held.

See [completion, recovery and HOLD](../internals/video/va-driver.md#completion-recovery-and-hold).

HOLD from an unknown hardware outcome bars retry, reset, unload or release of the retained
resources. The implicated owners remain held until reboot.

## SGX recovery

DRM drivers built on `drm_sched` usually recover from a hung job: they stop the scheduler, reset
the GPU core and then resubmit or fail the queued jobs.

A reset is safe only once every requester that can write memory through the GPU's MMU has stopped,
because recovery then frees or reuses pages those requesters could still reach. A write that lands
after the release could corrupt memory that another owner, or the kernel, now uses.

- **MSVDX** has such a sequence. An admitted reset pauses the decoder MMU, drains its outstanding
  reads and checks that the MTX and DMA writers stopped before the soft reset, the order of the
  open vendor drivers' decoder reset ([reset order](../hardware/video-firmware.md#failures-and-safety)).
  If the stop is not proved, the reset fails and the decoder's owners stay held.
- **SGX** resets its core after a job timeout (a microkernel abort included), a bus (BIF) fault,
  an out of memory the engine cannot split or that follows the end of a split scene's TA, or a scene
  that never ends, with the sequence of the vendor drivers for this core
  ([recovery](../internals/kernel/execution.md#recovery)):
    1. The BIF is paused and its fault cleared.
    2. Every unit is reset.
    3. Every requester is pointed at a directory with no valid entry, so that a request still in
       flight faults there and is drained through a dummy page.
    4. Then the core is programmed as after an idle power-down.

    The reset ends the requests, but nothing shows what a job on the GPU wrote before it stopped, so
    the address space of every job that may have reached the GPU stays held until reboot, as in a
    HOLD.

What it means for users:

- Any client that can open the render node can cause a recovery, by accident or on purpose
  ([limits](../using/limits.md#isolation-between-clients)).
- The client whose job was on the GPU loses its GPU access: its jobs fail with `-EIO`, its address
  space is held, and it must open the device again. So does any other client with a job on the
  GPU at that moment: 2D runs beside 3D, so a display server whose blit ran beside the hung frame
  loses its acceleration too.
- A client with a job waiting in the engine (submitted, not yet started) loses its GPU context
  too: that job fails with `-EIO`, and Mesa stops a context at its first failed job.
    - A robust context gets the reset notification (`GL_UNKNOWN_CONTEXT_RESET`); any other context
      fails its later calls until the application starts again.
    - The client's address space is not held, unless the waiting job was a frame with no geometry (a
      clear) queued behind the hung frame: then it is held as the guilty client's is.
    - A context the application creates after the loss reports no reset for it, so a robust client
      that recreates its context goes on.
    - One limit: a loss an older context of the same process first reads only later (a failed job it
      had not waited for, or a call on a device file the loss left unusable) counts for a context
      created meanwhile, which then reports one reset; each failed job counts once.
- Clients idle at the loss go on; their jobs that had not reached the engine wait for the reset
  and then run. On the desktop:
    - On stock XFCE only the X server's 2D (EXA) uses the GPU, since xfwm4 composites with XRender;
      an X server whose 2D work was on the GPU or waiting in the engine turns acceleration off until
      it restarts and goes on in software.
    - A GL compositor (Xorg with glamor, Weston and other Wayland compositors) with a frame in the
      engine loses its context, so its session has to restart, without a reboot.
- Acceleration typically returns within about 65 ms on the measured boards, and the kernel log
  says `GPU reset after a loss`. System sleep works after a recovery.
- The memory of the held address spaces stays allocated until reboot, and the module stays
  loaded until then (`rmmod` is refused); at most 16 such spaces per boot, then a loss is a HOLD.

A HOLD remains for:

- every other unknown outcome (a fatal event, a failed register readback, an inconsistent engine
  state);
- a recovery that fails (a drain that does not end, a fault during the reset, a failed program);
- the sixth loss within 60 s;
- a loss that would bring the address spaces held by the boot's recoveries past 16.

Then:

- 3D and 2D acceleration stay off for every client until reboot. The display stays usable without
  acceleration, because an engine wedge leaves the display's
  [source epoch](../reference/glossary.md#source-epoch) as it is; the kernel log says
  `acceleration off until reboot`.
- System sleep is refused until reboot (`held` or `engine`,
  [refusal reasons](../using/limits.md#when-suspend-is-refused)).

The `gpu_recovery` module parameter turns recovery off at load: every loss is then a HOLD
([configuration](../reference/configuration.md)).

## Display release

`BO_DISPLAY_WAIT` looks up a Poulsback buffer handle in the caller's DRM file and waits for the
display pin count to reach zero. The typed primary releases its pin after retirement following
replacement or a witnessed stop.

The overlay releases its pin once the replacement or disable load is acknowledged and the old
image is unmapped. An unknown last fetch keeps the owner and mapping. A timeout leaves the pin in
place.

See [typed primary lifetime](../internals/kernel/display.md#typed-display-lifetime-foundation),
[overlay lifetime](../internals/kernel/overlay.md#overlay-plane) and the [buffer
interface](../reference/uapi.md).
