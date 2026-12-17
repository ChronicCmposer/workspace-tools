# workspace-tools

Bazel repository delivering two static musl C tools for downstream
repositories:

- `workspace_status` — emits `STABLE_GIT_TAG` / `STABLE_GIT_COMMIT` workspace
  status values after a strict Git provenance preflight.
- `publish` — copies validated release archives from Bazel runfiles to
  `$HOME/Downloads` with a `-v<tag>` suffix and prints `sha256sum`-compatible
  output after verifying provenance and target freshness.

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
bazel build --config=release //release:release_tars
```

Outputs:

- `//release:workspace_tools_amd64` → `workspace-tools-linux-amd64.tar.gz`
- `//release:workspace_tools_arm64` → `workspace-tools-linux-arm64.tar.gz`

Each archive has a top-level `workspace-tools-linux-<arch>/` directory:

```text
workspace-tools-linux-<arch>/
  BUILD.bazel                     # mode 0644
  bin/workspace_status            # mode 0755, static musl ELF
  bin/publish                     # mode 0755, static musl ELF
```

The archive `BUILD.bazel` exposes public labels for downstream pins:

```python
package(default_visibility = ["//visibility:public"])
exports_files(["BUILD.bazel"])
filegroup(name = "workspace_status", srcs = ["bin/workspace_status"])
filegroup(name = "publish", srcs = ["bin/publish"])
```

Archives intentionally contain only the two binaries and `BUILD.bazel`. No
`BUILD-INFO.txt` is embedded, and no shell launchers, `release.sh`, or
`rules/publish.bzl` files are shipped; downstream consumers keep their local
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
   bazel build --config=release //release:release_tars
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
