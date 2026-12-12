# Maintainer checklist

[Contributing](../CONTRIBUTING.md) · [Security policy](../SECURITY.md)

These are recommended host settings. Committing Markdown or issue templates cannot enable them.

## When opening a public repository

- Confirm the default branch is `main`. Check the README, [project progress](../PROGRESS.md), issue chooser and pull request template in GitHub's preview.
- Give contributors fork-and-PR access by default. Grant write access only after deliberate review. Use a [branch rule or ruleset](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/managing-protected-branches/about-protected-branches) to require pull requests and block force pushes and branch deletion.
- For a solo maintainer, requiring a second person's approval for every change can block the maintainer's own PRs. Start with PRs and manual review. When independent maintainers are available, require an approval and dismiss stale approvals after new commits. Require status checks only after the checks exist.
- Enable [private vulnerability reporting](https://docs.github.com/en/code-security/how-tos/report-and-fix-vulnerabilities/configure-vulnerability-reporting/configure-for-a-repository) where available. Confirm the private route from a contributor's perspective. Keep the no-details fallback in place.
- This repository ships no Actions workflow. If automation is added, start with read-only permissions, review third-party actions, pin their revisions and keep untrusted fork code away from secrets and privileged runners.

## Triage

Ask for the smallest concrete example when a report is vague. Close duplicates with a link to the original. Separate a disagreement over design from disruptive conduct. For repeated spam or harassment, use GitHub's moderation controls and the [conduct policy](../CODE_OF_CONDUCT.md). Never grant access or run an attached script simply because an issue asks for it.
