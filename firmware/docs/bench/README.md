# Bench evidence

Records from real hardware that close open items in a memory profile (`src/mem/profiles/*.inc`). The rules come from `docs/specs/memory-bring-up.txt`, section 4: no controller register write goes into a profile without a sourced definition or a repeatable, recorded effect.

Keep one folder per board specimen, for example `docs/bench/board-1.0-k4d263238m-01/`, containing:

## `board.md`

- Board revision, NV2A stepping, DRAM package markings (spec section 1)
- Which diagnostic channel was observable: COM1, port `0xE9` or POST port `0x80` (spec section 2)
- Image hash of every firmware build tested

## `operations.md`

One entry per proposed controller operation:

| Field | Record |
|-------|--------|
| Step | Which spec step it implements (e.g. "3a. PRECHARGE ALL") |
| Register | Offset from BAR0, access width |
| Writable mask | Bits confirmed writable |
| Value / encoding | Value written, or field encoding with units |
| Ordering | What must happen before and after |
| Readback | Status or readback register and expected value |
| Evidence | Trace file(s) showing the command at the DRAM pins (CK/CK#, CKE, CS#, RAS#, CAS#, WE#, BA, address lines) and its timing |
| Reached every device | Confirmed on each populated chip and chip select |

A register snapshot taken after the fact can't validate transient commands or their spacing; a trace is required.

## `traces/`

Logic-analyser or scope captures referenced from `operations.md`.

## `results.md`

- Repeated cold starts from fully discharged power: count, passes, failures
- Warm reset, tested separately
- Pre-RAM RAM tests (walking 1/0, boundary markers, retention) per run
- Shared-memory stress with CPU and GPU traffic
- Confirmation that later PCI enumeration and GPU setup leave memory working

## Clean-room note

Some sources the spec cites describe work built on Microsoft's BIOS. Xbox256MB, for example, patches it. Use them only for behavioural facts, such as the geometry and auto-precharge interaction the spec mentions. Never take register values or sequences from them. Values must come from a datasheet, public register documentation, or your own traces.

## Closing an item

1. Record the evidence above.
2. In the profile, replace the `MEMOP_OPEN` line with `MEMOP_WRITE`, `MEMOP_POLL`, `MEMOP_POLL_NONZERO` or `MEMOP_DELAY_US` entries. Put the evidence path in each entry's source string, e.g. `"docs/bench/board-1.0-k4d263238m-01/operations.md#3a"`.
3. Fill any `0` (open) timing value in the profile from the DRAM datasheet, citing the table.
4. The profile builds only when no open items remain.
