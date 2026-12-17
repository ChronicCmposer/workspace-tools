"""Module extension for the pinned Git source archive.

pin.json is the single source of truth for the archive's name, version, URL,
sha256, asset, owner_repo, source_only marker, and strip_prefix. The extension
downloads the pinned Git source tarball from kernel.org, strips its top-level
directory, and generates the external repo's BUILD.bazel from code.

The generated BUILD compiles Git as a static `cc_binary` named `git` plus a
second static `cc_binary` named `git-remote-http`, the helper Git execs for
http(s):// remotes. Git's release tarball needs four headers (command-list.h,
config-list.h, hook-list.h, version-def.h) that upstream's Makefile normally
generates at build time. Those headers are committed under overlay/ in this
package and installed verbatim at the external repo root by the `overlay`
attribute; they are not generated during the build. The binaries consume them
through a tiny `cc_library` that adds the package include directory.
Everything else is a direct compile of the pinned sources; there is no shell
wrapper and no `ctx.attr.build_file` overlay. The static link comes from the
registered zero-sysroot LLVM musl toolchain plus `linkopts = ["-static"]`.

The build enables curl, OpenSSL and Expat (all vendored as sibling `@...`
targets) so HTTPS remotes work, and disables features Git makes optional and
that are not vendored (gettext, iconv, Perl, Python, Tcl/Tk, Rust, pthreads,
Unix sockets). zlib comes from `@zlib//:zlib`, which the pack/deflate code
needs to link. The generated BUILD also exposes a `templates` filegroup for
the installed hook/info/description payload.

Consumers wire this into MODULE.bazel:

       git = use_extension(
           "//third_party/git:git-module-extension.bzl",
           "git",
       )
       git.archive(name = "git")
       use_repo(git, "git")

Consumers then depend on //third_party/git:git; @git//:git is the generated
static executable.
"""

_PIN = Label("//third_party/git:pin.json")
_HEX_DIGITS = "0123456789abcdef"

def _require(pin, field):
    value = pin.get(field)
    if value == None or value == "":
        fail("third_party/git/pin.json: missing required field %r" % field)
    if type(value) != "string":
        fail("third_party/git/pin.json: field %r must be a string" % field)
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
        fail("third_party/git/pin.json: source_only must be true")

    if not pin["upstream"].startswith("https://"):
        fail("third_party/git/pin.json: upstream %r is not https" % pin["upstream"])

    sha256 = pin["sha256"]
    if len(sha256) != 64:
        fail("third_party/git/pin.json: sha256 %r is not 64 hex digits" % sha256)
    if not _is_lower_hex(sha256):
        fail("third_party/git/pin.json: sha256 %r is not lowercase hex" % sha256)

    if pin["asset"] != _upstream_basename(pin["upstream"]):
        fail(
            "third_party/git/pin.json: asset %r does not match upstream basename %r" % (
                pin["asset"],
                _upstream_basename(pin["upstream"]),
            ),
        )

    strip_prefix = pin.get("strip_prefix")
    if type(strip_prefix) != "string" or strip_prefix == "":
        fail("third_party/git/pin.json: strip_prefix must be a non-empty string")
    if strip_prefix.startswith("/") or "\\\\\\" in strip_prefix:
        fail("third_party/git/pin.json: strip_prefix %r must be a relative POSIX path" % strip_prefix)
    for part in strip_prefix.split("/"):
        if part == "..":
            fail("third_party/git/pin.json: strip_prefix %r must not contain '..'" % strip_prefix)

    return pin

def _render_build_file():
    return '''load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_library.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

# Declare every source header (including the committed overlay headers that
# the extension installed at the repo root) as inputs and put the package root
# on the include path. Without this, Bazel stages only the .c files and
# `#include "git-compat-util.h"` cannot find its header.
cc_library(
    name = "git_headers",
    hdrs = glob(["**/*.h"]),
    includes = ["."],
)

# Git's bundled GNU regex, selected by NO_REGEX=NeedsStartEnd. musl's
# <regex.h> lacks REG_STARTEND, so dependents put this directory first on the
# include path and let <regex.h> resolve here. regex.c textually includes the
# other .c files, so they are declared as textual headers rather than compiled
# twice.
cc_library(
    name = "git_regex",
    srcs = ["compat/regex/regex.c"],
    hdrs = ["compat/regex/regex.h"],
    textual_hdrs = [
        "compat/regex/regcomp.c",
        "compat/regex/regex_internal.c",
        "compat/regex/regex_internal.h",
        "compat/regex/regexec.c",
    ],
    copts = [
        "-DGAWK",
        "-DNO_MBSUPPORT",
    ],
    includes = ["compat/regex"],
    linkstatic = True,
)

# Feature flags shared by libgit and both executables. Curl/OpenSSL/Expat stay
# enabled so the `git` frontend can spawn git-remote-http and the helper can
# speak HTTPS; gettext, iconv, Perl, Python, Tcl/Tk, Rust, pthreads and Unix
# sockets remain disabled because those dependencies are not vendored.
_COMMON_COPTS = [
    "-include",
    "workspace_config.h",
    "-std=gnu99",
    "-fno-strict-aliasing",
    "-D_GNU_SOURCE",
    "-DHAVE_ALLOCA_H",
    "-DHAVE_PATHS_H",
    "-DHAVE_DEV_TTY",
    "-DHAVE_CLOCK_GETTIME",
    "-DHAVE_CLOCK_MONOTONIC",
    "-DHAVE_SYNC_FILE_RANGE",
    "-DHAVE_GETDELIM",
    "-DHAVE_GETRANDOM",
    "-DHAVE_SYSINFO",
    "-DHAVE_PLATFORM_PROCINFO",
    "-DFREAD_READS_DIRECTORIES",
    "-DNO_STRLCPY",
    "-DNO_GETTEXT",
    "-DNO_ICONV",
    "-DNO_PERL",
    "-DNO_PTHREADS",
    "-DNO_PYTHON",
    "-DNO_REGEX=NeedsStartEnd",
    "-DNO_RUST",
    "-DNO_TCLTK",
    "-DNO_UNIX_SOCKETS",
    "-DSHA1_DC",
    "-DSHA256_BLK",
    "-DSHA1DC_NO_STANDARD_INCLUDES",
    "-DSHA1DC_INIT_SAFE_HASH_DEFAULT=0",
]
# Sources shared by the `git` frontend and `git-remote-http`: upstream's
# libgit.a plus compat code. Standalone programs are excluded here and
# supplied by the executable that owns them (git.c + builtin/* for `git`,
# remote-curl.c + http.c + http-walker.c for the remote helper).
_LIB_SRCS = glob(
    ["*.c"],
    exclude = [
        "common-main.c",
        "daemon.c",
        "git.c",
        "http-backend.c",
        "http-fetch.c",
        "http-push.c",
        "http-walker.c",
        "http.c",
        "imap-send.c",
        "remote-curl.c",
        "scalar.c",
        "sh-i18n--envsubst.c",
        "shell.c",
        "unix-socket.c",
        "unix-stream-server.c",
    ],
) + glob([
    "compiler-tricks/*.c",
    "ewah/*.c",
    "negotiator/*.c",
    "odb/*.c",
    "refs/*.c",
    "reftable/*.c",
    "sha1dc/*.c",
    "sha256/block/*.c",
    "trace2/*.c",
    "xdiff/*.c",
]) + [
    "compat/fopen.c",
    "compat/linux/procinfo.c",
    "compat/nonblock.c",
    "compat/obstack.c",
    "compat/open.c",
    "compat/qsort_s.c",
    "compat/strlcpy.c",
    "compat/terminal.c",
]

cc_library(
    name = "git_lib",
    srcs = _LIB_SRCS,
    copts = _COMMON_COPTS,
    linkstatic = True,
    deps = [
        ":git_headers",
        ":git_regex",
        "@curl//:curl",
        "@openssl//:openssl",
        "@zlib//:zlib",
    ],
)

cc_binary(
    name = "git",
    srcs = [
        "common-main.c",
        "git.c",
    ] + glob(["builtin/*.c"]),
    copts = _COMMON_COPTS,
    linkopts = ["-static"],
    deps = [":git_lib"],
)

# Upstream's `git-remote-http` (installed with https/ftp/ftps aliases). The
# helper is what `git` execs for http(s):// remotes; GIT_EXEC_PATH=/bin makes
# it resolve as /bin/git-remote-http.
cc_binary(
    name = "git-remote-http",
    srcs = [
        "common-main.c",
        "http-walker.c",
        "http.c",
        "remote-curl.c",
    ],
    copts = _COMMON_COPTS,
    linkopts = ["-static"],
    deps = [
        ":git_lib",
        "@curl//:curl",
        "@expat//:expat",
        "@openssl//:openssl",
        "@zlib//:zlib",
    ],
)

# The installed template payload: description, info/exclude, and executable
# hook samples. Build-system files (Makefile, meson.build) and .gitignore are
# not part of an installed Git.
filegroup(
    name = "hook_samples",
    srcs = glob(["templates/hooks/*.sample"]),
)

filegroup(
    name = "template_data",
    srcs = [
        "templates/description",
        "templates/info/exclude",
    ],
)

filegroup(
    name = "templates",
    srcs = [
        ":hook_samples",
        ":template_data",
    ],
)

# Keep the individual template files exported as a stable label surface for
# external consumers. The rootfs packaging itself consumes the filegroups above
# through pkg_files with strip_prefix.from_root("templates"), which handles the
# external workspace root.
exports_files(
    glob(["templates/hooks/*.sample"]) + [
        "templates/description",
        "templates/info/exclude",
    ],
)
'''


def _git_archive_impl(ctx):
    pin = _parse_pin(ctx)

    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["strip_prefix"],
    )

    overlay_root = ctx.path(ctx.attr.overlay)
    if not overlay_root.is_dir:
        fail("third_party/git:overlay must resolve to a directory of headers")
    for entry in overlay_root.readdir():
        if entry.is_dir:
            fail("third_party/git:overlay must be flat; found directory %r" % entry.basename)
        ctx.file(entry.basename, ctx.read(entry))

    ctx.file("BUILD.bazel", _render_build_file())

_git_archive = repository_rule(
    implementation = _git_archive_impl,
    attrs = {
        "pin": attr.label(
            default = _PIN,
            allow_single_file = True,
        ),
        "overlay": attr.label(
            default = Label("//third_party/git:overlay"),
            allow_files = True,
        ),
    },
    doc = "Fetches the source archive pinned in pin.json, installs committed headers, and generates BUILD.bazel.",
)

def _git_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _git_archive(
                name = tag.name,
                pin = tag.pin,
            )

git = module_extension(
    implementation = _git_impl,
    tag_classes = {
        "archive": tag_class(
            attrs = {
                "name": attr.string(mandatory = True),
                "pin": attr.label(default = _PIN, allow_single_file = True),
            },
        ),
    },
)
