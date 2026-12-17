package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// baseExtension is a realistic module extension whose fetch call is supplied by
// the __IMPL__ placeholder. It satisfies every non-fetch check (module_extension,
// repository_rule, pin read/decode, generated BUILD install, pin reference).
const baseExtension = `"""Test module extension."""

_PIN = Label("//third_party/test:pin.json")

def _render_build_file(binary):
    return """load("@bazel_skylib//rules:native_binary.bzl", "native_binary")

package(default_visibility = ["//visibility:private"])

native_binary(
    name = "tool",
    src = "%s",
    out = "%s",
    visibility = ["//visibility:public"],
)
""" % (binary, binary)
__EXTRA__
def _test_archive_impl(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))
    binary = pin.get("binary", pin["name"])
__IMPL__
    ctx.file("BUILD.bazel", _render_build_file(binary))
__SYNTAX__

_test_archive = repository_rule(
    implementation = _test_archive_impl,
    attrs = {
        "pin": attr.label(default = _PIN, allow_single_file = True),
    },
)

def _test_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _test_archive(name = tag.name, pin = tag.pin)

test = module_extension(
    implementation = _test_impl,
    tag_classes = {
        "archive": tag_class(attrs = {"name": attr.string(mandatory = True)}),
    },
)
`

func extensionSource(impl, extra string) string {
	src := strings.ReplaceAll(baseExtension, "__EXTRA__", extra)
	src = strings.ReplaceAll(src, "__SYNTAX__", "")
	return strings.ReplaceAll(src, "__IMPL__", impl)
}

func extensionSourceWithSyntax(impl, extra, syntax string) string {
	src := strings.ReplaceAll(baseExtension, "__EXTRA__", extra)
	src = strings.ReplaceAll(src, "__SYNTAX__", syntax)
	return strings.ReplaceAll(src, "__IMPL__", impl)
}

const (
	archiveFetch = `    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["name"],
    )`
	downloadFetch = `    ctx.download(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        executable = True,
        output = binary,
    )`
)

const deadHelper = `
def _dead_helper(ctx):
    ctx.download(
        url = "https://example.com/tool",
        sha256 = "0123456789abcdef",
        executable = True,
        output = "tool",
    )
`

func hasAny(violations []string, substrings []string) string {
	for _, violation := range violations {
		for _, substring := range substrings {
			if strings.Contains(violation, substring) {
				return violation
			}
		}
	}
	return ""
}

func TestCheckExtensionFetch(t *testing.T) {
	tests := []struct {
		name   string
		src    string
		want   []string
		reject []string
	}{
		{
			name: "valid download_and_extract",
			src:  extensionSource(archiveFetch, ""),
			reject: []string{
				"missing ctx.download",
				"must pass a non-empty sha256",
				"must take sha256 from the pin",
				"must pass executable = True",
			},
		},
		{
			name: "valid download with executable",
			src:  extensionSource(downloadFetch, ""),
			reject: []string{
				"missing ctx.download",
				"must pass a non-empty sha256",
				"must take sha256 from the pin",
				"must pass executable = True",
			},
		},
		{
			name: "no fetch primitive",
			src:  extensionSource("", ""),
			want: []string{"missing ctx.download(...) or ctx.download_and_extract(...) call in repository implementation"},
		},
		{
			name: "download only in dead top-level helper",
			src:  extensionSource("", deadHelper),
			want: []string{"missing ctx.download(...) or ctx.download_and_extract(...) call in repository implementation"},
		},
		{
			name: "download without sha256",
			src: extensionSource(`    ctx.download(
        url = pin["upstream"],
        executable = True,
        output = binary,
    )`, ""),
			want: []string{"must pass a non-empty sha256 for integrity"},
		},
		{
			name: "download_and_extract without sha256",
			src: extensionSource(`    ctx.download_and_extract(
        url = pin["upstream"],
        stripPrefix = pin["name"],
    )`, ""),
			want: []string{"must pass a non-empty sha256 for integrity"},
		},
		{
			name: "download missing executable True",
			src: extensionSource(`    ctx.download(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        output = binary,
    )`, ""),
			want: []string{"must pass executable = True"},
		},
		{
			name: "fetch primitive only in comment and string",
			src: extensionSource(`    # ctx.download(url = pin["upstream"], sha256 = pin["sha256"], executable = True)
    note = "ctx.download_and_extract(url = pin)"`, ""),
			want: []string{"missing ctx.download(...) or ctx.download_and_extract(...) call in repository implementation"},
		},
		{
			name: "sha256 not taken from pin",
			src: extensionSource(`    ctx.download(
        url = pin["upstream"],
        sha256 = "0123456789abcdef",
        executable = True,
        output = binary,
    )`, ""),
			want: []string{"must take sha256 from the pin"},
		},
		{
			name: "broken dead helper ignored when implementation fetches",
			src:  extensionSource(archiveFetch, deadHelper),
			reject: []string{
				"missing ctx.download",
				"must pass a non-empty sha256",
				"must pass executable = True",
			},
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			violations := checkExtension("third_party/test/test-module-extension.bzl", []byte(test.src), "pin.json", true, false)
			for _, want := range test.want {
				if hasAny(violations, []string{want}) == "" {
					t.Errorf("expected a violation containing %q, got %v", want, violations)
				}
			}
			if got := hasAny(violations, test.reject); got != "" {
				t.Errorf("unexpected violation %q; all violations: %v", got, violations)
			}
		})
	}
}

// TestVerifyExecutableRequirement exercises the pin-driven executable rule end
// to end: only a pin that declares a binary field requires executable = True on
// its bare ctx.download(...) calls. Raw-file/patch downloads (no binary) must
// be accepted without an executable bit.
func TestVerifyExecutableRequirement(t *testing.T) {
	const downloadWithoutExecutable = `    ctx.download(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        output = binary,
    )`
	const downloadWithExecutable = `    ctx.download(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        executable = True,
        output = binary,
    )`

	tests := []struct {
		name           string
		binaryPin      bool
		fetch          string
		wantExecutable bool
	}{
		{
			name:           "non-binary pin without executable passes",
			binaryPin:      false,
			fetch:          downloadWithoutExecutable,
			wantExecutable: false,
		},
		{
			name:           "binary pin without executable fails",
			binaryPin:      true,
			fetch:          downloadWithoutExecutable,
			wantExecutable: true,
		},
		{
			name:           "binary pin with executable passes",
			binaryPin:      true,
			fetch:          downloadWithExecutable,
			wantExecutable: false,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			dir := t.TempDir()
			pin := pinObject()
			if test.binaryPin {
				pin["binary"] = "starlark"
			}
			pinPath := filepath.Join(dir, "pin.json")
			extensionPath := filepath.Join(dir, "test-module-extension.bzl")
			projectPath := filepath.Join(dir, "BUILD.bazel")

			files := map[string]string{
				pinPath:       string(pinBytes(pin)),
				extensionPath: extensionSource(test.fetch, ""),
				projectPath:   `exports_files(["pin.json", "test-module-extension.bzl"])`,
			}
			for path, content := range files {
				if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
					t.Fatalf("write %s: %v", path, err)
				}
			}

			violations := verify([]string{pinPath, projectPath, extensionPath})
			got := hasAny(violations, []string{"must pass executable = True"})
			switch {
			case test.wantExecutable && got == "":
				t.Fatalf("expected an executable violation, got %v", violations)
			case !test.wantExecutable && got != "":
				t.Fatalf("unexpected executable violation %q; all: %v", got, violations)
			case !test.wantExecutable && len(violations) != 0:
				t.Fatalf("expected no violations, got %v", violations)
			}
		})
	}
}

const syntaxBuildInstall = `    ctx.file("syntax/BUILD.bazel", _render_syntax_build_file())`

const validSyntaxRenderer = `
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
`

func syntaxExtension(renderer string) string {
	return syntaxExtensionWithInstall(renderer, syntaxBuildInstall)
}

func syntaxExtensionWithInstall(renderer, install string) string {
	src := strings.ReplaceAll(baseExtension, "__EXTRA__", renderer)
	src = strings.ReplaceAll(src, "__SYNTAX__", install)
	return strings.ReplaceAll(src, "__IMPL__", archiveFetch)
}

const syntaxSrcsBlock = `    srcs = glob(
        ["*.go"],
        exclude = ["*_test.go"],
    ),`

func TestCheckExtensionGeneratedBuilds(t *testing.T) {
	missingLibrary := strings.Replace(validSyntaxRenderer,
		`go_library(
    name = "syntax",
    srcs = glob(
        ["*.go"],
        exclude = ["*_test.go"],
    ),
    importpath = "go.starlark.net/syntax",
    visibility = ["//visibility:public"],
)`,
		`package(default_visibility = ["//visibility:public"])`, 1)
	nonLiteralImportpath := strings.Replace(validSyntaxRenderer,
		`importpath = "go.starlark.net/syntax"`, `importpath = some_var`, 1)
	noTestExclude := strings.Replace(validSyntaxRenderer,
		`        exclude = ["*_test.go"],
`, "", 1)
	differentLiteralImportpath := strings.Replace(validSyntaxRenderer,
		`importpath = "go.starlark.net/syntax"`, `importpath = "totally.wrong/syntax"`, 1)

	// F1-R1: non-literal BUILD path handling.
	concatenatedBuildInstall := `    ctx.file("syntax" + "/BUILD.bazel", _render_syntax_build_file())`
	opaqueBuildInstall := `    subdir = "syntax"
    ctx.file(subdir + "/BUILD.bazel", _render_syntax_build_file())`

	// F1-R2: nested subdir BUILD install.
	nestedBuildInstall := `    if True:
        ctx.file("syntax/BUILD.bazel", _render_syntax_build_file())`

	// F1-R3: non-literal srcs.
	nonLiteralSrcs := strings.Replace(validSyntaxRenderer, syntaxSrcsBlock, `    srcs = some_var,`, 1)
	literalListSrcs := strings.Replace(validSyntaxRenderer, syntaxSrcsBlock, `    srcs = ["syntax.go"],`, 1)

	// F1-R4: visibility must be structural, not textual.
	commentVisibility := validSyntaxRenderer
	commentVisibility = strings.Replace(commentVisibility,
		`package(default_visibility = ["//visibility:public"])`,
		`# //visibility:public
package(default_visibility = ["//visibility:private"])`, 1)
	commentVisibility = strings.Replace(commentVisibility,
		`    visibility = ["//visibility:public"],
`, "", 1)
	unrelatedVisibility := strings.Replace(validSyntaxRenderer,
		`    visibility = ["//visibility:public"],`,
		`    bazel_compatible_with = ["//visibility:public"],`, 1)
	unrelatedVisibility = strings.Replace(unrelatedVisibility,
		`package(default_visibility = ["//visibility:public"])`,
		`package(default_visibility = ["//visibility:private"])`, 1)
	packageDefaultVisibility := strings.Replace(validSyntaxRenderer,
		`    visibility = ["//visibility:public"],
`, "", 1)
	ruleVisibility := strings.Replace(validSyntaxRenderer,
		`package(default_visibility = ["//visibility:public"])`,
		`package(default_visibility = ["//visibility:private"])`, 1)

	// F1-R5: subdir ctx.template.
	subdirTemplateInstall := `    ctx.template("syntax/BUILD.bazel", "x")`

	// F1-R7: test-exclusion matching against concrete candidates.
	coarseExcludeSrcs := strings.Replace(validSyntaxRenderer, syntaxSrcsBlock, `    srcs = glob(
        ["**/*.go"],
        exclude = ["*_test.go"],
    ),`, 1)
	singleFileExcludeSrcs := strings.Replace(validSyntaxRenderer, syntaxSrcsBlock, `    srcs = glob(
        ["*.go"],
        exclude = ["foo_test.go"],
    ),`, 1)
	nestedExcludeSrcs := strings.Replace(validSyntaxRenderer, syntaxSrcsBlock, `    srcs = glob(
        ["**/*.go"],
        exclude = ["**/*_test.go"],
    ),`, 1)

	// F1-R8: a comment containing a comma must not corrupt named args.
	commentArgs := strings.Replace(validSyntaxRenderer,
		`    name = "syntax",`,
		`    name = "syntax",  # library name, canonical`, 1)

	tests := []struct {
		name   string
		src    string
		want   []string
		reject []string
	}{
		{
			name: "valid subdir go_library accepted",
			src:  syntaxExtension(validSyntaxRenderer),
			reject: []string{
				"must define a go_library",
				"literal, non-empty importpath",
				"srcs glob must exclude *_test.go",
			},
		},
		{
			name: "subdir BUILD missing go_library rejected",
			src:  syntaxExtension(missingLibrary),
			want: []string{`generated BUILD "syntax/BUILD.bazel" must define a go_library(...)`},
		},
		{
			name: "subdir importpath non-literal rejected",
			src:  syntaxExtension(nonLiteralImportpath),
			want: []string{"literal, non-empty importpath"},
		},
		{
			name: "subdir srcs glob without test exclude rejected",
			src:  syntaxExtension(noTestExclude),
			want: []string{"srcs glob must exclude *_test.go"},
		},
		{
			name: "different literal importpath accepted",
			src:  syntaxExtension(differentLiteralImportpath),
			reject: []string{
				"literal, non-empty importpath",
				"must define a go_library",
			},
		},
		{
			name: "root-only extension still accepted",
			src:  extensionSource(archiveFetch, ""),
			reject: []string{
				"must define a go_library",
				"generated BUILD",
			},
		},
		{
			name: "F1-R1 literal concatenation BUILD path accepted",
			src:  syntaxExtensionWithInstall(validSyntaxRenderer, concatenatedBuildInstall),
			reject: []string{
				"static literals",
				"must define a go_library",
				"srcs glob must exclude *_test.go",
			},
		},
		{
			name: "F1-R1 opaque BUILD path rejected",
			src:  syntaxExtensionWithInstall(validSyntaxRenderer, opaqueBuildInstall),
			want: []string{"generated BUILD paths must be static literals"},
		},
		{
			name: "F1-R2 nested subdir BUILD is validated",
			src:  syntaxExtensionWithInstall(missingLibrary, nestedBuildInstall),
			want: []string{`generated BUILD "syntax/BUILD.bazel" must define a go_library(...)`},
		},
		{
			name: "F1-R3 non-literal srcs rejected",
			src:  syntaxExtension(nonLiteralSrcs),
			want: []string{"go_library srcs must be a literal list or glob(...)"},
		},
		{
			name: "F1-R3 literal list srcs accepted",
			src:  syntaxExtension(literalListSrcs),
			reject: []string{
				"srcs must be a literal list or glob",
				"srcs must not include _test.go files",
			},
		},
		{
			name: "F1-R3 glob srcs accepted",
			src:  syntaxExtension(validSyntaxRenderer),
			reject: []string{
				"srcs must be a literal list or glob",
				"srcs glob must exclude *_test.go",
			},
		},
		{
			name: "F1-R4 comment-only visibility rejected",
			src:  syntaxExtension(commentVisibility),
			want: []string{"must expose the dependency with //visibility:public"},
		},
		{
			name: "F1-R4 unrelated attribute visibility rejected",
			src:  syntaxExtension(unrelatedVisibility),
			want: []string{"must expose the dependency with //visibility:public"},
		},
		{
			name:   "F1-R4 package default visibility accepted",
			src:    syntaxExtension(packageDefaultVisibility),
			reject: []string{"must expose the dependency with //visibility:public"},
		},
		{
			name:   "F1-R4 rule-level visibility accepted",
			src:    syntaxExtension(ruleVisibility),
			reject: []string{"must expose the dependency with //visibility:public"},
		},
		{
			name: "F1-R5 subdir ctx.template rejected",
			src:  syntaxExtensionWithInstall(validSyntaxRenderer, subdirTemplateInstall),
			want: []string{"must not write BUILD.bazel with ctx.template(...)"},
		},
		{
			name: "F1-R7 broad include with narrow exclude rejected",
			src:  syntaxExtension(coarseExcludeSrcs),
			want: []string{"srcs glob must exclude *_test.go"},
		},
		{
			name: "F1-R7 single-file exclude rejected",
			src:  syntaxExtension(singleFileExcludeSrcs),
			want: []string{"srcs glob must exclude *_test.go"},
		},
		{
			name:   "F1-R7 top-level glob with *_test.go exclude accepted",
			src:    syntaxExtension(validSyntaxRenderer),
			reject: []string{"srcs glob must exclude *_test.go"},
		},
		{
			name:   "F1-R7 nested glob with nested test exclude accepted",
			src:    syntaxExtension(nestedExcludeSrcs),
			reject: []string{"srcs glob must exclude *_test.go"},
		},
		{
			name: "F1-R8 comment with comma does not corrupt args",
			src:  syntaxExtension(commentArgs),
			reject: []string{
				`must set name = "..."`,
				"must set a srcs attribute",
				"srcs must be a literal list or glob",
			},
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			violations := checkExtension("third_party/test/test-module-extension.bzl", []byte(test.src), "pin.json", true, false)
			for _, want := range test.want {
				if hasAny(violations, []string{want}) == "" {
					t.Errorf("expected a violation containing %q, got %v", want, violations)
				}
			}
			if got := hasAny(violations, test.reject); got != "" {
				t.Errorf("unexpected violation %q; all violations: %v", got, violations)
			}
		})
	}
}

// extensionWithRootBuild replaces the root BUILD renderer body and the root
// ctx.file install so tests can exercise native_binary detection on arbitrary
// generated BUILD text.
func extensionWithRootBuild(template, install string) string {
	src := extensionSource(archiveFetch, "")
	start := strings.Index(src, "def _render_build_file(binary):")
	if start < 0 {
		panic("base extension renderer not found")
	}
	end := strings.Index(src[start:], "\ndef _test_archive_impl")
	if end < 0 {
		panic("base extension implementation not found")
	}
	renderer := "def _render_build_file(binary):\n    return \"\"\"" + template + "\"\"\"\n"
	src = src[:start] + renderer + src[start+end+1:]
	return strings.Replace(src, `    ctx.file("BUILD.bazel", _render_build_file(binary))`, install, 1)
}

func TestCheckExtensionNativeBinaryDetection(t *testing.T) {
	tests := []struct {
		name     string
		template string
		install  string
		want     []string
		reject   []string
	}{
		{
			name: "native_binary text in a string does not require binary argument",
			template: `package(default_visibility = ["//visibility:public"])
note = "native_binary("
`,
			install: `    ctx.file("BUILD.bazel", _render_build_file())`,
			reject:  []string{"must install the generated BUILD"},
		},
		{
			name: "native_binary text in a comment does not require binary argument",
			template: `package(default_visibility = ["//visibility:public"])
# native_binary(
`,
			install: `    ctx.file("BUILD.bazel", _render_build_file())`,
			reject:  []string{"must install the generated BUILD"},
		},
		{
			name: "whitespace before native_binary paren requires binary argument",
			template: `package(default_visibility = ["//visibility:public"])
native_binary (
    name = "tool",
    src = "%s",
    out = "%s",
)
`,
			install: `    ctx.file("BUILD.bazel", _render_build_file())`,
			want:    []string{`must install the generated BUILD with ctx.file("BUILD.bazel", _render_build_file(binary))`},
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			src := extensionWithRootBuild(test.template, test.install)
			violations := checkExtension("third_party/test/test-module-extension.bzl", []byte(src), "pin.json", true, false)
			for _, want := range test.want {
				if hasAny(violations, []string{want}) == "" {
					t.Errorf("expected a violation containing %q, got %v", want, violations)
				}
			}
			if got := hasAny(violations, test.reject); got != "" {
				t.Errorf("unexpected violation %q; all violations: %v", got, violations)
			}
		})
	}
}

// TestCheckExtensionDeclarationsIgnoreCommentsAndStrings proves that the
// required module_extension/repository_rule declarations are detected via the
// AST, so mention only inside a comment or string literal does not satisfy them.
func TestCheckExtensionDeclarationsIgnoreCommentsAndStrings(t *testing.T) {
	src := `"""Test module extension."""

_PIN = Label("//third_party/test:pin.json")

# module_extension(implementation = _test_impl)
_NOTE = "repository_rule(implementation = _test_archive_impl)"

def _render_build_file(binary):
    return """package(default_visibility = ["//visibility:public"])

native_binary(
    name = "tool",
    src = "%s",
    out = "%s",
)
""" % (binary, binary)

def _test_archive_impl(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))
    binary = pin.get("binary", pin["name"])
    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["name"],
    )
    ctx.file("BUILD.bazel", _render_build_file(binary))
`
	violations := checkExtension("third_party/test/test-module-extension.bzl", []byte(src), "pin.json", true, false)
	if got := hasAny(violations, []string{"missing module_extension(...) call"}); got == "" {
		t.Errorf("comment/string module_extension satisfied requirement; all: %v", violations)
	}
	if got := hasAny(violations, []string{"missing repository_rule(...) declaration"}); got == "" {
		t.Errorf("comment/string repository_rule satisfied requirement; all: %v", violations)
	}
}

// TestCheckExtensionMultiParamRenderer proves the static evaluator accepts a
// renderer that takes more than one parameter, provided every %s argument names
// one of those parameters. The cpython extension uses this form
// (_render_build_file(binary, lib_dir)).
func TestCheckExtensionMultiParamRenderer(t *testing.T) {
	const multiParam = `"""Test module extension."""

_PIN = Label("//third_party/test:pin.json")

def _render_build_file(binary, lib_dir):
    return """package(default_visibility = ["//visibility:public"])

filegroup(
    name = "interpreter",
    srcs = ["bin/%s"],
)

filegroup(
    name = "runtime",
    srcs = ["%s/**", "bin/%s"],
)
""" % (binary, lib_dir, binary)

def _test_archive_impl(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))
    binary = pin.get("binary", pin["name"])
    lib_dir = "lib"
    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["name"],
    )
    ctx.file("BUILD.bazel", _render_build_file(binary = binary, lib_dir = lib_dir))

_test_archive = repository_rule(
    implementation = _test_archive_impl,
    attrs = {
        "pin": attr.label(default = _PIN, allow_single_file = True),
    },
)

def _test_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _test_archive(name = tag.name, pin = tag.pin)

test = module_extension(
    implementation = _test_impl,
    tag_classes = {
        "archive": tag_class(attrs = {"name": attr.string(mandatory = True)}),
    },
)
`
	violations := checkExtension("third_party/test/test-module-extension.bzl", []byte(multiParam), "pin.json", true, false)
	if got := hasAny(violations, []string{"cannot statically evaluate"}); got != "" {
		t.Errorf("multi-parameter renderer was rejected: %q; all: %v", got, violations)
	}
}

// TestCheckExtensionRenderArgMustBeParam rejects a formatting argument that is
// not among the renderer's parameters, so multi-parameter support does not let
// arbitrary expressions through.
func TestCheckExtensionRenderArgMustBeParam(t *testing.T) {
	const badArg = `"""Test module extension."""

_PIN = Label("//third_party/test:pin.json")

def _render_build_file(binary, lib_dir):
    return """package(default_visibility = ["//visibility:public"])

filegroup(
    name = "interpreter",
    srcs = ["bin/%s"],
)
""" % (mystery)

def _test_archive_impl(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))
    binary = pin.get("binary", pin["name"])
    lib_dir = "lib"
    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["name"],
    )
    ctx.file("BUILD.bazel", _render_build_file(binary = binary, lib_dir = lib_dir))

_test_archive = repository_rule(
    implementation = _test_archive_impl,
    attrs = {
        "pin": attr.label(default = _PIN, allow_single_file = True),
    },
)

def _test_impl(module_ctx):
    for mod in module_ctx.modules:
        for tag in mod.tags.archive:
            _test_archive(name = tag.name, pin = tag.pin)

test = module_extension(
    implementation = _test_impl,
    tag_classes = {
        "archive": tag_class(attrs = {"name": attr.string(mandatory = True)}),
    },
)
`
	violations := checkExtension("third_party/test/test-module-extension.bzl", []byte(badArg), "pin.json", true, false)
	if got := hasAny(violations, []string{"cannot statically evaluate"}); got == "" {
		t.Errorf("renderer with a non-parameter argument was accepted; all: %v", violations)
	}
}

func pinObject() map[string]interface{} {
	return map[string]interface{}{
		"name":          "starlark-go",
		"version":       "d911e04ae5514dc526e6f45db140f55134d9de14",
		"upstream":      "https://example.com/starlark-go.tar.gz",
		"sha256":        strings.Repeat("a", 64),
		"owner_repo":    "google/starlark-go",
		"asset":         "starlark-go.tar.gz",
		"binary_sha256": strings.Repeat("b", 64),
		"strip_prefix":  "starlark-go",
	}
}

func pinBytes(fields map[string]interface{}) []byte {
	data, err := json.Marshal(fields)
	if err != nil {
		panic(err)
	}
	return data
}

func TestCheckPin(t *testing.T) {
	tests := []struct {
		name   string
		fields map[string]interface{}
		want   []string
		reject []string
	}{
		{
			name: "source only without binary_sha256 accepted",
			fields: func() map[string]interface{} {
				pin := pinObject()
				delete(pin, "binary_sha256")
				pin["source_only"] = true
				return pin
			}(),
			reject: []string{"binary_sha256", "source_only"},
		},
		{
			name: "source only with valid binary_sha256 accepted",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["source_only"] = true
				return pin
			}(),
			reject: []string{"binary_sha256", "source_only"},
		},
		{
			name: "source only with malformed binary_sha256 rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["source_only"] = true
				pin["binary_sha256"] = "not-a-hash"
				return pin
			}(),
			want: []string{"binary_sha256 \"not-a-hash\" must be 64 lowercase hexadecimal characters"},
		},
		{
			name: "source only with binary rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				delete(pin, "binary_sha256")
				pin["source_only"] = true
				pin["binary"] = "starlark"
				return pin
			}(),
			want: []string{`source-only pin must not set field "binary"`},
		},
		{
			name: "source only absent without binary_sha256 rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				delete(pin, "binary_sha256")
				return pin
			}(),
			want: []string{`missing required field "binary_sha256"`},
		},
		{
			name: "source only non-bool rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["source_only"] = "yes"
				return pin
			}(),
			want: []string{`field "source_only" must be a boolean`},
		},
		{
			name: "asset mismatch rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["asset"] = "wrong-name.tar.gz"
				return pin
			}(),
			want: []string{`asset "wrong-name.tar.gz" does not match upstream basename "starlark-go.tar.gz"`},
		},
		{
			name: "strip_prefix parent traversal rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["strip_prefix"] = "../evil"
				return pin
			}(),
			want: []string{`strip_prefix "../evil" must not contain '..'`},
		},
		{
			name: "strip_prefix absolute rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["strip_prefix"] = "/absolute"
				return pin
			}(),
			want: []string{"must be a relative POSIX path"},
		},
		{
			name: "strip_prefix backslash rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["strip_prefix"] = `dir\sub`
				return pin
			}(),
			want: []string{"must be a relative POSIX path"},
		},
		{
			name: "source only missing strip_prefix rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				delete(pin, "strip_prefix")
				pin["source_only"] = true
				return pin
			}(),
			want: []string{"source-only pin must set a non-empty strip_prefix"},
		},
		{
			name: "source only empty strip_prefix rejected",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["strip_prefix"] = ""
				pin["source_only"] = true
				return pin
			}(),
			want: []string{"source-only pin must set a non-empty strip_prefix"},
		},
		{
			name: "non-source-only absent strip_prefix accepted",
			fields: func() map[string]interface{} {
				pin := pinObject()
				delete(pin, "strip_prefix")
				return pin
			}(),
			reject: []string{"strip_prefix"},
		},
		{
			name: "non-source-only empty strip_prefix accepted",
			fields: func() map[string]interface{} {
				pin := pinObject()
				pin["strip_prefix"] = ""
				return pin
			}(),
			reject: []string{"strip_prefix"},
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			violations := checkPin("third_party/test/pin.json", pinBytes(test.fields))
			for _, want := range test.want {
				if hasAny(violations, []string{want}) == "" {
					t.Errorf("expected a violation containing %q, got %v", want, violations)
				}
			}
			if got := hasAny(violations, test.reject); got != "" {
				t.Errorf("unexpected violation %q; all violations: %v", got, violations)
			}
		})
	}
}

// TestCheckPinAcceptedRepositoryPins pins the exact shapes of the five
// repository pins. The live files are exercised by
// //third_party:third_party_verification; these in-package cases keep the
// accepted-pin contract visible beside checkPin.
func TestCheckPinAcceptedRepositoryPins(t *testing.T) {
	pins := map[string]string{
		"deepseek-harness": `{
  "name": "deepseek-harness",
  "version": "0.2.3-alpha.3",
  "upstream": "https://files.pythonhosted.org/packages/89/b5/1db551ffead3e52557b4911a3005ff50f57e95dd6b8f6408ea4360742ff3/deepseek_harness_runtime_bin-0.2.3a3-py3-none-manylinux_2_28_aarch64.whl",
  "sha256": "93614ef2c0cf26cf812e98538739f6703cb96e45071508d39fbc26dbf99a9a97",
  "owner_repo": "deepseek-ai/deepseek-harness",
  "asset": "deepseek_harness_runtime_bin-0.2.3a3-py3-none-manylinux_2_28_aarch64.whl",
  "binary": "deepseek-harness-sdk-runtime-linux-arm64",
  "binary_sha256": "4cc34ecb2815e9dfcff4ae8ef93eaf06cb758e2b80329dd3c49b13d125589d6e",
  "strip_prefix": "deepseek_harness_runtime/runtime"
}`,
		"nativelink": `{
  "name": "nativelink",
  "version": "1.9.3",
  "upstream": "https://github.com/TraceMachina/nativelink/releases/download/v1.9.3/nativelink-1.9.3-aarch64-unknown-linux-musl.tar.gz",
  "sha256": "ca830e18307565f9818d76ae26c1da3bcfc9de7cd9660975055d456cb269eda5",
  "owner_repo": "TraceMachina/nativelink",
  "asset": "nativelink-1.9.3-aarch64-unknown-linux-musl.tar.gz",
  "binary": "nativelink",
  "binary_sha256": "ab0042a2e51ec468666426d3562f9609ddc43c997c9a5fe8ad4cf5e2e2ab4f09",
  "strip_prefix": ""
}`,
		"opencode": `{
  "name": "opencode",
  "version": "2.4.5",
  "upstream": "https://github.com/anomalyco/opencode/releases/download/v2.4.5/opencode-linux-arm64.tar.gz",
  "sha256": "d9728b00903624972871c9c19d5c66a1851f8499d532c93666acf5a465454a5e",
  "owner_repo": "anomalyco/opencode",
  "asset": "opencode-linux-arm64.tar.gz",
  "binary": "opencode",
  "binary_sha256": "13b0607f3bf1f062866a84e657d8654e82c534c3e0c45cb39e5f72858e607a4e",
  "strip_prefix": ""
}`,
		"template": `{
  "name": "template",
  "version": "0.0.0",
  "upstream": "https://example.com/template-0.0.0.tar.gz",
  "sha256": "0000000000000000000000000000000000000000000000000000000000000000",
  "owner_repo": "example/template",
  "asset": "template-0.0.0.tar.gz",
  "binary_sha256": "0000000000000000000000000000000000000000000000000000000000000000"
}`,
		"starlark-go": `{
  "name": "starlark-go",
  "version": "d911e04ae5514dc526e6f45db140f55134d9de14",
  "upstream": "https://github.com/google/starlark-go/archive/d911e04ae5514dc526e6f45db140f55134d9de14.tar.gz",
  "sha256": "45269443108dab9957ec03f381fe2c4265b689de6df5418a690be17c97ac96ca",
  "owner_repo": "google/starlark-go",
  "asset": "d911e04ae5514dc526e6f45db140f55134d9de14.tar.gz",
  "source_only": true,
  "strip_prefix": "starlark-go-d911e04ae5514dc526e6f45db140f55134d9de14"
}`,
	}

	for name, data := range pins {
		t.Run(name, func(t *testing.T) {
			if violations := checkPin("third_party/"+name+"/pin.json", []byte(data)); len(violations) != 0 {
				t.Fatalf("expected pin to be accepted, got %v", violations)
			}
		})
	}
}

func TestCheckProjectRejectsInvalidStarlark(t *testing.T) {
	path := filepath.Join(t.TempDir(), "BUILD.bazel")
	violations := checkProject(path, []byte("exports_files([\n"), nil)
	if len(violations) != 1 {
		t.Fatalf("violations = %v, want one syntax violation", violations)
	}
	if !strings.Contains(violations[0], "invalid Starlark") {
		t.Errorf("violation = %q, want an invalid Starlark error", violations[0])
	}
}

func TestASTDottedNameExactness(t *testing.T) {
	file, err := parseStarlarkSource(`def f():
    ctx.read_file(ctx.attr.read)
    ctx.attr.read(x)
    json.decode_extra(x)
    json.decode(ctx.read(x))
`)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if got := len(findSyntaxCalls(file, "ctx.read")); got != 1 {
		t.Errorf("ctx.read calls = %d, want 1", got)
	}
	if got := len(findSyntaxCalls(file, "json.decode")); got != 1 {
		t.Errorf("json.decode calls = %d, want 1", got)
	}
	if hasSyntaxCall(file, "ctx.read_file") == false {
		t.Error("exact call ctx.read_file was not found")
	}
	if hasSyntaxCall(file, "json.decode_extra") == false {
		t.Error("exact call json.decode_extra was not found")
	}
}

func TestASTCallsIgnoreCommentsAndStrings(t *testing.T) {
	file, err := parseStarlarkSource(`# ctx.read(x); json.decode(x)
note = "ctx.read(x) json.decode(x)"
other = 'json.decode(ctx.read(x))'
`)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if hasSyntaxCall(file, "ctx.read") {
		t.Error("ctx.read inside a comment or string was detected")
	}
	if hasSyntaxCall(file, "json.decode") {
		t.Error("json.decode inside a comment or string was detected")
	}
}

func TestASTNestedCalls(t *testing.T) {
	file, err := parseStarlarkSource(`pin = json.decode(ctx.read(ctx.attr.pin))
`)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if !hasSyntaxCall(file, "json.decode") {
		t.Error("nested json.decode call was not found")
	}
	if !hasSyntaxCall(file, "ctx.read") {
		t.Error("nested ctx.read call was not found")
	}
}

func validateTemplate(template string) []string {
	var violations []string
	validateGeneratedBuild("third_party/test/test-module-extension.bzl", "BUILD.bazel", template, &violations)
	return violations
}

func TestValidateGeneratedBuildNativeBinary(t *testing.T) {
	valid := `package(default_visibility = ["//visibility:public"])
native_binary(
    name = "tool",
    src = "%s",
    out = '%s',
)
`
	if got := hasAny(validateTemplate(valid), []string{"must set src", "must set out"}); got != "" {
		t.Errorf("valid native_binary rejected: %q", got)
	}

	tests := []struct {
		name     string
		template string
		wantSrc  bool
		wantOut  bool
	}{
		{
			name: "non-literal src",
			template: `package(default_visibility = ["//visibility:public"])
native_binary(name = "tool", src = binary, out = "%s")
`,
			wantSrc: true,
		},
		{
			name: "non-literal out",
			template: `package(default_visibility = ["//visibility:public"])
native_binary(name = "tool", src = "%s", out = binary)
`,
			wantOut: true,
		},
		{
			name: "placeholders only inside a string",
			template: `package(default_visibility = ["//visibility:public"])
note = 'native_binary(src = "%s", out = "%s")'
native_binary(name = "tool", src = binary, out = binary)
`,
			wantSrc: true,
			wantOut: true,
		},
		{
			name: "two incomplete calls do not combine",
			template: `package(default_visibility = ["//visibility:public"])
native_binary(name = "a", src = "%s", out = "wrong")
native_binary(name = "b", src = "wrong", out = "%s")
`,
			wantSrc: true,
			wantOut: true,
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			violations := validateTemplate(test.template)
			if got := hasAny(violations, []string{"must set src"}); (got != "") != test.wantSrc {
				t.Errorf("src violation = %q, want %v; all: %v", got, test.wantSrc, violations)
			}
			if got := hasAny(violations, []string{"must set out"}); (got != "") != test.wantOut {
				t.Errorf("out violation = %q, want %v; all: %v", got, test.wantOut, violations)
			}
		})
	}
}

func TestValidateGeneratedBuildDuplicateNames(t *testing.T) {
	template := `package(default_visibility = ["//visibility:public"])
native_binary(name = "dup", src = "wrong", out = "%s")
native_binary(name = "dup", src = "%s", out = "wrong")
`
	violations := validateTemplate(template)
	srcLabel := hasAny(violations, []string{"must set src"})
	outLabel := hasAny(violations, []string{"must set out"})
	if srcLabel == "" || !strings.Contains(srcLabel, `"dup" (#1)`) {
		t.Errorf("first call label not positional: %q; all: %v", srcLabel, violations)
	}
	if outLabel == "" || !strings.Contains(outLabel, `"dup" (#2)`) {
		t.Errorf("second call label not positional: %q; all: %v", outLabel, violations)
	}
	if srcLabel == outLabel {
		t.Errorf("duplicate-name violations are identical: %q", srcLabel)
	}
}

func TestValidateGeneratedBuildUnresolvedTokens(t *testing.T) {
	for _, template := range []string{
		"package(default_visibility = [\"//visibility:public\"])\nname = \"{{name}}\"\n",
		"package(default_visibility = [\"//visibility:public\"])\nname = b\"{{name}}\"\n",
		"package(default_visibility = [\"//visibility:public\"])\n{{name}}\n",
	} {
		violations := validateTemplate(template)
		if hasAny(violations, []string{"unresolved {{...}} token"}) == "" {
			t.Errorf("unresolved token not reported: %v", violations)
		}
	}
	clean := `package(default_visibility = ["//visibility:public"])
name = "{not-a-token}"
`
	if got := hasAny(validateTemplate(clean), []string{"unresolved {{...}} token"}); got != "" {
		t.Errorf("false unresolved token: %q", got)
	}
}

// TestValidateGeneratedBuildParseFailureMessage checks that a {{...}} token in
// a comment cannot mask the real syntax error, while a code-level token on a
// parse failure is still reported as unresolved.
func TestValidateGeneratedBuildParseFailureMessage(t *testing.T) {
	commentToken := `package(default_visibility = ["//visibility:public"])
# {{name}}
this is not valid starlark (
`
	violations := validateTemplate(commentToken)
	if got := hasAny(violations, []string{"unresolved {{...}} token"}); got != "" {
		t.Errorf("comment token masked syntax error: %q; all: %v", got, violations)
	}
	if got := hasAny(violations, []string{"not valid Starlark"}); got == "" {
		t.Errorf("syntax error not reported; all: %v", violations)
	}

	codeToken := `package(default_visibility = ["//visibility:public"])
{{name}}
`
	violations = validateTemplate(codeToken)
	if got := hasAny(violations, []string{"unresolved {{...}} token"}); got == "" {
		t.Errorf("code-level unresolved token not reported; all: %v", violations)
	}
	if got := hasAny(violations, []string{"not valid Starlark"}); got != "" {
		t.Errorf("syntax error reported instead of unresolved token: %q", got)
	}
}

func TestTemplateIsPublic(t *testing.T) {
	tests := []struct {
		name     string
		template string
		want     bool
	}{
		{
			name:     "package default visibility",
			template: `package(default_visibility = ["//visibility:public"])`,
			want:     true,
		},
		{
			name: "go_library visibility",
			template: `go_library(
    name = "x",
    visibility = ["//visibility:public"],
)`,
			want: true,
		},
		{
			name: "native_binary visibility",
			template: `native_binary(
    name = "x",
    visibility = ["//visibility:public"],
)`,
			want: true,
		},
		{
			name:     "private package",
			template: `package(default_visibility = ["//visibility:private"])`,
			want:     false,
		},
		{
			name: "unrelated attribute",
			template: `go_library(
    name = "x",
    bazel_compatible_with = ["//visibility:public"],
)`,
			want: false,
		},
		{
			name: "comment only",
			template: `# //visibility:public
package(default_visibility = ["//visibility:private"])`,
			want: false,
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			file, err := parseStarlarkSource(test.template)
			if err != nil {
				t.Fatalf("parse: %v", err)
			}
			if got := templateIsPublic(file); got != test.want {
				t.Errorf("templateIsPublic() = %v, want %v", got, test.want)
			}
		})
	}
}

func TestValidateGoLibraryAST(t *testing.T) {
	valid := `go_library(
    name = "syntax",
    srcs = glob(["*.go"], exclude = ["*_test.go"]),
    importpath = "go.starlark.net/syntax",
)`
	if got := hasAny(validateTemplate(valid), []string{"go_library"}); got != "" {
		t.Errorf("valid go_library rejected: %q", got)
	}

	nonLiteralName := strings.Replace(valid, `name = "syntax"`, `name = some_name`, 1)
	if got := hasAny(validateTemplate(nonLiteralName), []string{`must set name = "..."`}); got == "" {
		t.Error("non-literal name was accepted")
	}

	nonLiteralImport := strings.Replace(valid, `importpath = "go.starlark.net/syntax"`, `importpath = some_var`, 1)
	if got := hasAny(validateTemplate(nonLiteralImport), []string{"literal, non-empty importpath"}); got == "" {
		t.Error("non-literal importpath was accepted")
	}

	nonLiteralSrcs := strings.Replace(valid, `srcs = glob(["*.go"], exclude = ["*_test.go"])`, `srcs = some_var`, 1)
	if got := hasAny(validateTemplate(nonLiteralSrcs), []string{"srcs must be a literal list or glob"}); got == "" {
		t.Error("non-literal srcs was accepted")
	}

	testList := strings.Replace(valid, `srcs = glob(["*.go"], exclude = ["*_test.go"])`, `srcs = ["foo_test.go"]`, 1)
	if got := hasAny(validateTemplate(testList), []string{"srcs must not include _test.go files"}); got == "" {
		t.Error("literal test file srcs was accepted")
	}

	missingGlobExclude := strings.Replace(valid, `srcs = glob(["*.go"], exclude = ["*_test.go"])`, `srcs = glob(["*.go"])`, 1)
	if got := hasAny(validateTemplate(missingGlobExclude), []string{"srcs glob must exclude *_test.go"}); got == "" {
		t.Error("glob without test exclude was accepted")
	}

	positionalGlobExclude := strings.Replace(valid, `srcs = glob(["*.go"], exclude = ["*_test.go"])`, `srcs = glob(["*.go"], ["*_test.go"])`, 1)
	if got := hasAny(validateTemplate(positionalGlobExclude), []string{"srcs glob must exclude *_test.go"}); got != "" {
		t.Errorf("positional glob exclude was not honored: %q", got)
	}

	extraPositionalGlobArg := strings.Replace(valid, `srcs = glob(["*.go"], exclude = ["*_test.go"])`, `srcs = glob(["*.go"], ["*_test.go"], ["ignored"])`, 1)
	if got := hasAny(validateTemplate(extraPositionalGlobArg), []string{"srcs glob must exclude *_test.go", "srcs must be a literal list or glob"}); got != "" {
		t.Errorf("extra positional glob argument changed include/exclude handling: %q", got)
	}
}

func vendoredPinObject() map[string]interface{} {
	return map[string]interface{}{
		"name":         "opencode-magic-context",
		"version":      "0.49.125",
		"upstream":     "https://registry.npmjs.org/@cortexkit/opencode-magic-context/-/opencode-magic-context-0.49.125.tgz",
		"sha256":       strings.Repeat("a", 64),
		"owner_repo":   "cortexkit/magic-context",
		"asset":        "opencode-magic-context-0.49.125.tgz",
		"source_only":  true,
		"strip_prefix": "package",
		"shipping": map[string]interface{}{
			"lane":            "dist/v2",
			"server_entry":    "dist/v2/server.js",
			"remove_paths":    []interface{}{"index.js", "tui.js", "src"},
			"remove_suffixes": []interface{}{".d.ts", ".d.ts.map"},
			"package": map[string]interface{}{
				"main": "dist/v2/server.js",
				"exports": map[string]interface{}{
					".": map[string]interface{}{"import": "./dist/v2/server.js"},
				},
				"oc_plugin":     []interface{}{"server"},
				"remove_fields": []interface{}{"types"},
				"files":         []interface{}{"dist/v2", "README.md"},
			},
		},
		"runtime_packages": []interface{}{
			map[string]interface{}{
				"name":   "zod",
				"url":    "https://registry.npmjs.org/zod/-/zod-4.1.8.tgz",
				"sha256": strings.Repeat("c", 64),
				"dest":   "node_modules/zod",
				"mode":   "full",
			},
		},
		"patches": []interface{}{
			map[string]interface{}{
				"id":      "P1",
				"target":  "dist/v2/node.js",
				"find":    "old-p1",
				"replace": "new-p1",
			},
			map[string]interface{}{
				"id":      "P2",
				"target":  "dist/v2/node.js",
				"find":    "old-p2",
				"replace": "new-p2",
			},
			map[string]interface{}{
				"id":      "P3",
				"target":  "dist/v2/node.js",
				"find":    "old-p3",
				"replace": "new-p3",
			},
		},
	}
}

func TestCheckVendoredPin(t *testing.T) {
	valid := vendoredPinObject()
	if violations := checkPin("pin.json", pinBytes(valid)); len(violations) != 0 {
		t.Fatalf("valid vendored pin rejected: %v", violations)
	}

	cases := []struct {
		name   string
		mutate func(map[string]interface{})
		want   string
	}{
		{
			name:   "missing runtime_packages",
			mutate: func(p map[string]interface{}) { delete(p, "runtime_packages") },
			want:   `missing required field "runtime_packages"`,
		},
		{
			name: "missing required patch id",
			mutate: func(p map[string]interface{}) {
				p["patches"] = []interface{}{p["patches"].([]interface{})[0]}
			},
			want: "patches must include P2",
		},
		{
			name:   "unknown patch id",
			mutate: func(p map[string]interface{}) { p["patches"].([]interface{})[0].(map[string]interface{})["id"] = "P9" },
			want:   `must be P1, P2, or P3`,
		},
		{
			name: "no dist/v2 coverage",
			mutate: func(p map[string]interface{}) {
				for _, item := range p["patches"].([]interface{}) {
					item.(map[string]interface{})["target"] = "dist/node.js"
				}
			},
			want: "patches must cover the dist/v2 tree",
		},
		{
			name: "v1 patch target rejected",
			mutate: func(p map[string]interface{}) {
				p["patches"].([]interface{})[0].(map[string]interface{})["target"] = "dist/node.js"
			},
			want: "must be under the shipped lane \"dist/v2\" (no v1 dist/ targets)",
		},
		{
			name:   "shipping lane must be v2",
			mutate: func(p map[string]interface{}) { p["shipping"].(map[string]interface{})["lane"] = "dist" },
			want:   `shipping.lane "dist" must be "dist/v2"`,
		},
		{
			name: "server entry must be v2 server",
			mutate: func(p map[string]interface{}) {
				p["shipping"].(map[string]interface{})["server_entry"] = "dist/v2/index.js"
			},
			want: `shipping.server_entry "dist/v2/index.js" must be "dist/v2/server.js"`,
		},
		{
			name: "tui export rejected",
			mutate: func(p map[string]interface{}) {
				exports := p["shipping"].(map[string]interface{})["package"].(map[string]interface{})["exports"].(map[string]interface{})
				exports["./tui"] = map[string]interface{}{"import": "./src/tui/entry.mjs"}
			},
			want: "shipping.package.exports must expose only",
		},
		{
			name: "tui oc-plugin member rejected",
			mutate: func(p map[string]interface{}) {
				pkg := p["shipping"].(map[string]interface{})["package"].(map[string]interface{})
				pkg["oc_plugin"] = []interface{}{"server", "tui"}
			},
			want: `shipping.package.oc_plugin must be exactly ["server"]`,
		},
		{
			name: "missing tui.js prune",
			mutate: func(p map[string]interface{}) {
				p["shipping"].(map[string]interface{})["remove_paths"] = []interface{}{"index.js", "src"}
			},
			want: `shipping.remove_paths must include "tui.js"`,
		},
		{
			name: "missing declaration prune",
			mutate: func(p map[string]interface{}) {
				p["shipping"].(map[string]interface{})["remove_suffixes"] = []interface{}{".d.ts"}
			},
			want: `shipping.remove_suffixes must include ".d.ts.map"`,
		},
		{
			name:   "committed artifact field",
			mutate: func(p map[string]interface{}) { p["artifact"] = "artifact.tar.gz" },
			want:   "must not commit a prebuilt artifact",
		},
		{
			name: "bad runtime sha",
			mutate: func(p map[string]interface{}) {
				p["runtime_packages"].([]interface{})[0].(map[string]interface{})["sha256"] = "nope"
			},
			want: "must be 64 lowercase hexadecimal characters",
		},
		{
			name: "runtime outside node_modules",
			mutate: func(p map[string]interface{}) {
				p["runtime_packages"].([]interface{})[0].(map[string]interface{})["dest"] = "vendor/zod"
			},
			want: "must be under node_modules/",
		},
		{
			name:   "legacy bun toolchain field",
			mutate: func(p map[string]interface{}) { p["bun_toolchain"] = "//third_party/bun:bun_linux_aarch64" },
			want:   `legacy Bun-build field "bun_toolchain" must be removed`,
		},
		{
			name:   "legacy artifact kind field",
			mutate: func(p map[string]interface{}) { p["artifact_kind"] = "bun_build" },
			want:   `legacy Bun-build field "artifact_kind" must be removed`,
		},
	}
	for _, test := range cases {
		t.Run(test.name, func(t *testing.T) {
			pin := vendoredPinObject()
			test.mutate(pin)
			violations := checkPin("pin.json", pinBytes(pin))
			if got := hasAny(violations, []string{test.want}); got == "" {
				t.Fatalf("expected %q, got %v", test.want, violations)
			}
		})
	}
}

const vendoredExtension = `"""Vendored extension."""

_PIN = Label("//third_party/test:pin.json")

def _render_build_file():
    return """package(default_visibility = ["//visibility:public"])

filegroup(name = "tree", srcs = glob(["**"], exclude = ["BUILD.bazel"]))
"""

def _patch(ctx, target, old, new, label):
    content = ctx.read(target)
    if content.count(old) != 1:
        fail("expected exactly one anchor")

def _prune_to_lane(ctx, shipping):
    for child in ctx.path("dist").readdir():
        if child.basename != "v2":
            ctx.delete(child)

def _rewrite_package_json(ctx, shipping):
    ctx.file("package.json", json.encode(shipping["package"]))

def _impl(ctx):
    pin = json.decode(ctx.read(ctx.attr.pin))
    ctx.download_and_extract(
        url = pin["upstream"],
        sha256 = pin["sha256"],
        stripPrefix = pin["strip_prefix"],
    )
    _prune_to_lane(ctx, pin["shipping"])
    _rewrite_package_json(ctx, pin["shipping"])
    for patch in pin["patches"]:
        _patch(ctx, patch["target"], patch["find"], patch["replace"], patch["id"])
    for entry in pin["runtime_packages"]:
        ctx.download(
            url = entry["url"],
            sha256 = entry["sha256"],
            output = entry["dest"] + ".tgz",
        )
    ctx.file("BUILD.bazel", _render_build_file())

_archive = repository_rule(implementation = _impl)

def _extension(module_ctx):
    pass

test = module_extension(implementation = _extension)
`

func TestCheckVendoredExtension(t *testing.T) {
	if violations := checkExtension("test-module-extension.bzl", []byte(vendoredExtension), "pin.json", false, true); len(violations) != 0 {
		t.Fatalf("valid vendored extension rejected: %v", violations)
	}

	noRuntimeLoop := strings.Replace(vendoredExtension, `for entry in pin["runtime_packages"]:`, "for entry in [1]:", 1)
	if got := hasAny(checkExtension("e.bzl", []byte(noRuntimeLoop), "pin.json", false, true), []string{"pin-derived runtime_packages"}); got == "" {
		t.Error("extension without a pin-derived runtime loop was accepted")
	}

	noPatchLoop := strings.Replace(vendoredExtension, `for patch in pin["patches"]:`, "for patch in [1]:", 1)
	if got := hasAny(checkExtension("e.bzl", []byte(noPatchLoop), "pin.json", false, true), []string{"pin-derived patches"}); got == "" {
		t.Error("extension without a pin-derived patch loop was accepted")
	}

	noAssertion := strings.Replace(vendoredExtension, "content.count(old) != 1", "False", 1)
	if got := hasAny(checkExtension("e.bzl", []byte(noAssertion), "pin.json", false, true), []string{"assert each patch anchor matches exactly once"}); got == "" {
		t.Error("extension without an exactly-once patch assertion was accepted")
	}

	unpinnedRuntime := strings.Replace(vendoredExtension, `sha256 = entry["sha256"]`, `sha256 = "deadbeef"`, 1)
	if got := hasAny(checkExtension("e.bzl", []byte(unpinnedRuntime), "pin.json", false, true), []string{"must take sha256 from the pin or a pin-derived package loop"}); got == "" {
		t.Error("runtime download with a literal sha256 was accepted")
	}

	withBun := vendoredExtension + "\n_BUN = \"//third_party/bun:bun_linux_aarch64\"\n"
	if got := hasAny(checkExtension("e.bzl", []byte(withBun), "pin.json", false, true), []string{"must not reference the removed Bun build path"}); got == "" {
		t.Error("extension referencing the removed Bun path was accepted")
	}
}

func TestCheckVendoredProject(t *testing.T) {
	valid := `exports_files(["pin.json", "test-module-extension.bzl"])

filegroup(
    name = "plugin",
    srcs = ["@opencode_magic_context//:tree"],
    visibility = ["//visibility:public"],
)`
	if violations := checkVendoredProject("BUILD.bazel", valid); len(violations) != 0 {
		t.Fatalf("valid vendored project rejected: %v", violations)
	}
	if got := hasAny(checkVendoredProject("BUILD.bazel", valid+"\nload(\"//third_party/bun:bun_build.bzl\", \"bun_build\")"), []string{"must not reference the removed bun_build rule"}); got == "" {
		t.Error("project referencing bun_build was accepted")
	}
	if got := hasAny(checkVendoredProject("BUILD.bazel", valid+"\n# //third_party/bun"), []string{"must not reference the removed third_party/bun toolchain"}); got == "" {
		t.Error("project referencing third_party/bun was accepted")
	}
}

func TestVerifyVendoredIntegration(t *testing.T) {
	dir := t.TempDir()
	pinPath := filepath.Join(dir, "pin.json")
	extensionPath := filepath.Join(dir, "test-module-extension.bzl")
	projectPath := filepath.Join(dir, "BUILD.bazel")

	project := `exports_files(["pin.json", "test-module-extension.bzl"])

filegroup(
    name = "plugin",
    srcs = ["@opencode_magic_context//:tree"],
    visibility = ["//visibility:public"],
)`
	files := map[string]string{
		pinPath:       string(pinBytes(vendoredPinObject())),
		extensionPath: vendoredExtension,
		projectPath:   project,
	}
	for path, content := range files {
		if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
			t.Fatalf("write %s: %v", path, err)
		}
	}
	if violations := verify([]string{pinPath, projectPath, extensionPath}); len(violations) != 0 {
		t.Fatalf("valid vendored integration rejected: %v", violations)
	}
}
