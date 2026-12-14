## What changes and why?

Name the subsystem and milestone. Describe one problem and the invariant or document affected. Link a related issue if applicable.

## Evidence

Give the smallest example, calculation or check you performed. Call out anything unverified. For a wording-only change, a preview and link check are enough.

For Rust changes, report the applicable Cargo checks from the [development guide](https://github.com/LeafStor/LeafStor/blob/main/docs/development.md). Distinguish core/simulator tests, file image checks, ironspdk checks and hardware acceptance.

## Risk and review

Explain any effect on block ownership, durability, redundancy, authorization, metric cardinality, UI state or compatibility. If AI drafted a substantive part, briefly describe what it produced and how you checked it.

- [ ] I read the whole diff and can explain the change.
- [ ] I checked affected examples, links, diagrams and acceptance cases, where applicable.
- [ ] For storage changes, I checked that the core, public APIs and disk format stay independent of the I/O library and reported any gaps in backend compatibility testing.
- [ ] I have the right to share this material and removed all private data.
