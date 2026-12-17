# starlark-go

This package source-vendors the `go.starlark.net/syntax` package from
[`google/starlark-go`](https://github.com/google/starlark-go). It does not
check in the source bytes; Bazel fetches the pinned GitHub source archive at
build time from the URL and sha256 in `pin.json`, strips the archive's
top-level directory, and generates a `go_library` for the `syntax` package in
the external repo's `syntax/BUILD.bazel`.

From the archive, only `syntax` is built. The archive ships other packages
(`starlark`, `resolve`, `internal/...`), but this package intentionally wires up
only `syntax`; the rest of the extracted tree is left untouched and is not part
of any Bazel target. The small `starlark` package in this directory is local
code, not part of the archive.

There is **no `go.mod`, no `go.sum`, and no Gazelle / `go_deps`** integration
here. This is a Bazel-only, source-vendored dependency: the module extension in
`starlark-go-module-extension.bzl` downloads the archive and emits the
`go_library` definition. The `syntax` package imports only the Go standard
library, so it needs no additional dependencies.

## Supported entrypoints

- `//third_party/starlark-go:ast` — a `go_library` exposing the single public
  function `Parse(src string) (*syntax.File, error)`. It parses raw Starlark
  file contents with the strict default dialect and retains comments. Depend on
  this target from downstream `go_library` and `go_binary` rules. Its Go import
  path is `workspace-tools/third_party/starlark-go` and its package name is `starlark`.
- `//third_party/starlark-go:starlark-go` — an alias for the generated
  `@starlark_go//syntax` `go_library`, for consumers that need the raw syntax
  types directly. Depend on the alias, not on `@starlark_go//syntax` directly.

`Parse` is a pure function: the same input always produces the same tree, and
it is safe for concurrent use. A syntax error returns a nil tree and a non-nil
error.

## Platform support

`go.starlark.net/syntax` is pure Go and platform-independent. The source
archive is the same everywhere and is compiled for the host by the rules_go
toolchain, so there is no platform gating, no per-platform pin, and no
`starlark-go-platform.bzl`.

## Bumping the pin

Edit `pin.json` and update `version`, `upstream`, `sha256`, `asset`,
`source_only`, and `strip_prefix` together. `version` is the upstream commit
(this is not a semantic-versioned project dependency); `upstream` is the GitHub
`archive/<commit>.tar.gz` URL; `asset` must be the basename of `upstream`; and
`strip_prefix` is the archive's top-level directory (`starlark-go-<commit>`).
Verify the archive hash before committing:

```sh
curl -fsSL <upstream> | sha256sum
```

That value must equal `sha256`; `sha256` is the archive (tarball) hash. This is
a source-only dependency, so set `"source_only": true` and **omit**
`binary_sha256` (there is no extracted binary to hash). Do not set `binary`
either: the verifier rejects a `source_only` pin that also carries `binary`.
If `binary_sha256` is present it is still format-checked, but it is not required
for source-only pins. There is no overlay file: the module extension constructs
the external `BUILD.bazel` files in code from `pin.json`. After editing the pin,
rerun `bazel test //third_party/...` (or `bazel run //tools:verify`) and rebuild the
alias to confirm the new hash and pin are consistent.

## Reproducibility

GitHub's auto-generated `archive/<commit>.tar.gz` tarballs are not
contractually guaranteed to be byte-identical forever. The pinned `sha256`
turns any upstream change into a loud fetch failure rather than silent
corruption; if long-term reproducibility is required, vendor the archive or
mirror it in controlled storage and update `upstream`/`sha256` together.


## License and provenance

`go.starlark.net` is licensed under the BSD-3-Clause license
(Copyright (c) 2017 The Bazel Authors). `LICENSE` is copied verbatim from the
upstream repository root. See `NOTICE` for provenance and
`THIRD_PARTY_NOTICES.md` for the dependency and license acknowledgement.
