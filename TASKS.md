# Tasks

**Purpose:** This document tracks work items, organized by whether they require
user input (design discussion) or can be implemented autonomously by agents.

---

## Processes

Named workflows that can be manually triggered by user.

**Important:** Never start or restart a process once it has completed
(or been cancelled) without an explicit user instruction.
Reading this file does not constitute an instruction to start a process.

### devloop

Agent continuously picks uncompleted (`[ ]`) [Auto](#auto) tasks and implements them until all auto tasks are completed or the user cancels the process. For each task: implement, test, commit, then mark it `[x]` in place. Do not move completed tasks to Archived — leave them in Auto so the full context remains visible. If a task needs clarification, move it to [Design](#design) and pick another. If changes have already been made, decide whether the current work can be committed as a partial step or whether to discard or stash them with a descriptive message. **Stopping condition:** Only stop when (a) all Auto tasks are marked `[x]`, (b) the time limit is reached, or (c) the user explicitly tells you to stop.

### review <task>

Interactive review of a single task. The user names one specific task. Steps:

1. **Research** — read the relevant code, understand current state.
2. **Plan** — present the proposed changes to the user: what files change, how,
   and why. Keep it concise but specific enough to evaluate.
3. **Wait for approval** — do not write any code until the user explicitly
   approves the plan. If the user requests changes, revise and re-present.
4. **Implement** — make the changes, run tests.
5. **Present for review** — show the user what changed (summary + key diffs).
6. **Wait for sign-off** — do not commit until the user says to commit.
   If the user finds issues, fix and re-present.
7. **Commit** — once approved, commit and mark the task `[x]`.

The process handles exactly one task per invocation. The user can cancel at
any step; uncommitted changes should be stashed or discarded per user preference.

### designrev

Interactive session between agent and human. Walk through [Design](#design)
tasks one by one. For each task: research the code to understand the current
state, summarize findings, answer the open questions with reasoning, present
numbered options with pros/cons if applicable, and recommend a path forward.
Wait for the user's decision before moving on. Once resolved, immediately
update TASKS.md — break into concrete [Auto](#auto) tasks with implementation
notes and remove the Design entry — before moving to the next topic.
Skip any that aren't ready.

### archive

Agent moves all completed (`[x]`) tasks from [Auto](#auto) to
[Archived](#archived-completed), categorizing them under appropriate headings.
Add archive entries first, before removing completed tasks.

### cleanup

Agent removes old entries from [Archived](#archived-completed) to keep the file
concise.

### backlogsweep

Agent reviews [Backlog](#backlog) items. For each: research feasibility, check
if it's already addressed, estimate scope, and propose where it belongs —
promote to [Design](#design) or [Auto](#auto), or recommend dropping it.
Present findings for human approval before moving anything.

### rethink

Agent finds fundamental flaws in the current design or implementation: things
that were overlooked, misframed, or bolted on in ways that now need to be
reconsidered, redesigned, or overhauled. Focus on structural problems and
bad assumptions, not isolated bugs or incremental polish. Confirm with user
before adding to this file.

### bigthink

Agent identifies the features most likely to be useful for actual users. Focus
on real workflows, practical product value, missing capabilities, and changes
that would materially improve day-to-day utility or adoption. Confirm with user
before adding to this file.

### bughunt

Agent searches for bugs and lurking defects in the details: correctness issues,
security problems, UX failures, edge cases, regressions, and whatever else is
hiding between the lines. Focus on concrete, actionable problems. Confirm with
user before adding to this file.

---

## How to Add Tasks

Add bugs, refactors, and well-defined work directly to [Auto](#auto).
Add features and architecture decisions that need discussion to [Design](#design).

**Auto task format:**
```markdown
- [ ] Brief title describing the work
  Context: why this matters, current state, relevant files/locations
  Files: `path/to/file.go` (what to change), `path/to/other.go` (why)
  Acceptance: how to verify completion
```

**Design task format:**
```markdown
- Brief title describing the problem
  Context: current state, constraints, relevant files/locations
  Questions:
  - Decision point or tradeoff to resolve
```

---

## Auto

Group related tasks under `###` subheadings for readability.

### Engine Boundaries

- [x] Extract location resolution into a dedicated module
  Context: `resolve_location()` in `src/engine.c` is a dense correctness seam
  shared by `find`, `skip`, `view`, `take to`, and `take until`. It mixes base
  location lookup, staged-state precedence, line/char navigation, UTF-8
  snapping, and final clamping. The goal is a real boundary, not a cosmetic
  move.
  Files: `src/engine.c` (remove engine-local location policy), `src/engine.h`
  (stop exporting engine-only resolution details), `src/location.c`
  (new implementation), `src/location.h` (small public boundary for engine),
  `src/fileio.h` (reuse existing navigation primitives without changing their
  behavior)
  Acceptance: `resolve_location()` no longer lives in `src/engine.c`; engine
  callers use the new module; existing test suite stays green.

- [ ] Add direct tests for location resolution semantics
  Context: location behavior is currently covered mostly through end-to-end
  engine tests in `tools/test.py`, which makes location bugs show up indirectly.
  The extracted module should be tested directly against in-memory inputs for
  staged labels, match-relative locations, view clamping, line stepping, and
  UTF-8 char stepping.
  Files: `tools/` test harness files as needed for a focused location test
  target, `src/location.c` (test coverage target), `src/fileio.c`
  (in-memory navigation exercised via `io_open_buffer()`)
  Acceptance: focused tests exercise location resolution without running the
  full CLI/engine pipeline, and they cover labels, match-start/end, line
  start/end, view clamping, and UTF-8 char offsets.

### Regex Boundaries

- [x] Move regex-owned scratch and thread types out of file I/O
  Context: `src/fileio.h` currently owns `ReThread`, stores regex scratch on
  `File`, and exposes `io_set_regex_scratch()`, even though those are regex VM
  concerns. The first cleanup step should fix ownership without forcing a broad
  reader-abstraction rewrite.
  Files: `src/fileio.h` (remove regex-specific types/state), `src/regex_vm.h`
  (own regex scratch/types), `src/regex_vm.c` (consume explicit scratch rather
  than `io->re.*`), `src/fiskta.h` (store runtime regex scratch with regex
  ownership), `src/fiskta.c` (wire explicit regex scratch into VM calls)
  Acceptance: `src/fileio.h` no longer defines `ReThread` or regex scratch
  state, `io_set_regex_scratch()` is gone, and regex search uses explicit
  regex-owned scratch while preserving current behavior.

- [ ] Add focused regex VM tests using explicit scratch and in-memory input
  Context: once regex scratch ownership is explicit, the regex VM should be
  exercised more directly instead of only through engine/CLI flows. The goal is
  targeted coverage for forward/backward matching, priority behavior, anchors,
  and capacity failures over `io_open_buffer()` inputs.
  Files: `src/regex_vm.c` and `src/regex_vm.h` (test coverage target),
  `src/fileio.c` (in-memory reader path exercised), `tools/` test harness files
  as needed for a focused regex VM test target
  Acceptance: focused tests run regex search against memory-backed input with
  explicit scratch and cover forward/backward search, lazy/greedy tie-breaking,
  anchors, and work-budget or thread-capacity failures.

---

## Design

Items requiring user input before implementation. Design tasks are never
completed directly — once decisions are made, they are promoted to one or more
[Auto](#auto) tasks with implementation notes, then removed from this section.

_None currently._

---

## Backlog

Long-term ideas, not yet actionable. May graduate to "Design" or be dropped.

_None currently._

---

## Archived (Completed)

Completed tasks stay in [Auto](#auto) until moved here via the archive process.
Older entries are periodically cleared to keep the file concise.

_None currently._
