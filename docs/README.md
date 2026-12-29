---
title: "LDirStat documentation"
type: index
updated: "2026-12-29"
---

# LDirStat documentation

Start with [App Help](HELP.md) to use LDirStat or the [project README](../README.md) to build, package and release it.

## Features

| Capability | Behavior and acceptance criteria | Screens and interactions |
|---|---|---|
| [Saved Scans](HELP.md#saved-scans) | [File format, compatibility and read-only access](features/saved-scans/engineering.md) | [Save, open and explore a scan](features/saved-scans/ui.md) |

For features without a dedicated page, start with [App Help](HELP.md) and the [source tree guide](../AGENTS.md#structure). Add a feature page when work on that capability calls for one.

## Verification and performance

| Question | Where to look |
|---|---|
| Which checks apply to my change? | [Repository verification rules](../AGENTS.md#verification) |
| How do I compare a change with the saved baseline? | [Quick checks and reference values](../bench/baselines/README.md) |
| How do I run a full comparison? | [Commands by code area](agent-tooling.md#recommended-commands-per-code-area) and [the reasoning behind the checks](agent-tooling.md) |
| How long do comparisons take? | [Measured benchmark timings](benchmark-timings.md) |

## Development lifecycle (DLC) documents

Choose the skill for the question at hand and ask it to save the result when you want a file. Paths below are relative to `docs/`. Create directories with their first document.

| Skill | Where the result lives |
|---|---|
| `product-interview` | `changes/<change>/product.md` records the problem, goals and scope of one change. |
| `split-work` | `changes/<change>/tasks.md` lists that change's tasks and checks. |
| `engineering-interview` | `features/<capability>/engineering.md` keeps the requirements and acceptance criteria across releases. |
| `ui-design` | `features/<capability>/ui.md` describes interactions and states. Supporting files go in the adjacent `assets/` directory. |
| `architecture-design` | `architecture/decisions/NNNN-title.md` records a decision with a project-wide number. |

Use a stable lowercase name with hyphens for each capability. A new change to `saved-scans` keeps the existing feature pages and gets its own change directory. Use an issue key or a short name unused in both `changes/` and `archive/`. One change can affect several capabilities.

Keep proposed differences in `engineering-proposal.md` or `ui-proposal.md` beside the tasks until decided. Update existing feature pages in place and preserve IDs when the same requirement, acceptance criterion or flow changes.

For example, `plan-task` can find `<change>/TASK-01` at `changes/<change>/tasks.md#task-01`. A task that affects saved files can link to the [read-only requirement](features/saved-scans/engineering.md#req-05), its [acceptance check](features/saved-scans/engineering.md#ac-07) and the [browsing flow](features/saved-scans/ui.md#flow-04).

Shared terms, architecture and contracts belong in `glossary.md`, `architecture/overview.md` and `reference/` as needed. After confirmed shipment, archive a change only on explicit request. Move its whole directory to `archive/<change>/` after checking that lasting rules and links survive.
