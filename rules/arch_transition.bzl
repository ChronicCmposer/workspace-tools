"""Rebuilds a target under a fixed-arch musl platform and symlinks its output."""

def _musl_transition_impl(settings, attr):
    if attr.to_arch not in ("amd64", "arm64"):
        fail("to_arch must be 'amd64' or 'arm64', got %r" % attr.to_arch)
    return {
        "//command_line_option:platforms": "//platforms:linux_%s_musl" % attr.to_arch,
        "//command_line_option:compilation_mode": "opt",
    }

_musl_transition = transition(
    implementation = _musl_transition_impl,
    inputs = [],
    outputs = [
        "//command_line_option:platforms",
        "//command_line_option:compilation_mode",
    ],
)

def _musl_binary_impl(ctx):
    target = ctx.attr.target[0]
    files = target[DefaultInfo].files.to_list()
    if len(files) != 1:
        fail("musl_binary target %s must produce exactly one file, got %d" % (ctx.attr.target[0].label, len(files)))
    out = ctx.actions.declare_file(ctx.attr.out)
    ctx.actions.symlink(
        output = out,
        target_file = files[0],
        is_executable = True,
    )
    return [DefaultInfo(files = depset([out]))]

musl_binary = rule(
    implementation = _musl_binary_impl,
    attrs = {
        "target": attr.label(
            cfg = _musl_transition,
            mandatory = True,
        ),
        "to_arch": attr.string(
            mandatory = True,
            values = ["amd64", "arm64"],
        ),
        "out": attr.string(mandatory = True),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)
