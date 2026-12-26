# workspace-tools

Bazel repository delivering three static musl C tools for downstream
repositories:

- `workspace_status` — emits `STABLE_GIT_TAG` / `STABLE_GIT_COMMIT` workspace
  status values after a strict Git provenance preflight.
- `publish` — copies validated release archives from Bazel runfiles to
  `$HOME/Downloads` with a `-v<tag>` suffix and prints `sha256sum`-compatible
  output after verifying provenance and target freshness.
- `bump_version` — generic, statically linked musl tool that bumps the highest
  local `vMAJOR.MINOR.PATCH` tag after requiring a clean worktree, the selected
  branch at `HEAD`, and every configured remote's copy of that branch at local
  `HEAD`; it creates an annotated tag and pushes it to every configured remote
  without force. Git repository access goes through the in-process
  `third_party/git:git_bridge` library wrapper; no external `git` process or
  `BUMP_VERSION_GIT` override is used.

  ```sh
  bump_version [--branch <name>] [--message-prefix <text>] [major|minor|patch]
  ```

  The level defaults to `patch`, `--branch` defaults to `main`, and
  `--message-prefix` defaults to `Release`; the tag message is
  `<message-prefix> vX.Y.Z`. Downstream repositories normally expose a thin
  per-project wrapper that supplies their branch and message prefix.
  Under `bazel run` the working directory is resolved from
  `BUILD_WORKSPACE_DIRECTORY`; standalone invocation uses the current
  directory. The latest `vMAJOR.MINOR.PATCH` tag must be reachable from local
  `HEAD`. Tags are pushed without force to all configured remotes, and a push
  failure is reported while the local annotated tag remains for recovery.

Architecture modifiers in this repository are `amd64` and `arm64` (for example
`--config=amd64`, `--config=arm64`, `//platforms:linux_amd64_musl`, and
`//platforms:linux_arm64_musl`). The default build target platform is
`//platforms:linux_amd64_musl`.

## Bootstrap

After checkout, build the workspace status tool once with a no-op status
command:

```sh
bazel build --workspace_status_command=/bin/true //core:workspace_status
```

## Verification and linting

`bazel test //...` runs the C unit tests, the copied third-party dependency
verifier (`//third_party:third_party_verification`, validating each pinned
dependency's `pin.json`, project `BUILD.bazel`, and module extension), and the
no-comment lint gates for C (`//tools/lint/c:no_comments`) and Starlark
(`//tools/lint/starlark:no_comments`). Published linter archive pins retain
their upstream release asset names (`x86_64`/`aarch64`).

## Release archives

Per-architecture release archives are built with:

```sh
bazel build --config=release //:release_tars
```

Outputs:

- `//:workspace_tools_amd64` → `workspace-tools-linux-amd64.tar.gz`
- `//:workspace_tools_arm64` → `workspace-tools-linux-arm64.tar.gz`

Each archive contains the three binaries flat at the archive root:

```text
bump_version                      # mode 0755, static musl ELF
workspace_status                  # mode 0755, static musl ELF
publish                           # mode 0755, static musl ELF
```

Archives contain only the three binaries. No `bin/` directory, top-level wrapper
directory, `BUILD.bazel`, `BUILD-INFO.txt`, shell launchers, `release.sh`, or
`rules/publish.bzl` files are embedded; downstream consumers supply any Bazel
repository metadata in their own module extensions and keep their local
`rules/publish.bzl`.

## Release procedure

1. Ensure the working tree is clean and commit the final release commit on
   `main`.
2. Create an annotated tag on the final commit:

   ```sh
   git tag -a vX.Y.Z -m "Release vX.Y.Z"
   ```

3. Push `main` and the tag to both remotes **before** building the release.
   The strict provenance preflight requires clean state, branch `main`, an
   annotated `vX.Y.Z` tag at `HEAD`, and matching branch/tag commits on both
   remotes:

   ```sh
   git push origin main vX.Y.Z
   git push github main vX.Y.Z
   ```

4. Build the release archives (strict preflight runs here):

   ```sh
   bazel build --config=release //:release_tars
   ```

5. Copy versioned archives and print SHA-256 hashes:

   ```sh
   bazel run --config=release //:publish
   ```

   This writes `workspace-tools-linux-amd64-vX.Y.Z.tar.gz` and
   `workspace-tools-linux-arm64-vX.Y.Z.tar.gz` to `$HOME/Downloads` and
   prints one `<sha256>  <path>` line per archive.

6. Upload the two versioned archives to the GitHub Release and record the
   asset URLs and SHA-256 values.
