"""Macro that emits verifier tests for every third-party subpackage."""

load(":verify_rule.bzl", "third_party_verify_test")

def _package_prefix(package_name, subpackage):
    if package_name:
        return "//%s/%s" % (package_name, subpackage)
    return "//%s" % subpackage

def _target_label(package_name, subpackage, target):
    if target.startswith("//") or target.startswith("@"):
        return target
    return "%s:%s" % (_package_prefix(package_name, subpackage), target)

def _sanitize(value):
    sanitized = ""
    for character in value.elems():
        if character.isalnum() or character == "_":
            sanitized += character
        else:
            sanitized += "_"
    return sanitized

def third_party_verify_all(packages, overrides = {}):
    package_name = native.package_name()
    tests = []

    for package in packages:
        dep = package.split("/")[-1]
        override = overrides.get(dep, {})

        if override.get("skip", False):
            continue

        pin = _target_label(package_name, package, "pin.json")
        project = _target_label(package_name, package, override.get("project", "BUILD.bazel"))
        extension = _target_label(
            package_name,
            package,
            override.get("extension", dep + "-module-extension.bzl"),
        )

        name = "verify_" + _sanitize(dep)
        third_party_verify_test(
            name = name,
            srcs = [pin, project, extension],
            pin = pin,
            project = project,
            extension = extension,
            extra_srcs = [
                _target_label(package_name, package, extra)
                for extra in override.get("extra_srcs", [])
            ],
            args = [
                "$(location %s)" % pin,
                "$(location %s)" % project,
                "$(location %s)" % extension,
            ],
            size = "small",
            tags = ["third_party", "lint"],
        )
        tests.append(name)

    native.test_suite(
        name = "third_party_verification",
        tests = tests,
    )
