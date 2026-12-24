---
name: story
description: Implements a BrewESP user story, GitHub issue, feature request or bug fix from start to finish with the project's agents (planner, coder, verifier, reviewer, safety-reviewer). Use when the user gives a story, an issue number or link, or asks for something to be built or fixed in this repository. Not for questions, explanations or reviews without changes.
argument-hint: "[issue number, issue link or story text]"
---

# Implement a story

Follow `AGENTS.md`. Risk levels, high-risk paths and quality gates are defined in
`docs/agent-workflow.md`. The main session coordinates and talks to the user in
the user's language. The agents do the work.

## 1. Understand

- For an issue, read it with comments (`gh issue view <nr> --comments`) and check
  for an existing branch or pull request.
- Read the code the story touches. Raise what it leaves open instead of deciding
  silently: missing decisions, and requirements that conflict with the code or
  cost more than they seem.
- Ask everything that changes the solution at once, most important first, each
  with a proposed answer. Wait for the reply. If nothing is open, continue.

## 2. Classify

Pick **small**, **normal** or **high** as defined in `docs/agent-workflow.md` and
tell the user which and why in one sentence. The user can change it.

## 3. Prepare

- Run `git status` and preserve existing changes.
- Create a branch from an updated `main` as described in `AGENTS.md`.
- Move the Project item to `In progress`. If there is no item, or it cannot be
  moved, say so.

## 4. Plan

- **small:** write one work item yourself, show it and continue.
- **normal** and **high:** delegate to `planner`. Take its open questions to the
  user, then show the plan and wait for approval before any code changes.
- For a bug, the root cause comes first: phases 1-3 of the `debug` skill.

## 5. Implement, verify and review

Finish these steps for one work item before starting the next. Never run coders in
parallel, because they share the working tree.

1. **Implement.** For a small item, do it yourself under the rules in
   `.claude/agents/coder.md`. Otherwise delegate to `coder` with the work item. On
   `NEEDS_CONTEXT`, answer from the issue and plan or ask the user. On `BLOCKED`,
   stop and report.
2. **Verify.** Delegate to `verifier` with the list of changed files. Its run is
   the evidence, not the coder's report.
3. **Review.** Delegate to `reviewer` with the work item, the coder's report and
   the diff. For a high-risk item, also delegate to `safety-reviewer`.
4. **Fix.** Send critical and should-fix findings back to the coder, then verify
   again. Report suggestions without fixing them.

If the same failure returns, go back to phase 1 of `debug` instead of stacking
fixes. After two failed rounds, run `coder` once more with `model: opus` and
everything already tried. If that fails too, stop and report.

When the plan had more than one work item, finish with one `reviewer` run on the
whole branch (`git diff main`, plus untracked files), and one `safety-reviewer`
run if any item was high risk.

## 6. Finish

- Claim only what the verifier's last run after the last change shows.
- Run `git diff --check`. Commit only files that belong to the story, and only
  when the user has asked for a commit.
- Push, open a pull request, merge or flash a device only when the user asks.
- After a push, follow the pull request checks and report the result.
- Move the item to `In review` when the change is verified. Do not close the
  issue.

End with a short report: risk level, what changed, check results, findings left
open, what must be tried on a real ESP32, and what the user needs to do next.
