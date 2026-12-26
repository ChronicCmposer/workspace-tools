# Defect Log — shared bump_version tool (2026-12-26)

Scope reviewed: `core/bump_version.c`, `core/bump_version_test.c`,
`core/BUILD.bazel`, `third_party/git/git_bridge.{c,h}`, `README.md`.

Review covered the generic CLI flags/defaults, strict reachable-from-HEAD tag
policy, clean-tree/branch/remote-sync guards, annotated tag creation, in-process
libgit bridge usage (including tag scan, ancestry, tag write, and transport
push), partial push failure behavior, test fixture isolation, and documentation
accuracy.

| ID | Severity | Category | Status | Evidence | Description | Resolution / next step |
|----|----------|----------|--------|----------|-------------|-------------------------|
| D-22 | Info | portability | fixed | `core/bump_version.c`; `third_party/git/git_bridge.c`; `bazel build --jobs=1 //core:bump_version`. | Harness and Strimserver need one shared implementation with different branch names, tag messages, and strict tag lineage rules. | Replaced branch/message hardcoding with `--branch`/`--message-prefix`, defaulted the level to `patch`, enforced reachable-from-HEAD for all callers, and moved Git operations into the static-linked `git_bridge` wrapper. |
| D-23 | Info | verification | fixed | `bazel test --jobs=1 //core:bump_version_test --test_output=errors`. | CLI defaults and partial push failure recovery were previously untested, and the old test only covered the external-git path. | Added default-branch/default-level/default-message coverage plus partial push failure coverage; all tests pass. |

No Critical, High, Medium, or Low defects were found in this implementation.
