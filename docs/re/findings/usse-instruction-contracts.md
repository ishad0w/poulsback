# USSE instruction contracts

This chapter separates selected instruction construction, compiler state models,
CPU decoding and device execution. It does not provide a complete SGX535 ISA or
qualify a general fragment backend. [Source profiles](../sources.md) identify the
matched Linux EMGD and PSB inputs; [address domains](../methods.md#address-domains) owns
VA conversions. PDS data and USE CODE are different instruction streams.

## Matched constant logical right shift

A matched Linux EMGD assembler construction selects a direct scalar
temporary-register logical right shift with an immediate count (B). USE
instructions occupy eight bytes (S). A validated instruction construction
still needs a device observation of the supplied operand and result.
[Source profile](../sources.md#linux-emgd-18) and
[HW-LINK-001](../register.md#hw-link-001--code-bank-units)

## Initial state is not a PDS allocation

A task's operand bases, increments and format controls affect the
interpretation of individual instructions. TEMP count, code bank and input
allocation are separate fields. The [open microkernel ISA
guide](../../hardware/microkernel-isa.md) describes explicit control
instructions in the project's assembler (S).

CPU instruction bytes do not observe physical TEMP values or task-entry MOE.
A missing local prelude alone neither diagnoses bad entry state nor supports a
guessed initializer. A raw witness must preserve the input bits and validate
its output mapping before attributing a changed value to a shift operation.

### Separate request and observation

Keep the linked entry range, task inputs and incoming operand bases
with each claimed instruction result. The resident event task uses
a controlled launch path. An application shader can have a different
entry and data history. Direct observation of known input and output
bits at a named task boundary can distinguish execution-control
setup from a numerical instruction mismatch.

[Resident instruction forms](../../hardware/microkernel-isa.md)

## Remaining numerical and execution boundaries

Host encoding checks verify the fields exercised by the project assembler.
Physical PA delivery, literal values, general MOE
state, floating-point precision, floor/FRC semantics, sampler visibility and
GPU completion need separate checks. Keep signed
zero, nonfinite values and arithmetic order explicit.

The [interpolation/PACK](interpolation-pack-contract.md) and
[depth](depth-contract.md) chapters say which numerical and
observation contracts are measured and which are open. [Texture
delivery](../../hardware/shaders.md#texture-delivery) and [SECONDARY
constants](../../hardware/shaders.md#program-addresses-and-data) are distinct input contracts.
Current compilation and admission belong to the [compiler guide](../../internals/compiler/index.md),
with the claims in the [hardware register](../register.md).

## How we know this

[Instruction width and bank units](../register.md#hw-link-001--code-bank-units),
[task entry and extent](../register.md#hw-link-003--task-entries)
and [event data-master examples](../register.md#hw-mk-001).
