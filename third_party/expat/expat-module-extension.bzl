"""Module extension for the pinned Expat source archive.

pin.json is the single source of truth for the archive's name, version, URL,
sha256, asset, source_only flag, and strip_prefix. The extension downloads the
pinned Expat release tarball from GitHub, strips its top-level directory, and
generates the external repo's BUILD.bazel from code.

The generated BUILD compiles the pinned `lib/*.c` translation units
(xmlparse.c, xmlrole.c, xmltok.c) into a static `cc_library` named `expat`, so
`@expat//:expat` is a source-built static library, never a prebuilt archive.
Expat's sources `#include "expat_config.h"` and the release ships no such
header, so `lib/expat_config.h` is a committed overlay file under
`third_party/expat/overlay/` (it is not generated at fetch time). The `overlay`
attribute installs every committed file at its overlay/-relative path, so the
header lands at `lib/expat_config.h` carrying the required `XML_*`/`HAVE_*`
feature macros; `XML_STATIC` is additionally supplied through `local_defines`
so it reaches dependents of the public header. The static link comes from
`linkstatic = True` and the registered hermetic musl toolchain.

Consumers wire this into MODULE.bazel:

       expat = use_extension(
           "//third_party/expat:expat-module-extension.bzl",
           "expat",
       )
       expat.archive(name = "expat")
       use_repo(expat, "expat")

Consumers then depend on the Wave 3 alias //third_party/expat:expat, whose
actual is @expat//:expat.
"""

_PIN = Label("//third_party/expat:pin.json")
_HEX_DIGITS = "0123456789abcdef"

def _require(pin, field):
    value = pin.get(field)
    if value == None or value == "":
        fail("third_party/expat/pin.json: missing required field %r" % field)
    if type(value) != "string":
        fail("third_party/expat/pin.json: field %r must be a string" % field)
    return value

def _is_lower_hex(value):
    if value == "":
        return False
    for ch in value.elems():
        if ch not in _HEX_DIGITS:
            return False
    return True

def _upstream_basename(upstream):
    for separator in ["?", "#"]:
        index = upstream.find(separator)
        if index >= 0:
            upstream = upstream[:index]
    return upstream.split("/")[-1]

def _parse_pin(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))

    for field in ["name", "version", "upstream", "sha256", "owner_repo", "asset"]:
        _require(pin, field)

    if pin.get("source_only") != True:
        fail("third_party/expat/pin.json: source_only must be true")
    if "binary" in pin:
        fail("third_party/expat/pin.json: source_only pins must not set 'binary'")

    if not pin["upstream"].startswith("https://"):
        fail("third_party/expat/pin.json: upstream %r is not https" % pin["upstream"])

    sha256 = pin["sha256"]
    if len(sha256) != 64:
        fail("third_party/expat/pin.json: sha256 %r is not 64 hex digits" % sha256)
    if not _is_lower_hex(sha256):
        fail("third_party/expat/pin.json: sha256 %r is not lowercase hex" % sha256)

    if pin["asset"] != _upstream_basename(pin["upstream"]):
        fail("third_party/expat/pin.json: asset %r does not match upstream basename %r" % (pin["asset"], _upstream_basename(pin["upstream"])))

    strip_prefix = pin.get("strip_prefix")
    if type(strip_prefix) != "string" or strip_prefix == "":
        fail("third_party/expat/pin.json: strip_prefix must be a non-empty string")
    if strip_prefix.startswith("/") or "\\" in strip_prefix:
        fail("third_party/expat/pin.json: strip_prefix %r must be a relative POSIX path" % strip_prefix)
    for part in strip_prefix.split("/"):
        if part == "..":
            fail("third_party/expat/pin.json: strip_prefix %r must not contain '..'" % strip_prefix)

    return pin

def _overlay_files(root):
    files = []
    pending = [("", root)]
    for _ in range(32):
        if not pending:
            break
        next_pending = []
        for prefix, directory in pending:
            for child in directory.readdir():
                name = child.basename
                relative = name if prefix == "" else prefix + "/" + name
                if child.is_dir:
                    next_pending.append((relative, child))
                else:
                    files.append((child, relative))
        pending = next_pending
    if pending:
        fail("third_party/expat overlay: directory nesting exceeds 32 levels")
    return files

def _install_overlay(ctx):
    root = ctx.path(ctx.attr.overlay)
    if not root.is_dir:
        fail("third_party/expat:overlay must resolve to a directory")
    for file, relative in _overlay_files(root):
        ctx.file(relative, ctx.read(file))

def _render_build_file():
    return """load("@rules_cc//cc:cc_library.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

# Expat's compiled translation units. xmltok_impl.c and xmltok_ns.c are
# #included by xmltok.c, so they are textual headers here, not standalone
# sources; listing them in hdrs/glob would either be invisible to the sandbox
# or compiled twice.
cc_library(
    name = "expat",
    srcs = [
        "lib/xmlparse.c",
        "lib/xmlrole.c",
        "lib/xmltok.c",
    ],
    hdrs = glob(["lib/*.h"]),
    textual_hdrs = [
        "lib/xmltok_impl.c",
        "lib/xmltok_ns.c",
    ],
    includes = ["lib"],
    local_defines = ["XML_STATIC=1"],
    linkstatic = True,
)
"""

def _expat_archive_impl(ctx):
    pin = _parse_pin(ctx)

    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["strip_prefix"],
    )
    _install_overlay(ctx)
    ctx.file("BUILD.bazel", _render_build_file())

_expat_archive = repository_rule(
    implementation = _expat_archive_impl,
    attrs = {
        "pin": attr.label(
            default = _PIN,
            allow_single_file = True,
        ),
        "overlay": attr.label(
            default = Label("//third_party/expat:overlay"),
            allow_files = True,
        ),
    },
    doc = "Fetches the source archive pinned in pin.json, installs the committed overlay, and generates BUILD.bazel.",
)

def _expat_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _expat_archive(
                name = tag.name,
                pin = tag.pin,
            )

expat = module_extension(
    implementation = _expat_impl,
    tag_classes = {
        "archive": tag_class(
            attrs = {
                "name": attr.string(mandatory = True),
                "pin": attr.label(default = _PIN, allow_single_file = True),
            },
        ),
    },
)
