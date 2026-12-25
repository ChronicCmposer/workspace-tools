# Defect Log — bump_version tool (2026-12-25)

Scope reviewed: `core/bump_version.c`, `core/bump_version_test.c`,
`core/BUILD.bazel`, root `BUILD.bazel`, and `README.md`.

Review covered worktree cleanliness, branch and remote sync guards, tag selection
and semver parsing/bumping, annotated tag creation, push behavior across all
configured remotes, process execution/pipe handling, error paths, release archive
packaging, and README accuracy.

| ID | Severity | Category | Status | Evidence | Description | Resolution / next step |
|----|----------|----------|--------|----------|-------------|-------------------------|
| D-20 | Info | verification | fixed | `bazel test //...` in `/root/dev/workspace-tools`: 13/13 tests passed, including `//core:bump_version_test`, archive/pin verifiers, and C/Starlark no-comment linters. | The third static-musl tool needed archive packaging for both architectures and unit coverage alongside the existing tools. | Added `bump_version` to both release archives and verified the full workspace-tools test suite. |
| D-21 | Info | docs | fixed | `README.md`; `core/bump_version.c:remote listing and `git ls-remote` loop`. | README states every configured remote's `dev` branch must match local `HEAD`; the implementation queries all configured remotes rather than only `origin`. | Verified behavior and tests match the documented contract; tag pushes also target every configured remote without force. |

No Critical, High, Medium, or Low defects were found in this implementation.
