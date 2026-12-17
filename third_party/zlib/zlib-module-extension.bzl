"""Module extension for the pinned zlib source archive.

pin.json is the single source of truth for the archive's name, version, URL,
sha256, asset, source_only flag, and strip_prefix. The extension downloads the
pinned zlib release tarball from zlib.net, strips its top-level directory, and
generates the external repo's BUILD.bazel from code.

The generated BUILD compiles the pinned zlib C sources into a static cc_library
and exposes it as @zlib//:zlib. No prebuilt archive is downloaded: the sources
listed by the generated BUILD are the ones in the extracted repository.

Consumers wire this into MODULE.bazel:

       zlib = use_extension(
           "//third_party/zlib:zlib-module-extension.bzl",
           "zlib",
       )
       zlib.archive(name = "zlib")
       use_repo(zlib, "zlib")

Consumers then depend on //third_party/zlib:zlib once Wave 3 adds the alias;
the generated external target is @zlib//:zlib.
"""

_PIN = Label("//third_party/zlib:pin.json")
_HEX_DIGITS = "0123456789abcdef"

def _require(pin, field):
    value = pin.get(field)
    if value == None or value == "":
        fail("third_party/zlib/pin.json: missing required field %r" % field)
    if type(value) != "string":
        fail("third_party/zlib/pin.json: field %r must be a string" % field)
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
        fail("third_party/zlib/pin.json: source_only must be a boolean")
    if not source_only:
        fail("third_party/zlib/pin.json: zlib is a source-only pin")
    if "binary" in pin:
        fail("third_party/zlib/pin.json: source_only pins must not set 'binary'")

    if not pin["upstream"].startswith("https://"):
        fail("third_party/zlib/pin.json: upstream %r is not https" % pin["upstream"])

    sha256 = pin["sha256"]
    if len(sha256) != 64:
        fail("third_party/zlib/pin.json: sha256 %r is not 64 hex digits" % sha256)
    if not _is_lower_hex(sha256):
        fail("third_party/zlib/pin.json: sha256 %r is not lowercase hex" % sha256)

    upstream_basename = pin["upstream"].split("#")[0].split("?")[0].split("/")[-1]
    if pin["asset"] != upstream_basename:
        fail("third_party/zlib/pin.json: asset %r does not match upstream basename %r" % (pin["asset"], upstream_basename))

    if "strip_prefix" not in pin:
        fail("third_party/zlib/pin.json: missing required field 'strip_prefix'")
    strip_prefix = pin["strip_prefix"]
    if type(strip_prefix) != "string" or strip_prefix == "":
        fail("third_party/zlib/pin.json: strip_prefix must be a non-empty string")
    if strip_prefix.startswith("/") or "\\" in strip_prefix:
        fail("third_party/zlib/pin.json: strip_prefix %r must be a relative POSIX path" % strip_prefix)
    for part in strip_prefix.split("/"):
        if part == "..":
            fail("third_party/zlib/pin.json: strip_prefix %r must not contain '..'" % strip_prefix)

    return pin

def _render_build_file():
    return """load("@rules_cc//cc:cc_library.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

# Compile the pinned zlib C sources directly into a static library. The
# internal headers (crc32.h, deflate.h, gzguts.h, inf*.h, trees.h, zutil.h)
# travel with the public zlib.h/zconf.h so gzguts.h's relative include works.
cc_library(
    name = "zlib",
    srcs = glob(
        ["*.c"],
        exclude = [
            "BUILD.bazel",
            "REPO.bazel",
        ],
    ),
    hdrs = glob(["*.h"]),
    # zlib's gzguts.h defines _POSIX_SOURCE after including stdio.h, so under a
    # strict -std=c* the declaration of lseek() is hidden. Define the glibc/musl
    # feature macros on the command line (as zlib's own configure does) so the
    # gz* translation units compile cleanly on every libc.
    local_defines = [
        "_DEFAULT_SOURCE=1",
        "_LARGEFILE64_SOURCE=1",
    ],
    includes = ["."],
    linkstatic = True,
)
"""

def _zlib_archive_impl(ctx):
    pin = _parse_pin(ctx)

    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["strip_prefix"],
    )
    ctx.file("BUILD.bazel", _render_build_file())

_zlib_archive = repository_rule(
    implementation = _zlib_archive_impl,
    attrs = {
        "pin": attr.label(
            default = _PIN,
            allow_single_file = True,
        ),
    },
    doc = "Fetches the source archive pinned in pin.json and generates BUILD.bazel.",
)

def _zlib_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _zlib_archive(
                name = tag.name,
                pin = tag.pin,
            )

zlib = module_extension(
    implementation = _zlib_impl,
    tag_classes = {
        "archive": tag_class(
            attrs = {
                "name": attr.string(mandatory = True),
                "pin": attr.label(default = _PIN, allow_single_file = True),
            },
        ),
    },
)
