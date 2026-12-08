# 0001: Record architecture decisions as ADRs

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0

## Context
miniDB makes many choices (language, recovery algorithm, concurrency control, hosting). Months later
the code shows *what* was chosen but not *why*, or what else was on the table. In interviews the
"why" and "what else" are the questions that matter.

## Decision
Every significant decision gets a short Architecture Decision Record in `docs/adr/NNNN-title.md`
using `0000-template.md`. ADRs are never edited to change a decision; a new ADR supersedes the old one.

## Alternatives considered
| Option | Why rejected |
|---|---|
| A single "design decisions" section in the README | Grows into a wall of text; no history of when a decision changed. |
| Decisions only in commit messages / PR descriptions | Hard to find later; scattered across history. |
| A wiki outside the repo | Drifts out of sync with the code; not reviewed with the change. |

## Consequences and trade-offs
- Small writing cost per decision; reviewers and future readers get the reasoning for free.
- Superseding instead of editing keeps an honest record of mind changes.

## How I would explain this in an interview
I used lightweight ADRs: one Markdown file per decision with context, alternatives and trade-offs.
They live next to the code, so the reasoning is versioned with it, and when I change my mind I add
a new ADR rather than rewriting history.
