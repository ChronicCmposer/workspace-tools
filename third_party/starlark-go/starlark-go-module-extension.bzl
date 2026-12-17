"""Module extension for the pinned go.starlark.net source archive.

pin.json is the single source of truth for the archive's name, version, URL,
sha256, asset, source_only, and strip_prefix. The extension downloads the
pinned GitHub source archive, strips its top-level directory, and generates the
external repo's BUILD.bazel files from code. Only the ``syntax`` package is
wired into a Bazel target; the rest of the archive is left untouched.

Consumers wire this into MODULE.bazel:

       starlark_go = use_extension(
           "//third_party/starlark-go:starlark-go-module-extension.bzl",
           "starlark_go",
       )
       starlark_go.archive(name = "starlark_go")
       use_repo(starlark_go, "starlark_go")

Consumers then depend on //third_party/starlark-go:starlark-go;
@starlark_go//syntax is the generated go_library.
"""

_PIN = Label("//third_party/starlark-go:pin.json")
_HEX_DIGITS = "0123456789abcdef"

def _require(pin, field):
    value = pin.get(field)
    if value == None or value == "":
        fail("third_party/starlark-go/pin.json: missing required field %r" % field)
    if type(value) != "string":
        fail("third_party/starlark-go/pin.json: field %r must be a string" % field)
    return value

def _is_lower_hex(value):
    if value == "":
        return False
    for ch in value.elems():
        if ch not in _HEX_DIGITS:
            return False
    return True

def _parse_pin(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))

    for field in ["name", "version", "upstream", "sha256", "owner_repo", "asset"]:
        _require(pin, field)

    source_only = pin.get("source_only", False)
    if type(source_only) != "bool":
        fail("third_party/starlark-go/pin.json: source_only must be a boolean")
    if source_only and "binary" in pin:
        fail("third_party/starlark-go/pin.json: source_only pins must not set 'binary'")

    if not pin["upstream"].startswith("https://"):
        fail("third_party/starlark-go/pin.json: upstream %r is not https" % pin["upstream"])

    sha256 = pin["sha256"]
    if len(sha256) != 64:
        fail("third_party/starlark-go/pin.json: sha256 %r is not 64 hex digits" % sha256)
    if not _is_lower_hex(sha256):
        fail("third_party/starlark-go/pin.json: sha256 %r is not lowercase hex" % sha256)

    if not source_only:
        _require(pin, "binary_sha256")
        binary_sha256 = pin["binary_sha256"]
        if len(binary_sha256) != 64:
            fail("third_party/starlark-go/pin.json: binary_sha256 %r is not 64 hex digits" % binary_sha256)
        if not _is_lower_hex(binary_sha256):
            fail("third_party/starlark-go/pin.json: binary_sha256 %r is not lowercase hex" % binary_sha256)

    upstream_basename = pin["upstream"].split("?")[0].split("/")[-1]
    if pin["asset"] != upstream_basename:
        fail("third_party/starlark-go/pin.json: asset %r does not match upstream basename %r" % (pin["asset"], upstream_basename))

    if "strip_prefix" not in pin:
        fail("third_party/starlark-go/pin.json: missing required field 'strip_prefix'")
    strip_prefix = pin["strip_prefix"]
    if type(strip_prefix) != "string" or strip_prefix == "":
        fail("third_party/starlark-go/pin.json: strip_prefix must be a non-empty string")
    if strip_prefix.startswith("/") or "\\" in strip_prefix:
        fail("third_party/starlark-go/pin.json: strip_prefix %r must be a relative POSIX path" % strip_prefix)
    for part in strip_prefix.split("/"):
        if part == "..":
            fail("third_party/starlark-go/pin.json: strip_prefix %r must not contain '..'" % strip_prefix)

    return pin

def _render_build_file():
    return """package(default_visibility = ["//visibility:public"])
"""

def _render_syntax_build_file():
    return """load("@rules_go//go:def.bzl", "go_library")

package(default_visibility = ["//visibility:public"])

go_library(
    name = "syntax",
    srcs = glob(
        ["*.go"],
        exclude = ["*_test.go"],
    ),
    importpath = "go.starlark.net/syntax",
    visibility = ["//visibility:public"],
)
"""

def _starlark_go_archive_impl(ctx):
    pin = _parse_pin(ctx)

    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["strip_prefix"],
    )
    ctx.file("BUILD.bazel", _render_build_file())
    ctx.file("syntax/BUILD.bazel", _render_syntax_build_file())

_starlark_go_archive = repository_rule(
    implementation = _starlark_go_archive_impl,
    attrs = {
        "pin": attr.label(
            default = _PIN,
            allow_single_file = True,
        ),
    },
    doc = "Fetches the source archive pinned in pin.json and generates BUILD.bazel files.",
)

def _starlark_go_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _starlark_go_archive(
                name = tag.name,
                pin = tag.pin,
            )

starlark_go = module_extension(
    implementation = _starlark_go_impl,
    tag_classes = {
        "archive": tag_class(
            attrs = {
                "name": attr.string(mandatory = True),
                "pin": attr.label(default = _PIN, allow_single_file = True),
            },
        ),
    },
)
