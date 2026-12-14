# Contributing to LeafStor

[Home](README.md) · [Good first reviews](ROADMAP.md#good-first-reviews) · [Conduct](CODE_OF_CONDUCT.md) · [Security](SECURITY.md)

A useful contribution is a specific failure someone else can reproduce in the Rust block or object prototype, or in a worked design example.

## Pick the smallest useful change

- For a typo, broken link or a single worked example, send a focused pull request.
- For a possible correctness problem, open a design finding. Include the document section, starting state, sequence of events, expected result and the first rule that breaks.
- For a change to the block mapping, RAID policy, management interface, disk format, acknowledgment point, key order, cache ownership or scope, open a proposal first. Describe an alternative, its cost and the observation that would convince you to drop it.
- For sensitive issues, follow the [security policy](SECURITY.md). Keep details out of public issues and pull requests.

The [development guide](docs/development.md) describes the Rust block and object APIs, deterministic tests and image harnesses. Identify the affected [system component](docs/architecture.md) and [milestone](ROADMAP.md). Storage, management, observability and UI contributions are welcome. Rust, Ubuntu Linux and an ironspdk adapter over SPDK bdev are the implementation choices. Keep storage-library types and unsafe FFI inside the adapter. A small, reviewable change with explicit correctness checks is easier to evaluate than a broad implementation.

## Prepare a pull request

1. Fork the repository, branch from `main` and keep unrelated formatting or renames separate.
2. Read the relevant [decision](docs/decisions/README.md). Explain one problem in your own words and identify the invariant affected by your change.
3. Update affected specifications, diagrams, examples and [object cases](docs/verification.md) or [system cases](docs/system-verification.md) together. Update [project progress](PROGRESS.md) when a change adds a capability or verifies a milestone requirement.
4. Inspect the entire diff. Open changed Markdown in a preview, follow its links, check diagrams and recalculate examples. Run the applicable block tests for code changes. Run `git diff --check` before staging and `git diff --cached --check` after staging.
5. Describe what you actually verified, what remains unverified and any tools used for substantive generation. Link the related issue if one exists. Keep private prompts, credentials, customer keys and confidential material out of the submission.

## Using AI

AI-assisted contributions are welcome. The human contributor owns its quality. Check generated statements against source material, read every line, verify licensing and label estimates as estimates. Explain the reasoning behind the change and how it may fail. A short disclosure such as “AI drafted the table. I recomputed every offset and checked the source links” is enough. No chat transcript is needed.

A generated test plan is a proposal until somebody runs it. Do not claim a benchmark, crash test or review happened without evidence. Do not submit unattended batches of issues or pull requests.

## Review and maintainership

The repository owner is the initial maintainer and decides what merges. Outside changes go through pull requests. Feedback on an idea is welcome even when it challenges a previous decision. A reviewer can ask for a smaller diff, a counterexample, independent verification or a compatibility plan. High-risk format and durability changes should receive an independent technical review when a second reviewer is available.

Maintainers may close duplicate, disruptive, unrelated or unverifiable submissions and may restrict repeated abuse. A closed proposal can be reconsidered with new evidence. Opening a PR does not grant write access. Server-side protections require [separate repository settings](.github/MAINTAINERS.md).

## Rights to contribute

Submit only material you have the right to share. By intentionally submitting a contribution for inclusion in LeafStor, you agree to license it under the project's [Apache License 2.0](LICENSE). Identify any applicable third-party terms and attribution. Do not copy proprietary designs, internal source, production traces or device images into the repository.
