---
name: debug
description: Finds and explains the root cause of a BrewESP bug, test failure or unexpected device behavior without fixing it. Used by story and the planner agent for bugs, or directly when the user only wants something investigated. To fix a bug, use story.
argument-hint: "[error description, test name or issue number]"
---

# Debug systematically

No fix is proposed until the root cause is found. A change that only hides the
symptom counts as a failure. Finish each phase before the next.

Based on the `systematic-debugging` skill in
[obra/superpowers](https://github.com/obra/superpowers) (MIT license), adapted to
this project.

## Phase 1: Investigate

- Read the whole error, serial log or MQTT payload. Note the file, line and the
  value that is wrong.
- Reproduce it. Control logic can be run on the host with fake outputs, sensor
  values and time, see `firmware_v2/test/`. If it cannot be reproduced, collect
  more data instead of guessing.
- Check recent changes: `git log --oneline -20 -- <path>` and `git diff`.
- Follow the wrong value backwards to where it first becomes wrong: output, driver
  status, controller, profile runtime, config store, MQTT payload, web API, form.
- For timing and state, check boot order, reconnects, reboots, retained messages
  and `millis()` arithmetic.

## Phase 2: Compare

Find something similar that works, for example another output driver or the same
behavior in the legacy `firmware/`. List every difference.

## Phase 3: Test one hypothesis at a time

- State it: "X is the cause because Y."
- Test it with the smallest possible experiment and change one thing at a time.
- If it does not hold, form a new one. Do not build on the previous attempt.

## Phase 4: Fix, only inside `story`

- Write a test that reproduces the bug and see it fail for the right reason.
- Make one change, where the cause is, and rerun the tests.
- After three failed fixes the problem is probably structural. Stop and report.
- When the bug can turn on or keep on heating or cooling, also check that the next
  layer stops it: input validation, controller, output driver.

Used on its own, this skill stops after phase 3, changes no code and offers to fix
the bug with `story`.

## Report

- the symptom and how to reproduce it
- the root cause with file:line references, and how it was confirmed
- the proposed fix
- if no cause was found: what was checked, which hypotheses were rejected and what
  data is needed next
