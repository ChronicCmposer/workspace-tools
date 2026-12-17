"""Module extension for the pinned curl source archive.

pin.json is the single source of truth for the archive's name, version, URL,
sha256, asset, source_only, and strip_prefix. The extension downloads the
pinned curl release tarball, strips its top-level directory, installs the
committed overlay files (the configure-generated header) at their upstream
relative paths, and generates the external repo's BUILD.bazel from code.

The generated BUILD compiles the pinned lib/ C sources directly into a static
`cc_library` named `curl`; no generated build rules, no prebuilt archive, and
no configure or make runs at build time. The only generated input,
lib/curl_config.h, was produced once by running upstream `configure` for this
exact pin outside the repo and is committed under third_party/curl/overlay/.
configure was run against static OpenSSL 3.5.1 (--with-openssl) and zlib 1.3.1
(--with-zlib) built for the hermetic linux-aarch64/musl target, with libidn2,
nghttp2, libssh2, libssh, brotli, zstd, gssapi, libpsl, librtmp, the LDAP/RTSP/
dict/telnet/tftp/pop3/imap/smtp/gopher/mqtt protocols, and the built-in manual
disabled. The header therefore sets USE_OPENSSL and the HAVE_OPENSSL_*/
HAVE_LIBZ macros while leaving HTTP and HTTPS enabled, and its runtime probes
(strerror_r, arc4random, CURL_OS) match the hermetic musl target. The generated
`curl` library depends on @openssl//:openssl and @zlib//:zlib so those
transitive include paths are available when compiling lib/vtls/openssl.c and
the zlib-backed transfer paths.

Consumers wire this into MODULE.bazel:

       curl = use_extension(
           "//third_party/curl:curl-module-extension.bzl",
           "curl",
       )
       curl.archive(name = "curl")
       use_repo(curl, "curl")

Consumers then depend on //third_party/curl:curl once Wave 3 adds the alias;
the generated external target is @curl//:curl.
"""

_PIN = Label("//third_party/curl:pin.json")
_HEX_DIGITS = "0123456789abcdef"

def _require(pin, field):
    value = pin.get(field)
    if value == None or value == "":
        fail("third_party/curl/pin.json: missing required field %r" % field)
    if type(value) != "string":
        fail("third_party/curl/pin.json: field %r must be a string" % field)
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
        fail("third_party/curl/pin.json: source_only must be a boolean")
    if source_only and "binary" in pin:
        fail("third_party/curl/pin.json: source_only pins must not set 'binary'")

    if not pin["upstream"].startswith("https://"):
        fail("third_party/curl/pin.json: upstream %r is not https" % pin["upstream"])

    sha256 = pin["sha256"]
    if len(sha256) != 64:
        fail("third_party/curl/pin.json: sha256 %r is not 64 hex digits" % sha256)
    if not _is_lower_hex(sha256):
        fail("third_party/curl/pin.json: sha256 %r is not lowercase hex" % sha256)

    if not source_only:
        _require(pin, "binary_sha256")
        binary_sha256 = pin["binary_sha256"]
        if len(binary_sha256) != 64:
            fail("third_party/curl/pin.json: binary_sha256 %r is not 64 hex digits" % binary_sha256)
        if not _is_lower_hex(binary_sha256):
            fail("third_party/curl/pin.json: binary_sha256 %r is not lowercase hex" % binary_sha256)

    upstream_basename = pin["upstream"].split("#")[0].split("?")[0].split("/")[-1]
    if pin["asset"] != upstream_basename:
        fail("third_party/curl/pin.json: asset %r does not match upstream basename %r" % (pin["asset"], upstream_basename))

    if "strip_prefix" not in pin:
        fail("third_party/curl/pin.json: missing required field 'strip_prefix'")
    strip_prefix = pin["strip_prefix"]
    if type(strip_prefix) != "string" or strip_prefix == "":
        fail("third_party/curl/pin.json: strip_prefix must be a non-empty string")
    if strip_prefix.startswith("/") or "\\" in strip_prefix:
        fail("third_party/curl/pin.json: strip_prefix %r must be a relative POSIX path" % strip_prefix)
    for part in strip_prefix.split("/"):
        if part == "..":
            fail("third_party/curl/pin.json: strip_prefix %r must not contain '..'" % strip_prefix)

    return pin

def _render_build_file():
    return """load("@rules_cc//cc:cc_library.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

# Compile the pinned curl lib/ sources directly into a static library. The
# configure-generated lib/curl_config.h is installed by the repository rule at
# its upstream relative path, so no configure/make runs at build time.
cc_library(
    name = "curl",
    srcs = glob(
        ["lib/**/*.c"],
        exclude = [
            "lib/tests/**",
        ],
    ),
    hdrs = glob(
        [
            "include/curl/*.h",
            "lib/**/*.h",
        ],
        exclude = ["lib/curl_config.h"],
    ) + ["lib/curl_config.h"],
    includes = [
        "include",
        "lib",
    ],
    linkstatic = True,
    # @openssl and @zlib export their own include roots, so compiling the TLS
    # backend (lib/vtls/openssl.c) and the zlib-backed transfer paths resolves
    # <openssl/*.h> and <zlib.h> transitively.
    deps = [
        "@openssl//:openssl",
        "@zlib//:zlib",
    ],
    # Mirrors libcurl's own compile definitions: HAVE_CONFIG_H selects
    # lib/curl_config.h, BUILDING_LIBCURL exports the API, CURL_STATICLIB marks
    # a static consumer, and _GNU_SOURCE comes from configure's CPPFLAGS.
    copts = [
        "-DHAVE_CONFIG_H",
        "-DBUILDING_LIBCURL",
        "-DCURL_STATICLIB",
        "-D_GNU_SOURCE",
    ],
)
"""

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
        fail("third_party/curl overlay: directory nesting exceeds 32 levels")
    return files

def _install_overlay(ctx):
    root = ctx.path(ctx.attr.overlay)
    if not root.is_dir:
        fail("third_party/curl overlay: %s is not a directory" % root)
    for file, relative in _overlay_files(root):
        ctx.file(relative, ctx.read(file))

def _curl_archive_impl(ctx):
    pin = _parse_pin(ctx)

    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["strip_prefix"],
    )
    _install_overlay(ctx)
    ctx.file("BUILD.bazel", _render_build_file())

_curl_archive = repository_rule(
    implementation = _curl_archive_impl,
    attrs = {
        "pin": attr.label(
            default = _PIN,
            allow_single_file = True,
        ),
        "overlay": attr.label(
            default = Label("//third_party/curl:overlay"),
            allow_files = True,
        ),
    },
    doc = "Fetches the curl source archive pinned in pin.json and generates BUILD.bazel.",
)

def _curl_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _curl_archive(
                name = tag.name,
                pin = tag.pin,
                overlay = tag.overlay,
            )

curl = module_extension(
    implementation = _curl_impl,
    tag_classes = {
        "archive": tag_class(
            attrs = {
                "name": attr.string(mandatory = True),
                "pin": attr.label(default = _PIN, allow_single_file = True),
                "overlay": attr.label(
                    default = Label("//third_party/curl:overlay"),
                    allow_files = True,
                ),
            },
        ),
    },
)
