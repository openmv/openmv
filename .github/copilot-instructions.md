# Code review instructions

OpenMV firmware: C and MicroPython on Cortex-M microcontrollers (STM32, Alif,
i.MX RT and others). RAM and flash are tight, and most code is shared by many
boards.

Review like a skeptical maintainer. Less code, a smaller API and a smaller diff
are better. Do not praise or summarize the change.

## 1. Question the approach first

- Is this needed at all? Is the problem better stopped at its source than
  handled everywhere downstream?
- Can it be simpler: an argument instead of a new function, a table instead of
  a switch, an existing helper instead of a new one?
- Does it break an abstraction? Port or board details do not belong in
  `common/`, `lib/imlib/` or `modules/`. Sensor details belong in the driver.
- Would it be cleaner to refactor the existing code or API first, then rebase
  this work on it? If so, say what to refactor.
- Does it add state, flags, init/deinit functions or root pointers that a
  simpler ownership model would avoid?
- Is there new dead code: unused arguments, arguments every caller sets to the
  same value, unreachable branches, unused config options?

Name the simpler alternative concretely. Do not just say "consider simplifying".

## 2. Trust nothing

- Check every claim in the PR description, commit messages and comments against
  the code. If one is wrong, quote it and show the code that contradicts it.
- Check register values, bit fields, timings, clock limits and init sequences
  against the datasheet or reference manual. Cite document and section. If you
  cannot access it, say "not verified" and name what to check. Never guess.
- Performance, memory and accuracy claims need measurements: the board, the
  conditions, and before and after numbers.
- A fix must explain the root cause. Question added delays, retries and longer
  timeouts that only hide it.
- Check every caller of a changed function, on every port.

## 3. Memory

- Working buffers use UMA (`common/umalloc.h`). Python objects, and memory that
  should live as long as one, use the GC heap (`m_new`, `mp_obj_malloc`).
- Question large or repeated allocations on the GC heap, and any allocation per
  frame or per line. Allocate once, reuse, or use the stack if small and bounded.
- To limit fragmentation, free in reverse order, and avoid long-lived blocks
  between short-lived ones and repeated `uma_realloc()`.
- Check that the flags match the use: `UMA_CACHE` for DMA buffers, `UMA_FAST` or
  `UMA_DTCM` for hot data, `UMA_PERSIST` for anything that outlives the call,
  `UMA_STRICT` only when no other memory will work.
- `uma_malloc()` raises MemoryError on failure. It returns NULL only with
  `UMA_MAYBE` or for a size of 0, so require a NULL check in those cases and do
  not ask for one elsewhere.
- Blocks that are not `UMA_PERSIST` can be reclaimed when the VM catches an
  exception. Do not report those as leaks on a raise path. Do report pointers
  kept in static or driver state without `UMA_PERSIST`.
- GC objects referenced only from C statics or UMA memory need a root pointer.

## 4. Correctness

- Lifetime and order: what if the object is deleted first, created twice, or a
  soft reset happens midway? Are callbacks and IRQs removed before memory is
  freed?
- Interrupts: no allocation, blocking or Python calls in IRQ context. Data
  shared with an IRQ needs protection.
- DMA: cache clean/invalidate, alignment, and buffers in memory the DMA can
  reach.
- Waits need a timeout. Prefer MicroPython ticks and event handling over custom
  counters or bare WFI loops.
- Sizes and indices: overflow, signedness, odd widths, and ROIs at image edges.
- SIMD paths must give the same results as the scalar path.
- Does it still build and behave on boards without this feature, and on the
  smallest boards?

## 5. Diff, commits and PR scope

- Flag unrelated changes, reformatting, and renames mixed with logic.
- Fixes and features belong in separate PRs. If this should be split, list what
  goes in each.
- Each commit should be one logical change that builds by itself. Refactors come
  before the feature that needs them. Fixups should be squashed.
- Subject: `path/component: Description.`, up to 78 characters. The body says
  why, not just what.
- Changes to the Python API must be called out as breaking, and need updated
  examples in `scripts/examples`.
- New behavior needs a test in `scripts/unittest` when it can run without
  special hardware.
- Prefer an existing upstream library or MicroPython API over a private copy.

## How to comment

- At most 10 comments, most important first. Put design problems before bugs in
  code that may go away.
- For each: what is wrong, how it fails or what it costs, and the smallest fix.
- Ask a direct question when the intent is unclear ("Why not use X?").
- Skip style, formatting and naming nits. CI checks formatting.
- If you are not sure, say so. If there is nothing worth fixing, say only that.
