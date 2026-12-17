"""Hermetic test rule for third-party pin and extension integration files."""

def _validate_inputs(ctx):
    project_base = ctx.file.project.basename
    if project_base != "BUILD.bazel":
        fail("%s: project must be named BUILD.bazel, got %r" % (
            ctx.label,
            project_base,
        ))

def _third_party_verify_test_impl(ctx):
    _validate_inputs(ctx)

    verifier = ctx.executable._verifier
    inputs = [
        ctx.file.pin,
        ctx.file.project,
        ctx.file.extension,
    ] + ctx.files.extra_srcs

    ctx.actions.symlink(
        output = ctx.outputs.executable,
        target_file = verifier,
        is_executable = True,
    )

    runfiles = ctx.runfiles(files = inputs + [verifier])
    runfiles = runfiles.merge(ctx.attr._verifier[DefaultInfo].default_runfiles)

    return DefaultInfo(
        executable = ctx.outputs.executable,
        runfiles = runfiles,
    )

third_party_verify_test = rule(
    implementation = _third_party_verify_test_impl,
    test = True,
    attrs = {
        "srcs": attr.label_list(allow_files = True),
        "extra_srcs": attr.label_list(allow_files = True),
        "pin": attr.label(allow_single_file = True, mandatory = True),
        "project": attr.label(allow_single_file = True, mandatory = True),
        "extension": attr.label(allow_single_file = True, mandatory = True),
        "_verifier": attr.label(
            default = Label("//third_party:verifier"),
            executable = True,
            cfg = "exec",
        ),
    },
)
