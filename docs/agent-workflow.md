# BrewESP Agent Workflow

This document defines a repo-specific multi-agent workflow for planning,
implementation, review, and verification work in BrewESP.

Use this alongside [AGENTS.md](../AGENTS.md):

- `AGENTS.md` holds hard repository rules and safety constraints.
- `.claude/skills/story/SKILL.md` is the step-by-step workflow.
- `.claude/skills/debug/SKILL.md` is how root causes are found.
- `.claude/agents/*.md` holds the role prompts. Claude Code loads them as
  subagents. Other tools, such as Codex, read the file for the role they take.
- `docs/work-item-template.yaml` defines the handoff shape between agents.
- This file defines risk levels, high-risk paths and quality gates.

## Goals

The workflow should:

- split work into small tasks with independent write scopes
- make firmware safety constraints explicit
- avoid accidental cross-area edits
- require evidence before a task is considered ready for review
- keep docs, schemas, and behavior aligned when contracts change

## Roles

### `planner`

Break the incoming goal or project item into a small number of concrete work
items with stable task ids, allowed paths, required checks, and a checkable
definition of done. Lists what the goal left open instead of deciding silently.

### `coder`

Implement exactly one work item, test first, and stay inside its allowed paths.

### `reviewer`

Review the patch against scope, definition of done, and BrewESP repository
rules. Focus on concrete findings and regressions.

### `verifier`

Run the quality gates for the changed files and report hard pass/fail signals.

### `safety-reviewer`

Required for tasks that touch the physical control path or device/config
contracts that can affect safe runtime behavior.

## Required work item fields

Every planned work item should follow the shared schema in
`docs/work-item-template.yaml`.

Minimum required fields:

- `task_id`
- `title`
- `goal`
- `allowed_paths`
- `forbidden_paths`
- `depends_on`
- `risk_level`
- `requires_safety_review`
- `required_checks`
- `definition_of_done`

## Write-scope rules

Prefer tasks with a single primary write area:

- `firmware_v2/`
- `services/web/`
- `infra/`
- `docs/`

`firmware/` is the legacy tree. Change it only when the task says so.

Allow cross-area edits only when the task explicitly requires it, for example:

- schema or MQTT contract updates that must be reflected in code and docs
- infra changes that require service docs to stay accurate
- firmware behavior changes that need wiring, config, or contract docs updated

When possible, split work like this:

1. one task for code behavior
2. one task for docs alignment
3. one task for follow-up cleanup or optional UI polish

## Risk levels

Set the level by impact, not by the size of the change.

- `small` (`risk_level: low`): one or two files, follows an existing pattern, and
  touches no high-risk path. Examples are wording, styling, or showing a field
  that is already available. No planner is needed.
- `normal` (`risk_level: medium`): everything else outside the high-risk paths.
- `high` (`risk_level: high`): could make heating or cooling behave differently,
  or change how saved or retained config is interpreted.

When unsure between normal and high, ask whether a bug could leave a heater or
compressor on, or stop the controller from working offline. If so, it is high.

## High-risk paths

Changes in the following areas should default to `risk_level: high` and
`requires_safety_review: true`:

- `firmware_v2/src/thermostat_controller.*`
- `firmware_v2/src/profile_runtime.*`
- `firmware_v2/src/sensor_manager.*`
- `firmware_v2/src/probe_roles.h`
- `firmware_v2/src/*output*`
- `firmware_v2/src/config_store.*`
- `firmware_v2/src/app_types.h`
- `firmware_v2/src/main.cpp`, except the HTML of the local page
- the same areas in the legacy `firmware/` tree
- config and command payloads in `services/web/app/main.py` and
  `services/web/app/mqtt_bridge.py`
- `docs/mqtt-contract.md`
- `docs/schemas/`

These areas can change:

- heating/cooling mutual exclusion
- safe shutdown behavior
- stale or invalid sensor handling
- retained config semantics
- backend integration boundaries

## Quality gates

Use the strongest relevant checks available for the touched area.

### Firmware tasks

Minimum gate:

- `pio run -d firmware_v2 -e esp32dev`
- `pio test -d firmware_v2 -e native-tests`

If `pio` is not on `PATH`, use the one in PlatformIO's own environment, for
example `~/.platformio/penv/Scripts/pio.exe` on Windows. The native tests need a
host C++ compiler. On Windows without one, run them in WSL or rely on the pull
request checks, and say which.

Expected when relevant:

- manual inspection of control-path logic for heating/cooling mutual exclusion
- manual review of sensor-fault behavior
- a list of what must be tried on a real ESP32. Uploading firmware requires the
  user's go-ahead

### Web tasks

Minimum gate:

- `npm run check` in `services/web/frontend` when the frontend changed. It also
  rebuilds the committed bundle in `services/web/app/static/react`, so include
  that in the change
- `python -m compileall -q services/web/app` when the backend changed

Also when dependencies or the Dockerfile changed:

- `docker compose -f infra/compose.yaml build web`

There are no backend tests yet. Add one with the first backend logic change that
needs it.

### Infra tasks

Minimum gate:

- `docker compose -f infra/compose.yaml config`

Expected when service definitions changed:

- build the affected service image

### Docs-only tasks

Minimum gate:

- reviewer confirms changed docs match current code or intentionally describe a
  planned change

### Contract or schema tasks

Minimum gate:

- reviewer verifies alignment across code, docs, and the updated contract or
  schema files

## Approval rules

A work item is ready for `In review` only when:

- the patch stayed within scope
- required checks ran or the gap is explicitly reported
- the definition of done is satisfied
- required docs or schema updates are included
- safety review completed for high-risk tasks

Do not mark work `Done` until it is merged or explicitly accepted as complete.

## Example task decomposition

Incoming goal:

> Add a stale-sensor failsafe and show the fault in the web UI.

Good split:

1. `fw-stale-sensor-failsafe`
   Allowed paths: `firmware_v2/`, `docs/`
   Requires safety review: `true`
2. `web-fault-badge`
   Allowed paths: `services/web/`
   Requires safety review: `false`
3. `docs-fault-contract`
   Allowed paths: `docs/`
   Requires safety review: `false`

Bad split:

1. `implement-everything`
   Allowed paths: entire repo

The bad split makes review, parallel work, and blame assignment weaker.

## Operating model

The `story` skill describes the full sequence. In short:

1. Clarify the goal and set the risk level.
2. Planner emits one or more work items using the shared schema. The user
   approves the plan.
3. A coder agent is assigned exactly one work item at a time.
4. Verifier records quality-gate evidence.
5. Reviewer checks the patch against scope and done criteria.
6. Safety reviewer is required for high-risk work.
7. Only then should the task move toward `In review`.
