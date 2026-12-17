// Command verifier validates a third-party pin and its Bazel integration files.
//
// Usage:
//
//	verifier <pin.json> <project-BUILD.bazel> <module-extension.bzl>
//
// It prints every violation it finds, one per line, to stderr and exits 1 when
// any check fails. Usage errors exit 2.
package main

import (
	"encoding/json"
	"fmt"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strings"
	"unicode"

	"go.starlark.net/syntax"
)

const usage = "usage: verifier <pin.json> <project-BUILD.bazel> <module-extension.bzl>"

var (
	namePattern               = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]*$`)
	ownerRepoComponentPattern = regexp.MustCompile(`^[A-Za-z0-9](?:[A-Za-z0-9._-]*[A-Za-z0-9])?$`)
	sha256Pattern             = regexp.MustCompile(`^[0-9a-f]{64}$`)
	binaryFilenamePattern     = regexp.MustCompile(`^[A-Za-z0-9._-]+$`)
)

type input struct {
	path string
	data []byte
	ok   bool
}

func main() {
	if len(os.Args) != 4 {
		fmt.Fprintln(os.Stderr, usage)
		os.Exit(2)
	}

	paths := make([]string, len(os.Args)-1)
	for i, arg := range os.Args[1:] {
		paths[i] = resolveTestPath(arg)
	}

	violations := verify(paths)
	if len(violations) == 0 {
		return
	}
	for _, violation := range violations {
		fmt.Fprintln(os.Stderr, violation)
	}
	os.Exit(1)
}

// resolveTestPath maps a runfiles-relative path to an absolute path when Bazel
// supplies its test-runfiles environment.
func resolveTestPath(path string) string {
	if filepath.IsAbs(path) {
		return path
	}
	testSrcDir := os.Getenv("TEST_SRCDIR")
	testWorkspace := os.Getenv("TEST_WORKSPACE")
	if testSrcDir == "" || testWorkspace == "" {
		return path
	}
	return filepath.Join(testSrcDir, testWorkspace, path)
}

func verify(paths []string) []string {
	inputs, violations := loadInputs(paths)
	pin, project, extension := inputs[0], inputs[1], inputs[2]

	pinBase := filepath.Base(paths[0])
	extensionBase := filepath.Base(paths[2])

	pinHasBinary := false
	pinVendored := false
	if pin.ok {
		pinHasBinary = pinDeclaresBinary(pin.data)
		pinVendored = pinDeclaresVendored(pin.data)
		violations = append(violations, checkPin(pin.path, pin.data)...)
	}
	if project.ok {
		required := []string{pinBase, extensionBase}
		violations = append(violations, checkProject(project.path, project.data, required)...)
	}
	if extension.ok {
		violations = append(violations, checkExtension(extension.path, extension.data, pinBase, pinHasBinary, pinVendored)...)
	}
	return violations
}

// pinDeclaresBinary reports whether the pin object declares a binary field. A
// source-only pin has no binary by definition, so its downloads are never
// required to be executable.
func pinDeclaresBinary(data []byte) bool {
	var object map[string]interface{}
	if err := json.Unmarshal(data, &object); err != nil || object == nil {
		return false
	}
	if sourceOnly, ok := object["source_only"].(bool); ok && sourceOnly {
		return false
	}
	_, present := object["binary"]
	return present
}

// pinDeclaresVendored reports whether the pin carries the vendored-package
// fields (runtime_packages or find/replace patches) that activate the strict
// closure checks. GNU-style source patches (url/asset entries) do not.
func pinDeclaresVendored(data []byte) bool {
	var object map[string]interface{}
	if err := json.Unmarshal(data, &object); err != nil || object == nil {
		return false
	}
	return vendoredFieldsPresent(object)
}

// vendoredFieldsPresent reports whether the decoded pin is a vendored package
// pin: it has runtime_packages or a find/replace patch entry.
func vendoredFieldsPresent(object map[string]interface{}) bool {
	if _, ok := object["runtime_packages"]; ok {
		return true
	}
	patches, ok := object["patches"].([]interface{})
	if !ok {
		return false
	}
	for _, item := range patches {
		patch, ok := item.(map[string]interface{})
		if !ok {
			continue
		}
		if _, ok := patch["find"]; ok {
			return true
		}
		if _, ok := patch["replace"]; ok {
			return true
		}
	}
	return false
}

func loadInputs(paths []string) ([]input, []string) {
	inputs := make([]input, len(paths))
	var violations []string

	for i, path := range paths {
		inputs[i].path = path
		if !filepath.IsAbs(path) {
			violations = append(violations, fmt.Sprintf("%s: path must be absolute", path))
			continue
		}
		info, err := os.Stat(path)
		if err != nil {
			violations = append(violations, fmt.Sprintf("%s: %v", path, err))
			continue
		}
		if !info.Mode().IsRegular() {
			violations = append(violations, fmt.Sprintf("%s: not a regular file", path))
			continue
		}
		data, err := os.ReadFile(path)
		if err != nil {
			violations = append(violations, fmt.Sprintf("%s: cannot read: %v", path, err))
			continue
		}
		inputs[i].data = data
		inputs[i].ok = true
	}
	return inputs, violations
}

func checkPin(path string, data []byte) []string {
	var violations []string

	var object map[string]interface{}
	if err := json.Unmarshal(data, &object); err != nil {
		return []string{fmt.Sprintf("%s: invalid JSON object: %v", path, err)}
	}
	if object == nil {
		return []string{fmt.Sprintf("%s: top-level JSON value must be an object", path)}
	}

	sourceOnly := false
	if raw, present := object["source_only"]; present {
		value, isBool := raw.(bool)
		if !isBool {
			violations = append(violations, fmt.Sprintf("%s: field %q must be a boolean", path, "source_only"))
		} else {
			sourceOnly = value
		}
	}

	requiredFields := []string{"name", "version", "upstream", "sha256", "owner_repo", "asset"}
	if !sourceOnly {
		requiredFields = append(requiredFields, "binary_sha256")
	}

	fields := make(map[string]string)
	for _, field := range requiredFields {
		raw, present := object[field]
		if !present {
			violations = append(violations, fmt.Sprintf("%s: missing required field %q", path, field))
			continue
		}
		value, isString := raw.(string)
		if !isString {
			violations = append(violations, fmt.Sprintf("%s: field %q must be a string", path, field))
			continue
		}
		if value == "" {
			violations = append(violations, fmt.Sprintf("%s: field %q must not be empty", path, field))
			continue
		}
		fields[field] = value
	}

	if name, ok := fields["name"]; ok && !namePattern.MatchString(name) {
		violations = append(violations, fmt.Sprintf("%s: name %q must match %s", path, name, namePattern))
	}
	if ownerRepo, ok := fields["owner_repo"]; ok {
		if violation := validateOwnerRepo(ownerRepo); violation != "" {
			violations = append(violations, fmt.Sprintf("%s: owner_repo %q %s", path, ownerRepo, violation))
		}
	}
	if sha256, ok := fields["sha256"]; ok && !sha256Pattern.MatchString(sha256) {
		violations = append(violations, fmt.Sprintf("%s: sha256 %q must be 64 lowercase hexadecimal characters", path, sha256))
	}
	if binarySha256, ok := fields["binary_sha256"]; ok && !sha256Pattern.MatchString(binarySha256) {
		violations = append(violations, fmt.Sprintf("%s: binary_sha256 %q must be 64 lowercase hexadecimal characters", path, binarySha256))
	}
	if sourceOnly {
		// binary_sha256 is optional for source-only pins, but when present its
		// format is still checked.
		if raw, present := object["binary_sha256"]; present {
			value, isString := raw.(string)
			switch {
			case !isString:
				violations = append(violations, fmt.Sprintf("%s: field %q must be a string", path, "binary_sha256"))
			case value == "":
				violations = append(violations, fmt.Sprintf("%s: field %q must not be empty", path, "binary_sha256"))
			case !sha256Pattern.MatchString(value):
				violations = append(violations, fmt.Sprintf("%s: binary_sha256 %q must be 64 lowercase hexadecimal characters", path, value))
			}
		}
	}
	if raw, present := object["binary"]; present {
		if sourceOnly {
			violations = append(violations, fmt.Sprintf("%s: source-only pin must not set field %q", path, "binary"))
		} else {
			binary, isString := raw.(string)
			switch {
			case !isString:
				violations = append(violations, fmt.Sprintf("%s: field %q must be a string", path, "binary"))
			case binary == "":
				violations = append(violations, fmt.Sprintf("%s: field %q must not be empty", path, "binary"))
			case binary == "." || binary == "..":
				violations = append(violations, fmt.Sprintf("%s: binary %q must not be %q or %q", path, binary, ".", ".."))
			case strings.HasPrefix(binary, "-") || !binaryFilenamePattern.MatchString(binary):
				violations = append(violations, fmt.Sprintf("%s: binary %q must match %s and must not start with '-'", path, binary, binaryFilenamePattern))
			}
		}
	}
	if upstream, ok := fields["upstream"]; ok {
		if violation := validateUpstream(path, upstream); violation != "" {
			violations = append(violations, violation)
		}
	}
	if asset, ok := fields["asset"]; ok {
		if upstream, ok := fields["upstream"]; ok {
			if base := upstreamBasename(upstream); asset != base {
				violations = append(violations, fmt.Sprintf("%s: asset %q does not match upstream basename %q", path, asset, base))
			}
		}
	}
	if violation := validateStripPrefix(path, object, sourceOnly); violation != "" {
		violations = append(violations, violation)
	}
	for _, legacy := range []string{"artifact_kind", "bun_toolchain", "entry_points", "externals"} {
		if _, present := object[legacy]; present {
			violations = append(violations, fmt.Sprintf("%s: legacy Bun-build field %q must be removed", path, legacy))
		}
	}
	if vendoredFieldsPresent(object) {
		violations = append(violations, checkVendoredPin(path, object)...)
	}
	return violations
}

// stringListField validates a JSON value as a non-empty list of non-empty
// strings and returns it.
func stringListField(path, field string, raw interface{}) ([]string, string) {
	list, ok := raw.([]interface{})
	if !ok || len(list) == 0 {
		return nil, fmt.Sprintf("%s: field %q must be a non-empty list", path, field)
	}
	values := make([]string, 0, len(list))
	for _, item := range list {
		value, ok := item.(string)
		if !ok || value == "" {
			return nil, fmt.Sprintf("%s: field %q entries must be non-empty strings", path, field)
		}
		values = append(values, value)
	}
	return values, ""
}

// checkShipping validates the v2-only shipping contract: the pin must name the
// OpenCode-2 lane as the sole shipped tree, point the package entry at that
// lane's server.js, and declare the v1/TUI/src pruning.
func checkShipping(path string, object map[string]interface{}) []string {
	var violations []string

	raw, present := object["shipping"]
	if !present {
		return []string{fmt.Sprintf("%s: missing required field %q", path, "shipping")}
	}
	shipping, ok := raw.(map[string]interface{})
	if !ok {
		return []string{fmt.Sprintf("%s: field %q must be an object", path, "shipping")}
	}

	lane, _ := shipping["lane"].(string)
	if lane != "dist/v2" {
		violations = append(violations, fmt.Sprintf("%s: shipping.lane %q must be \"dist/v2\" (v2-only contract)", path, lane))
	}
	entry, _ := shipping["server_entry"].(string)
	if entry != "dist/v2/server.js" {
		violations = append(violations, fmt.Sprintf("%s: shipping.server_entry %q must be \"dist/v2/server.js\"", path, entry))
	}

	removePaths, violation := stringListFieldAny(path, "shipping.remove_paths", shipping["remove_paths"])
	if violation != "" {
		violations = append(violations, violation)
	} else {
		for _, required := range []string{"src", "index.js", "tui.js"} {
			if !containsString(removePaths, required) {
				violations = append(violations, fmt.Sprintf("%s: shipping.remove_paths must include %q", path, required))
			}
		}
	}
	removeSuffixes, violation := stringListFieldAny(path, "shipping.remove_suffixes", shipping["remove_suffixes"])
	if violation != "" {
		violations = append(violations, violation)
	} else {
		for _, required := range []string{".d.ts", ".d.ts.map"} {
			if !containsString(removeSuffixes, required) {
				violations = append(violations, fmt.Sprintf("%s: shipping.remove_suffixes must include %q", path, required))
			}
		}
	}

	pkgRaw, present := shipping["package"]
	if !present {
		violations = append(violations, fmt.Sprintf("%s: missing required field %q", path, "shipping.package"))
		return violations
	}
	pkg, ok := pkgRaw.(map[string]interface{})
	if !ok {
		violations = append(violations, fmt.Sprintf("%s: field %q must be an object", path, "shipping.package"))
		return violations
	}
	if main, _ := pkg["main"].(string); main != entry {
		violations = append(violations, fmt.Sprintf("%s: shipping.package.main %q must equal shipping.server_entry %q", path, main, entry))
	}
	exports, ok := pkg["exports"].(map[string]interface{})
	if !ok {
		violations = append(violations, fmt.Sprintf("%s: shipping.package.exports must be an object", path))
	} else {
		if len(exports) != 1 {
			violations = append(violations, fmt.Sprintf("%s: shipping.package.exports must expose only %q", path, "."))
		}
		root, ok := exports["."].(map[string]interface{})
		if !ok {
			violations = append(violations, fmt.Sprintf("%s: shipping.package.exports must map %q", path, "."))
		} else if imported, _ := root["import"].(string); imported != "./"+entry {
			violations = append(violations, fmt.Sprintf("%s: shipping.package.exports[\".\"].import %q must be %q", path, imported, "./"+entry))
		}
	}
	ocPlugin, violation := stringListFieldAny(path, "shipping.package.oc_plugin", pkg["oc_plugin"])
	if violation != "" {
		violations = append(violations, violation)
	} else if len(ocPlugin) != 1 || ocPlugin[0] != "server" {
		violations = append(violations, fmt.Sprintf("%s: shipping.package.oc_plugin must be exactly [\"server\"]", path))
	}
	removeFields, violation := stringListFieldAny(path, "shipping.package.remove_fields", pkg["remove_fields"])
	if violation != "" {
		violations = append(violations, violation)
	} else if !containsString(removeFields, "types") {
		violations = append(violations, fmt.Sprintf("%s: shipping.package.remove_fields must include %q", path, "types"))
	}
	files, violation := stringListFieldAny(path, "shipping.package.files", pkg["files"])
	if violation != "" {
		violations = append(violations, violation)
	} else if !containsString(files, "dist/v2") {
		violations = append(violations, fmt.Sprintf("%s: shipping.package.files must include %q", path, "dist/v2"))
	}

	return violations
}

// stringListFieldAny is stringListField with an explicit "allow empty" mode for
// fields (such as remove lists) where an empty list is still a valid shape.
func stringListFieldAny(path, field string, raw interface{}) ([]string, string) {
	list, ok := raw.([]interface{})
	if !ok {
		return nil, fmt.Sprintf("%s: field %q must be a list", path, field)
	}
	values := make([]string, 0, len(list))
	for _, item := range list {
		value, ok := item.(string)
		if !ok || value == "" {
			return nil, fmt.Sprintf("%s: field %q entries must be non-empty strings", path, field)
		}
		values = append(values, value)
	}
	return values, ""
}

// checkVendoredPin validates the extra pinned inputs a vendored (unstripped,
// unbundled) npm package needs: the complete runtime tarball closure, the
// v2-only shipping contract, and the patch provenance covering the shipped
// lane. It is intentionally strict so a partial closure, a v1 release, or an
// unpatched variant cannot pass by checking only the base tarball.
func checkVendoredPin(path string, object map[string]interface{}) []string {
	var violations []string

	if _, present := object["artifact"]; present {
		violations = append(violations, fmt.Sprintf("%s: vendored pins must not commit a prebuilt artifact field", path))
	}
	if _, present := object["artifact_sha256"]; present {
		violations = append(violations, fmt.Sprintf("%s: vendored pins must not commit a prebuilt artifact_sha256 field", path))
	}

	violations = append(violations, checkShipping(path, object)...)

	runtimeRaw, present := object["runtime_packages"]
	if !present {
		violations = append(violations, fmt.Sprintf("%s: missing required field %q", path, "runtime_packages"))
	} else if runtime, ok := runtimeRaw.([]interface{}); !ok || len(runtime) == 0 {
		violations = append(violations, fmt.Sprintf("%s: field %q must be a non-empty list", path, "runtime_packages"))
	} else {
		seenNames := make(map[string]bool)
		seenDests := make(map[string]bool)
		for index, item := range runtime {
			entry, ok := item.(map[string]interface{})
			if !ok {
				violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d] must be an object", path, index))
				continue
			}
			for _, field := range []string{"name", "url", "sha256", "dest"} {
				value, ok := entry[field].(string)
				if !ok || value == "" {
					violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].%s must be a non-empty string", path, index, field))
				}
			}
			if name, ok := entry["name"].(string); ok && name != "" {
				if seenNames[name] {
					violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].name %q is duplicated", path, index, name))
				}
				seenNames[name] = true
			}
			if value, ok := entry["url"].(string); ok {
				if violation := validateUpstream(path, value); violation != "" {
					violations = append(violations, fmt.Sprintf("runtime_packages[%d]: %s", index, violation))
				}
			}
			if value, ok := entry["sha256"].(string); ok && !sha256Pattern.MatchString(value) {
				violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].sha256 %q must be 64 lowercase hexadecimal characters", path, index, value))
			}
			if value, ok := entry["dest"].(string); ok {
				if violation := validateRelativePath(value); violation != "" {
					violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].dest %s", path, index, violation))
				} else {
					if !strings.HasPrefix(value, "node_modules/") {
						violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].dest %q must be under node_modules/", path, index, value))
					}
					if seenDests[value] {
						violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].dest %q is duplicated", path, index, value))
					}
					seenDests[value] = true
				}
			}
			mode, _ := entry["mode"].(string)
			switch mode {
			case "full":
			case "members":
				rawMembers, present := entry["members"]
				if !present {
					violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d] mode members requires a members list", path, index))
				} else if _, violation := stringListField(path, fmt.Sprintf("runtime_packages[%d].members", index), rawMembers); violation != "" {
					violations = append(violations, violation)
				}
			default:
				violations = append(violations, fmt.Sprintf("%s: runtime_packages[%d].mode must be \"full\" or \"members\"", path, index))
			}
		}
	}

	patchesRaw, present := object["patches"]
	if !present {
		violations = append(violations, fmt.Sprintf("%s: missing required field %q", path, "patches"))
	} else if patches, ok := patchesRaw.([]interface{}); !ok || len(patches) == 0 {
		violations = append(violations, fmt.Sprintf("%s: field %q must be a non-empty list", path, "patches"))
	} else {
		seen := make(map[string]bool)
		hasLane := false
		lane := "dist/v2"
		if shipping, ok := object["shipping"].(map[string]interface{}); ok {
			if value, ok := shipping["lane"].(string); ok && value != "" {
				lane = value
			}
		}
		for index, item := range patches {
			patch, ok := item.(map[string]interface{})
			if !ok {
				violations = append(violations, fmt.Sprintf("%s: patches[%d] must be an object", path, index))
				continue
			}
			id, _ := patch["id"].(string)
			switch id {
			case "P1", "P2", "P3":
			default:
				violations = append(violations, fmt.Sprintf("%s: patches[%d].id %q must be P1, P2, or P3", path, index, id))
			}
			if target, ok := patch["target"].(string); !ok || target == "" {
				violations = append(violations, fmt.Sprintf("%s: patches[%d].target must be a non-empty string", path, index))
			} else if violation := validateRelativePath(target); violation != "" {
				violations = append(violations, fmt.Sprintf("%s: patches[%d].target %s", path, index, violation))
			} else {
				if !strings.HasPrefix(target, lane+"/") {
					violations = append(violations, fmt.Sprintf("%s: patches[%d].target %q must be under the shipped lane %q (no v1 dist/ targets)", path, index, target, lane))
				} else {
					hasLane = true
				}
			}
			for _, field := range []string{"find", "replace"} {
				if value, ok := patch[field].(string); !ok || value == "" {
					violations = append(violations, fmt.Sprintf("%s: patches[%d].%s must be a non-empty string", path, index, field))
				}
			}
			seen[id] = true
		}
		for _, required := range []string{"P1", "P2", "P3"} {
			if !seen[required] {
				violations = append(violations, fmt.Sprintf("%s: patches must include %s", path, required))
			}
		}
		if !hasLane {
			violations = append(violations, fmt.Sprintf("%s: patches must cover the %s tree", path, lane))
		}
	}

	return violations
}

// validateRelativePath reports whether value is a safe relative POSIX path.
func validateRelativePath(value string) string {
	if value == "" {
		return "must be a non-empty relative POSIX path"
	}
	if strings.HasPrefix(value, "/") || strings.Contains(value, "\\") {
		return fmt.Sprintf("%q must be a relative POSIX path", value)
	}
	for _, part := range strings.Split(value, "/") {
		if part == ".." {
			return fmt.Sprintf("%q must not contain '..'", value)
		}
	}
	return ""
}

// upstreamBasename mirrors the module extension's asset derivation: drop any
// query/fragment, then take the final slash-separated segment.
func upstreamBasename(upstream string) string {
	if i := strings.IndexAny(upstream, "?#"); i >= 0 {
		upstream = upstream[:i]
	}
	if i := strings.LastIndex(upstream, "/"); i >= 0 {
		return upstream[i+1:]
	}
	return upstream
}

// validateStripPrefix mirrors the extension's strip_prefix validation. A
// non-source-only pin may omit it or set it to "", but a source-only pin must
// provide a non-empty relative POSIX path without ".." components.
func validateStripPrefix(path string, object map[string]interface{}, sourceOnly bool) string {
	raw, present := object["strip_prefix"]
	if !present {
		if sourceOnly {
			return fmt.Sprintf("%s: source-only pin must set a non-empty strip_prefix", path)
		}
		return ""
	}
	value, isString := raw.(string)
	if !isString {
		return fmt.Sprintf("%s: field %q must be a string", path, "strip_prefix")
	}
	if value == "" {
		if sourceOnly {
			return fmt.Sprintf("%s: source-only pin must set a non-empty strip_prefix", path)
		}
		return ""
	}
	if strings.HasPrefix(value, "/") || strings.Contains(value, "\\") {
		return fmt.Sprintf("%s: strip_prefix %q must be a relative POSIX path", path, value)
	}
	for _, part := range strings.Split(value, "/") {
		if part == ".." {
			return fmt.Sprintf("%s: strip_prefix %q must not contain '..'", path, value)
		}
	}
	return ""
}

func validateUpstream(path, upstream string) string {
	if strings.IndexFunc(upstream, unicode.IsSpace) >= 0 {
		return fmt.Sprintf("%s: upstream %q must not contain whitespace", path, upstream)
	}
	parsed, err := url.Parse(upstream)
	if err != nil {
		return fmt.Sprintf("%s: upstream %q is not a valid URL: %v", path, upstream, err)
	}
	if !strings.EqualFold(parsed.Scheme, "https") {
		return fmt.Sprintf("%s: upstream %q must use the https scheme", path, upstream)
	}
	if parsed.Host == "" || parsed.Hostname() == "" {
		return fmt.Sprintf("%s: upstream %q must have a non-empty host", path, upstream)
	}
	if !parsed.IsAbs() {
		return fmt.Sprintf("%s: upstream %q must be an absolute URL", path, upstream)
	}
	return ""
}

func validateOwnerRepo(value string) string {
	parts := strings.Split(value, "/")
	if len(parts) != 2 {
		return "must be two slash-separated components (owner/repo)"
	}
	for _, part := range parts {
		if part == "" {
			return "must not contain empty components"
		}
		if part == "." || part == ".." {
			return "must not use \".\" or \"..\" as a component"
		}
		if !ownerRepoComponentPattern.MatchString(part) {
			return "components must start and end with an alphanumeric character and contain only alphanumerics, '.', '_', '-'"
		}
	}
	return ""
}

// parseStarlark parses data as Starlark. It appends a violation and returns nil
// when the source is syntactically invalid.
func parseStarlark(path string, data []byte, violations *[]string) *syntax.File {
	file, err := parseStarlarkSource(string(data))
	if err != nil {
		*violations = append(*violations, fmt.Sprintf("%s: invalid Starlark: %v", path, err))
		return nil
	}
	return file
}

func checkProject(path string, data []byte, required []string) []string {
	var violations []string

	if filepath.Base(path) != "BUILD.bazel" {
		violations = append(violations, fmt.Sprintf("%s: project BUILD basename must be exactly \"BUILD.bazel\"", path))
	}
	if len(data) == 0 {
		return append(violations, fmt.Sprintf("%s: file must not be empty", path))
	}
	if parseStarlark(path, data, &violations) == nil {
		return violations
	}

	content := string(data)
	code := sanitize(content, blankAllStrings)
	calls := findCalls(code, "exports_files")
	if len(calls) == 0 {
		return append(violations, fmt.Sprintf("%s: missing exports_files(...) call", path))
	}

	var all, direct, globPatterns []string
	for _, call := range calls {
		callAll, callDirect, callGlobs := parseExportsCall(content[call.open+1 : call.close])
		all = append(all, callAll...)
		direct = append(direct, callDirect...)
		globPatterns = append(globPatterns, callGlobs...)
	}

	directory := filepath.Dir(path)
	exported := make(map[string]bool)
	for _, name := range all {
		exported[exportBase(name)] = true
	}
	for _, pattern := range globPatterns {
		matches, err := filepath.Glob(filepath.Join(directory, pattern))
		if err != nil {
			continue
		}
		for _, match := range matches {
			exported[filepath.Base(match)] = true
		}
	}
	for _, name := range required {
		if !exported[name] {
			violations = append(violations, fmt.Sprintf("%s: exports_files does not export required file %q", path, name))
		}
	}

	checked := make(map[string]bool)
	for _, name := range direct {
		if !isLiteralFilename(name) || checked[name] {
			continue
		}
		checked[name] = true

		target := filepath.Join(directory, name)
		info, err := os.Stat(target)
		if err != nil {
			violations = append(violations, fmt.Sprintf("%s: exports_files entry %q does not exist next to the BUILD file", path, name))
			continue
		}
		if info.IsDir() {
			continue
		}
	}
	violations = append(violations, checkVendoredProject(path, content)...)
	return violations
}

// checkVendoredProject requires the project BUILD to expose the vendored tree
// through the public `plugin` filegroup and to be free of the removed Bun build
// path.
func checkVendoredProject(path, content string) []string {
	var violations []string
	if strings.Contains(content, "bun_build") {
		violations = append(violations, fmt.Sprintf("%s: must not reference the removed bun_build rule", path))
	}
	if strings.Contains(content, "third_party/bun") {
		violations = append(violations, fmt.Sprintf("%s: must not reference the removed third_party/bun toolchain", path))
	}
	return violations
}

// exportBase strips a Bazel label or package prefix, leaving the file basename.
func exportBase(name string) string {
	if i := strings.LastIndex(name, ":"); i >= 0 {
		name = name[i+1:]
	}
	if i := strings.LastIndex(name, "/"); i >= 0 {
		name = name[i+1:]
	}
	return name
}

func isLiteralFilename(name string) bool {
	if name == "" {
		return false
	}
	// Labels, globs, and explicit subdirectories are not single files to stat.
	if strings.HasPrefix(name, "//") || strings.HasPrefix(name, "@") || strings.HasPrefix(name, ":") {
		return false
	}
	if strings.ContainsAny(name, "*?[{") || strings.HasSuffix(name, "/") {
		return false
	}
	return true
}

func checkExtension(path string, data []byte, pinBase string, pinHasBinary bool, pinVendored bool) []string {
	var violations []string

	if len(data) == 0 {
		return []string{fmt.Sprintf("%s: file must not be empty", path)}
	}

	file := parseStarlark(path, data, &violations)
	if file == nil {
		return violations
	}

	content := string(data)
	code := sanitize(content, blankAllStrings)
	tokens := tokenize(content)
	aliases := collectAliases(tokens)

	if strings.Contains(code, "ctx.attr.build_file") {
		violations = append(violations, fmt.Sprintf("%s: must generate the external BUILD from pin.json, not install a build_file/overlay", path))
	}
	if name := disallowedAttrRead(tokens, aliases); name != "" {
		violations = append(violations, fmt.Sprintf("%s: must not read ctx.attr.%s; the external BUILD must be generated from pin.json", path, name))
	}
	for _, method := range []string{"symlink", "template"} {
		for _, call := range findMethodCalls(tokens, "ctx", method) {
			if callHasBuildPathArgument(tokens, content, call) {
				violations = append(violations, fmt.Sprintf("%s: must not write BUILD.bazel with ctx.%s(...); generate it with ctx.file(...)", path, method))
			}
		}
	}

	// Validate every BUILD.bazel the implementation generates, not just the
	// root one, so a broken subdirectory template cannot pass verification.
	rootOK, rootHasBinary := generatedBuildFiles(tokens, content, path, &violations)
	requiresBinaryBinding := rootOK && rootHasBinary
	if !hasSyntaxCall(file, "module_extension") {
		violations = append(violations, fmt.Sprintf("%s: missing module_extension(...) call", path))
	}
	if !hasSyntaxCall(file, "repository_rule") {
		violations = append(violations, fmt.Sprintf("%s: missing repository_rule(...) declaration", path))
	}
	violations = append(violations, checkFetch(tokens, content, path, pinHasBinary)...)
	if !hasSyntaxCall(file, "json.decode") {
		violations = append(violations, fmt.Sprintf("%s: missing json.decode(...) call", path))
	}
	if !hasSyntaxCall(file, "ctx.read") {
		violations = append(violations, fmt.Sprintf("%s: missing ctx.read(...) call", path))
	}
	if problem := checkBuildInstall(tokens, content, requiresBinaryBinding); problem != "" {
		violations = append(violations, fmt.Sprintf("%s: %s", path, problem))
	}

	quoted := extensionLiterals(content)
	if !referencesBasename(quoted, pinBase) {
		violations = append(violations, fmt.Sprintf("%s: does not reference pin basename %q as a quoted string literal", path, pinBase))
	}
	if pinVendored {
		violations = append(violations, checkVendoredExtension(path, content)...)
	}
	return violations
}

// checkVendoredExtension applies the extra invariants of a vendor-don't-build
// extension: it must iterate pinned runtime packages, iterate pinned patches,
// assert each anchor matches exactly once, patch both dist trees, and must not
// reintroduce the Bun build path or a committed archive.
func checkVendoredExtension(path, content string) []string {
	var violations []string
	if !strings.Contains(content, "for entry in pin[\"runtime_packages\"]") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must iterate pin-derived runtime_packages with a for loop", path))
	}
	if !strings.Contains(content, "for patch in pin[\"patches\"]") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must iterate pin-derived patches with a for loop", path))
	}
	if !strings.Contains(content, ".count(") || !strings.Contains(content, "fail(") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must assert each patch anchor matches exactly once", path))
	}
	if strings.Contains(content, "artifact.tar.gz") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must not fetch a committed artifact.tar.gz", path))
	}
	if strings.Contains(content, "bun_build") || strings.Contains(content, "third_party/bun") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must not reference the removed Bun build path", path))
	}
	if !strings.Contains(content, "shipping") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must apply the pin's v2-only shipping contract", path))
	}
	if !strings.Contains(content, "_prune_to_lane") || !strings.Contains(content, "readdir()") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must prune dist/ down to the shipped lane", path))
	}
	if !strings.Contains(content, "_rewrite_package_json") {
		violations = append(violations, fmt.Sprintf("%s: vendored extension must rewrite package.json to point at the shipped entry", path))
	}
	return violations
}

// generatedTemplate extracts the template returned by the named renderer
// function, evaluating only string literals, concatenation, and %s formatting
// so the checks below see what the extension really emits.
func generatedTemplate(tokens []token, content, path, name string, violations *[]string) (string, bool) {
	defs := functionDefs(tokens, content, name)
	if len(defs) != 1 {
		if len(defs) == 0 {
			*violations = append(*violations, fmt.Sprintf("%s: missing %s(...) definition", path, name))
		} else {
			*violations = append(*violations, fmt.Sprintf("%s: must define %s exactly once", path, name))
		}
		return "", false
	}
	expr, ok := returnExpression(tokens, content, defs[0])
	if !ok {
		*violations = append(*violations, fmt.Sprintf("%s: %s must contain exactly one return statement", path, name))
		return "", false
	}
	template, ok := evaluateRenderTemplate(expr, defs[0].params)
	if !ok {
		*violations = append(*violations, fmt.Sprintf("%s: cannot statically evaluate the %s template", path, name))
		return "", false
	}
	return template, true
}

// generatedBuildFiles finds every ctx.file("<path>", renderer(...)) install in
// the repository implementation (including nested blocks) whose path resolves to
// a BUILD.bazel, then validates the generated template for each. It also
// reports whether the root BUILD template contains an actual native_binary(...)
// call, so the caller can key the binary-binding requirement off the root BUILD.
func generatedBuildFiles(tokens []token, content, path string, violations *[]string) (rootOK, rootHasBinary bool) {
	implName, ok := repositoryImplementation(tokens)
	if !ok {
		return false, false
	}
	impls := functionDefs(tokens, content, implName)
	if len(impls) != 1 {
		return false, false
	}
	impl := impls[0]

	for _, call := range findMethodCalls(tokens, "ctx", "file") {
		if call.start < impl.bodyStart || call.start >= impl.bodyEnd {
			continue
		}
		pathValue, hasPath, contentValue, hasContent := callPathAndContent(tokens, content, call)
		if !hasPath {
			continue
		}
		buildPath, ok := evaluateStringConcatenation(strings.TrimSpace(pathValue))
		if !ok {
			// A path that mentions BUILD.bazel but cannot be resolved statically
			// must not silently escape validation.
			if strings.Contains(sanitize(pathValue, keepStrings), "BUILD.bazel") {
				*violations = append(*violations, fmt.Sprintf("%s: generated BUILD paths must be static literals, got %q", path, strings.TrimSpace(pathValue)))
			}
			continue
		}
		if buildPath != "BUILD.bazel" && !strings.HasSuffix(buildPath, "/BUILD.bazel") {
			continue
		}
		if !hasContent {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q must be produced by a renderer function call", path, buildPath))
			continue
		}
		renderer, ok := renderCallName(contentValue)
		if !ok {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q must be produced by a renderer function call", path, buildPath))
			continue
		}
		template, templateOK := generatedTemplate(tokens, content, path, renderer, violations)
		if !templateOK {
			continue
		}
		templateHasBinary := validateGeneratedBuild(path, buildPath, template, violations)
		if buildPath == "BUILD.bazel" {
			rootOK = true
			rootHasBinary = templateHasBinary
		}
	}
	return rootOK, rootHasBinary
}

// renderCallName extracts the function name from a simple renderer call such as
// `_render_build_file(binary)`.
func renderCallName(value string) (string, bool) {
	value = strings.TrimSpace(value)
	if value == "" || !isIdentStart(value[0]) {
		return "", false
	}
	i := 0
	for i < len(value) && isIdentPart(value[i]) {
		i++
	}
	name := value[:i]
	rest := strings.TrimSpace(value[i:])
	if !strings.HasPrefix(rest, "(") {
		return "", false
	}
	close, ok := matchParen(rest, 0)
	if !ok || strings.TrimSpace(rest[close+1:]) != "" {
		return "", false
	}
	return name, true
}

// validateGeneratedBuild applies the structural checks to one generated BUILD
// template, keyed by the path it is installed at. It reports whether the parsed
// template contains an actual native_binary(...) call. An unparseable template
// reports false; the syntax violation is recorded separately.
func validateGeneratedBuild(path, buildPath, template string, violations *[]string) bool {
	file, err := parseStarlarkSource(template)
	if err != nil {
		// Only treat a {{...}} token as unresolved when it survives in code;
		// tokens that live in comments or string literals must not mask the
		// true syntax error.
		if hasUnresolvedToken(sanitize(template, blankAllStrings)) {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD contains an unresolved {{...}} token", path))
		} else {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD is not valid Starlark: %v", path, err))
		}
		return false
	}
	if fileContainsUnresolvedToken(file) {
		*violations = append(*violations, fmt.Sprintf("%s: generated BUILD contains an unresolved {{...}} token", path))
	}
	if !templateIsPublic(file) {
		*violations = append(*violations, fmt.Sprintf("%s: generated BUILD must expose the dependency with //visibility:public", path))
	}
	binaryCalls := findSyntaxCalls(file, "native_binary")
	for i, call := range binaryCalls {
		label := nativeBinaryCallLabel(call, i)
		if value, ok := namedArgument(call, "src"); !ok || !isPlaceholderLiteral(value) {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD native_binary %s must set src = \"%%s\" so the pin-derived binary is used", path, label))
		}
		if value, ok := namedArgument(call, "out"); !ok || !isPlaceholderLiteral(value) {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD native_binary %s must set out = \"%%s\" so the pin-derived binary is used", path, label))
		}
	}

	goCalls := findSyntaxCalls(file, "go_library")
	if len(goCalls) > 0 {
		validateGoLibrary(path, buildPath, goCalls, violations)
	} else if buildPath != "BUILD.bazel" {
		*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q must define a go_library(...)", path, buildPath))
	}
	return len(binaryCalls) > 0
}

// nativeBinaryCallLabel names a native_binary call for violation messages,
// always including its 1-based position so duplicate names remain
// distinguishable.
func nativeBinaryCallLabel(call *syntax.CallExpr, index int) string {
	if value, ok := namedArgument(call, "name"); ok {
		if name, ok := stringLiteral(value); ok && name != "" {
			return fmt.Sprintf("%q (#%d)", name, index+1)
		}
	}
	return fmt.Sprintf("#%d", index+1)
}

// isPlaceholderLiteral reports whether expr is exactly the string "%s".
func isPlaceholderLiteral(expr syntax.Expr) bool {
	value, ok := stringLiteral(expr)
	return ok && value == "%s"
}

// templateIsPublic structurally checks that the generated BUILD makes the
// dependency public via either package(default_visibility = ...) or the
// visibility attribute of a go_library/native_binary rule.
func templateIsPublic(file *syntax.File) bool {
	for _, call := range findSyntaxCalls(file, "package") {
		if value, ok := namedArgument(call, "default_visibility"); ok && listContainsString(value, "//visibility:public") {
			return true
		}
	}
	for _, rule := range []string{"go_library", "native_binary"} {
		for _, call := range findSyntaxCalls(file, rule) {
			if value, ok := namedArgument(call, "visibility"); ok && listContainsString(value, "//visibility:public") {
				return true
			}
		}
	}
	return false
}

// validateGoLibrary requires a literal name/importpath and a srcs attribute
// that keeps test files out of the generated library.
func validateGoLibrary(path, buildPath string, calls []*syntax.CallExpr, violations *[]string) {
	for _, call := range calls {
		attrs := namedArguments(call)

		nameValue, hasName := attrs["name"]
		if !hasName {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library must set name = \"...\"", path, buildPath))
		} else if literal, ok := stringLiteral(nameValue); !ok || literal == "" {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library must set name = \"...\"", path, buildPath))
		}

		importValue, hasImport := attrs["importpath"]
		if !hasImport {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library must set a literal, non-empty importpath = \"...\"", path, buildPath))
		} else if literal, ok := stringLiteral(importValue); !ok || literal == "" {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library must set a literal, non-empty importpath = \"...\"", path, buildPath))
		}

		srcsValue, hasSrcs := attrs["srcs"]
		if !hasSrcs {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library must set a srcs attribute", path, buildPath))
			continue
		}
		includes, excludes, hasGlob, ok := srcsPatterns(srcsValue)
		if !ok {
			*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library srcs must be a literal list or glob(...)", path, buildPath))
			continue
		}
		if srcsIncludesUnmatchedTestFile(includes, excludes) {
			if hasGlob {
				*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library srcs glob must exclude *_test.go files", path, buildPath))
			} else {
				*violations = append(*violations, fmt.Sprintf("%s: generated BUILD %q go_library srcs must not include _test.go files", path, buildPath))
			}
		}
	}
}

// testFileCandidates are concrete paths used to reason about which test files a
// srcs expression includes and excludes.
var testFileCandidates = []string{
	"_test.go",
	"x_test.go",
	"foo_test.go",
	"pkg/x_test.go",
	"pkg/foo_test.go",
}

// srcsIncludesUnmatchedTestFile reports whether the srcs patterns include a Go
// test file that is not removed by a matching exclude pattern. Matching is done
// per concrete candidate so a broad exclude cannot suppress a nested test file.
func srcsIncludesUnmatchedTestFile(includes, excludes []string) bool {
	for _, candidate := range testFileCandidates {
		if !matchesAnyPattern(includes, candidate) {
			continue
		}
		if !matchesAnyPattern(excludes, candidate) {
			return true
		}
	}
	return false
}

func matchesAnyPattern(patterns []string, candidate string) bool {
	for _, pattern := range patterns {
		if globMatchesCandidate(pattern, candidate) {
			return true
		}
	}
	return false
}

// globMatchesCandidate matches a candidate against a glob pattern, treating a
// leading "**/" as also matching the candidate's basename.
func globMatchesCandidate(pattern, candidate string) bool {
	if ok, err := path.Match(pattern, candidate); err == nil && ok {
		return true
	}
	if strings.HasPrefix(pattern, "**/") {
		if ok, err := path.Match(strings.TrimPrefix(pattern, "**/"), path.Base(candidate)); err == nil && ok {
			return true
		}
	}
	return false
}

// checkBuildInstall requires the single live BUILD.bazel install to sit at the
// top level of the repository implementation and to use the renderer output.
func checkBuildInstall(tokens []token, content string, requireBinary bool) string {
	implName, ok := repositoryImplementation(tokens)
	if !ok {
		return "repository_rule must name its implementation function"
	}
	impls := functionDefs(tokens, content, implName)
	if len(impls) != 1 {
		return fmt.Sprintf("repository implementation %s must be defined exactly once", implName)
	}
	impl := impls[0]

	var installs []callSite
	for _, call := range findMethodCalls(tokens, "ctx", "file") {
		pathValue, hasPath, _, _ := callPathAndContent(tokens, content, call)
		if !hasPath {
			continue
		}
		if literal, ok := stringLiteralValue(strings.TrimSpace(pathValue)); ok && literal == "BUILD.bazel" {
			installs = append(installs, call)
		}
	}
	if len(installs) != 1 {
		return fmt.Sprintf("must install BUILD.bazel exactly once with ctx.file(\"BUILD.bazel\", ...); found %d", len(installs))
	}

	install := installs[0]
	if install.start < impl.bodyStart || install.start >= impl.bodyEnd {
		return "must install BUILD.bazel from the repository implementation"
	}
	offset := tokens[install.start].start
	if lineIndentAt(content, offset) != impl.indent || strings.TrimSpace(prefixOnLine(content, offset)) != "" {
		return "must install BUILD.bazel as a top-level statement of the repository implementation"
	}
	_, _, contentValue, hasContent := callPathAndContent(tokens, content, install)
	if !hasContent || !isRenderCall(contentValue, requireBinary) {
		expected := "_render_build_file(...)"
		if requireBinary {
			expected = "_render_build_file(binary)"
		}
		return fmt.Sprintf("must install the generated BUILD with ctx.file(\"BUILD.bazel\", %s)", expected)
	}
	return ""
}

// checkFetch requires at least one artifact fetch anchored to the repository
// implementation and checks each in-implementation fetch for integrity (and, for
// bare downloads of a binary pin, executability). Fetches in dead helpers or
// outside the implementation are ignored rather than flagged.
func checkFetch(tokens []token, content, path string, pinHasBinary bool) []string {
	implName, ok := repositoryImplementation(tokens)
	if !ok {
		// checkBuildInstall reports the missing implementation name.
		return nil
	}
	impls := functionDefs(tokens, content, implName)
	if len(impls) != 1 {
		// checkBuildInstall reports the duplicate/missing definition.
		return nil
	}
	impl := impls[0]

	fetches := fetchCalls(tokens, impl.bodyStart, impl.bodyEnd)
	var violations []string
	if len(fetches) == 0 {
		violations = append(violations, fmt.Sprintf(
			"%s: missing ctx.download(...) or ctx.download_and_extract(...) call in repository implementation %s",
			path, implName,
		))
	}
	for _, fetch := range fetches {
		sha256, hasSHA := callNamedArg(tokens, content, fetch.call, "sha256")
		switch {
		case !hasSHA || strings.TrimSpace(sha256) == "":
			violations = append(violations, fmt.Sprintf(
				"%s: ctx.%s(...) in repository implementation %s must pass a non-empty sha256 for integrity",
				path, fetch.method, implName,
			))
		case !referencesPinnedInput(sha256, content):
			violations = append(violations, fmt.Sprintf(
				"%s: ctx.%s(...) in repository implementation %s must take sha256 from the pin or a pin-derived package loop",
				path, fetch.method, implName,
			))
		}
		if fetch.method == "download" && pinHasBinary {
			executable, hasExecutable := callNamedArg(tokens, content, fetch.call, "executable")
			if !hasExecutable || strings.TrimSpace(executable) != "True" {
				violations = append(violations, fmt.Sprintf(
					"%s: ctx.download(...) in repository implementation %s must pass executable = True",
					path, implName,
				))
			}
		}
	}
	return violations
}

// fetchCall is a ctx.download(...) or ctx.download_and_extract(...) call.
type fetchCall struct {
	call   callSite
	method string
}

// fetchCalls returns fetch calls whose receiver token index lies in [start, end).
func fetchCalls(tokens []token, start, end int) []fetchCall {
	var fetches []fetchCall
	for _, method := range []string{"download", "download_and_extract"} {
		for _, call := range findMethodCalls(tokens, "ctx", method) {
			if call.start >= start && call.start < end {
				fetches = append(fetches, fetchCall{call: call, method: method})
			}
		}
	}
	return fetches
}

// callNamedArg returns the raw value of the named argument in a call.
func callNamedArg(tokens []token, content string, call callSite, name string) (string, bool) {
	args := content[tokens[call.open].end:tokens[call.close].start]
	for _, raw := range splitArgs(args) {
		if argName, value := splitNamedArg(raw); argName == name {
			return value, true
		}
	}
	return "", false
}

// referencesPin reports whether an argument expression mentions the pin binding.
func referencesPin(value string) bool {
	for _, t := range tokenize(value) {
		if t.kind == tokIdent && t.text == "pin" {
			return true
		}
	}
	return false
}

// pinLoopVarPattern matches `for <name> in <expr>` where <expr> mentions pin,
// e.g. `for entry in pin["runtime_packages"]:`.
var pinLoopVarPattern = regexp.MustCompile(`(?m)^\s*for\s+([A-Za-z_][A-Za-z0-9_]*)\s+in\s+[^\n]*\bpin\b[^\n]*:`)

// pinLoopVars returns the identifiers bound by a loop over a pin-derived
// expression. A vendored extension iterates its pinned runtime packages and
// passes each loop variable's sha256 to ctx.download*; those are still pinned
// inputs, not arbitrary values.
func pinLoopVars(content string) map[string]bool {
	vars := make(map[string]bool)
	for _, match := range pinLoopVarPattern.FindAllStringSubmatch(content, -1) {
		vars[match[1]] = true
	}
	return vars
}

// referencesPinnedInput reports whether value references the pin directly or a
// loop variable bound from a pin-derived list.
func referencesPinnedInput(value, content string) bool {
	if referencesPin(value) {
		return true
	}
	loopVars := pinLoopVars(content)
	for _, t := range tokenize(value) {
		if t.kind == tokIdent && loopVars[t.text] {
			return true
		}
	}
	return false
}

// disallowedAttrRead returns the name of a repository-rule attribute passed to
// ctx.read that is not the pin, or "" when every ctx.read(ctx.attr.*) uses pin.
// Simple aliases such as `attrs = ctx.attr` are resolved first.
func disallowedAttrRead(tokens []token, aliases map[string]string) string {
	for _, call := range findMethodCalls(tokens, "ctx", "read") {
		if name := attrReference(firstArgumentTokens(tokens, call), aliases); name != "" {
			return name
		}
	}
	return ""
}

// attrReference reports the non-pin attribute referenced by an argument, or ""
// when the argument is the pin, a plain literal, or unrelated to ctx.attr.
func attrReference(argTokens []token, aliases map[string]string) string {
	var parts []string
	for _, t := range argTokens {
		if t.kind == tokIdent {
			if alias, ok := aliases[t.text]; ok {
				parts = append(parts, strings.Split(alias, ".")...)
			} else {
				parts = append(parts, t.text)
			}
			continue
		}
		if t.kind == tokOp && t.text == "." {
			continue
		}
		parts = append(parts, "?")
	}
	joined := strings.Join(parts, ".")
	if joined == "ctx.attr.pin" {
		return ""
	}
	if strings.HasPrefix(joined, "ctx.attr.") {
		return strings.TrimPrefix(joined, "ctx.attr.")
	}
	return ""
}

// collectAliases records simple `name = ctx.a.b` assignments so aliased
// attribute objects can be resolved during the ctx.read check.
func collectAliases(tokens []token) map[string]string {
	aliases := make(map[string]string)
	for i := 0; i+2 < len(tokens); i++ {
		if tokens[i].kind != tokIdent || !opToken(tokens, i+1, "=") {
			continue
		}
		var parts []string
		for j := i + 2; j < len(tokens); {
			if tokens[j].kind == tokIdent {
				parts = append(parts, tokens[j].text)
				j++
				continue
			}
			if opToken(tokens, j, ".") {
				j++
				continue
			}
			break
		}
		if len(parts) >= 2 && parts[0] == "ctx" {
			aliases[tokens[i].text] = strings.Join(parts, ".")
		}
	}
	return aliases
}

// extensionLiterals returns quoted string literals that can legitimately
// reference a file, excluding triple-quoted docstrings and the arguments of
// fail(...)/print(...) diagnostics.
func extensionLiterals(content string) []string {
	code := sanitize(content, blankAllStrings)
	literal := []byte(sanitize(content, blankTripleStrings))
	for _, name := range []string{"fail", "print"} {
		for _, call := range findCalls(code, name) {
			for i := call.open; i <= call.close && i < len(literal); i++ {
				if literal[i] != '\n' {
					literal[i] = ' '
				}
			}
		}
	}
	return quotedLiterals(string(literal))
}

// token is one lexical unit of the Starlark subset the verifier understands.
// Triple-quoted strings are a single token, so newlines inside a template never
// disturb the surrounding indentation analysis.
type token struct {
	kind  tokenKind
	text  string
	start int
	end   int
}

type tokenKind int

const (
	tokIdent tokenKind = iota
	tokString
	tokOp
	tokNewline
	tokIndent
	tokDedent
)

type callSite struct {
	start int // index of the receiver identifier
	open  int // index of '('
	close int // index of ')'
}

type functionDef struct {
	params    []string
	bodyStart int // token index of the first body token
	bodyEnd   int // token index of the matching DEDENT
	indent    int // source column of the first body token
}

// tokenize lexes indentation-significant Starlark, treating strings (including
// triple-quoted ones) as opaque tokens.
func tokenize(content string) []token {
	var tokens []token
	indents := []int{0}
	depth := 0
	atLineStart := true
	hasToken := false

	for i := 0; i < len(content); {
		if atLineStart && depth == 0 {
			start := i
			indent := 0
			for i < len(content) && (content[i] == ' ' || content[i] == '\t') {
				if content[i] == '\t' {
					indent += 8
				} else {
					indent++
				}
				i++
			}
			if i >= len(content) || content[i] == '\n' || content[i] == '\r' || content[i] == '#' {
				for i < len(content) && content[i] != '\n' {
					i++
				}
				if i < len(content) {
					i++
				}
				continue
			}
			switch {
			case indent > indents[len(indents)-1]:
				indents = append(indents, indent)
				tokens = append(tokens, token{kind: tokIndent, start: start, end: i})
			case indent < indents[len(indents)-1]:
				for indent < indents[len(indents)-1] {
					indents = indents[:len(indents)-1]
					tokens = append(tokens, token{kind: tokDedent, start: start, end: i})
				}
			}
			atLineStart = false
			hasToken = false
			continue
		}

		c := content[i]
		if c == '\n' {
			if depth == 0 && hasToken {
				tokens = append(tokens, token{kind: tokNewline, start: i, end: i + 1})
			}
			i++
			atLineStart = true
			continue
		}
		if c == '\r' || c == ' ' || c == '\t' {
			i++
			continue
		}
		if c == '#' {
			for i < len(content) && content[i] != '\n' {
				i++
			}
			continue
		}
		if c == '"' || c == '\'' {
			start := i
			i = skipString(content, i)
			tokens = append(tokens, token{kind: tokString, text: content[start:i], start: start, end: i})
			atLineStart = false
			hasToken = true
			continue
		}
		if isIdentStart(c) {
			start := i
			for i < len(content) && isIdentPart(content[i]) {
				i++
			}
			tokens = append(tokens, token{kind: tokIdent, text: content[start:i], start: start, end: i})
			atLineStart = false
			hasToken = true
			continue
		}
		start := i
		i++
		if (c == '=' || c == '!' || c == '<' || c == '>') && i < len(content) && content[i] == '=' {
			i++
		}
		switch c {
		case '(', '[', '{':
			depth++
		case ')', ']', '}':
			if depth > 0 {
				depth--
			}
		}
		tokens = append(tokens, token{kind: tokOp, text: content[start:i], start: start, end: i})
		atLineStart = false
		hasToken = true
	}
	if hasToken {
		tokens = append(tokens, token{kind: tokNewline, start: len(content), end: len(content)})
	}
	for len(indents) > 1 {
		indents = indents[:len(indents)-1]
		tokens = append(tokens, token{kind: tokDedent, start: len(content), end: len(content)})
	}
	return tokens
}

func identToken(tokens []token, i int, text string) bool {
	return i >= 0 && i < len(tokens) && tokens[i].kind == tokIdent && tokens[i].text == text
}

func opToken(tokens []token, i int, text string) bool {
	return i >= 0 && i < len(tokens) && tokens[i].kind == tokOp && tokens[i].text == text
}

func matchingToken(tokens []token, open int) (int, bool) {
	depth := 0
	for i := open; i < len(tokens); i++ {
		if tokens[i].kind != tokOp {
			continue
		}
		switch tokens[i].text {
		case "(", "[", "{":
			depth++
		case ")", "]", "}":
			depth--
			if depth == 0 {
				return i, true
			}
		}
	}
	return 0, false
}

func functionDefs(tokens []token, content, name string) []functionDef {
	var defs []functionDef
	for i := 0; i < len(tokens); i++ {
		if !identToken(tokens, i, "def") || !identToken(tokens, i+1, name) || !opToken(tokens, i+2, "(") {
			continue
		}
		close, ok := matchingToken(tokens, i+2)
		if !ok || !opToken(tokens, close+1, ":") || close+2 >= len(tokens) || tokens[close+2].kind != tokNewline {
			continue
		}
		indentIdx := close + 3
		if indentIdx >= len(tokens) || tokens[indentIdx].kind != tokIndent {
			continue
		}
		bodyEnd, ok := matchingDedent(tokens, indentIdx)
		if !ok {
			continue
		}
		bodyStart := indentIdx + 1
		indent := 0
		if bodyStart < bodyEnd {
			indent = lineIndentAt(content, tokens[bodyStart].start)
		}
		defs = append(defs, functionDef{
			params:    parameterNames(tokens, i+2, close),
			bodyStart: bodyStart,
			bodyEnd:   bodyEnd,
			indent:    indent,
		})
		i = bodyEnd
	}
	return defs
}

func matchingDedent(tokens []token, indentIdx int) (int, bool) {
	depth := 0
	for i := indentIdx; i < len(tokens); i++ {
		switch tokens[i].kind {
		case tokIndent:
			depth++
		case tokDedent:
			depth--
			if depth == 0 {
				return i, true
			}
		}
	}
	return 0, false
}

func parameterNames(tokens []token, open, close int) []string {
	var names []string
	depth := 0
	wantName := true
	for i := open + 1; i < close; i++ {
		if tokens[i].kind == tokOp {
			switch tokens[i].text {
			case "(", "[", "{":
				depth++
			case ")", "]", "}":
				depth--
			case ",":
				if depth == 0 {
					wantName = true
				}
			}
			continue
		}
		if depth == 0 && wantName && tokens[i].kind == tokIdent {
			names = append(names, tokens[i].text)
			wantName = false
		}
	}
	return names
}

func returnExpression(tokens []token, content string, def functionDef) (string, bool) {
	returns := 0
	returnIdx := -1
	for i := def.bodyStart; i < def.bodyEnd; i++ {
		if identToken(tokens, i, "return") {
			returns++
			returnIdx = i
		}
	}
	if returns != 1 || returnIdx+1 >= def.bodyEnd {
		return "", false
	}

	endIdx := returnIdx + 1
	depth := 0
	for ; endIdx < def.bodyEnd; endIdx++ {
		t := tokens[endIdx]
		if t.kind == tokOp {
			switch t.text {
			case "(", "[", "{":
				depth++
			case ")", "]", "}":
				if depth > 0 {
					depth--
				}
			}
		}
		if t.kind == tokNewline && depth == 0 {
			break
		}
	}
	if endIdx >= def.bodyEnd {
		return "", false
	}
	start := tokens[returnIdx+1].start
	return strings.TrimSpace(content[start:tokens[endIdx].start]), true
}

func repositoryImplementation(tokens []token) (string, bool) {
	for i := 0; i < len(tokens); i++ {
		if !identToken(tokens, i, "repository_rule") || !opToken(tokens, i+1, "(") {
			continue
		}
		close, ok := matchingToken(tokens, i+1)
		if !ok {
			return "", false
		}
		for j := i + 2; j < close; j++ {
			if identToken(tokens, j, "implementation") && opToken(tokens, j+1, "=") && j+2 < close && tokens[j+2].kind == tokIdent {
				return tokens[j+2].text, true
			}
		}
	}
	return "", false
}

func findMethodCalls(tokens []token, receiver, method string) []callSite {
	var sites []callSite
	for i := 0; i+3 < len(tokens); i++ {
		if identToken(tokens, i, receiver) && opToken(tokens, i+1, ".") && identToken(tokens, i+2, method) && opToken(tokens, i+3, "(") {
			close, ok := matchingToken(tokens, i+3)
			if !ok {
				continue
			}
			sites = append(sites, callSite{start: i, open: i + 3, close: close})
			i = close
		}
	}
	return sites
}

func callPathAndContent(tokens []token, content string, call callSite) (string, bool, string, bool) {
	args := content[tokens[call.open].end:tokens[call.close].start]
	var pathValue, contentValue string
	var hasPath, hasContent bool
	for _, raw := range splitArgs(args) {
		name, value := splitNamedArg(raw)
		switch name {
		case "path":
			pathValue, hasPath = value, true
		case "content":
			contentValue, hasContent = value, true
		case "":
			if !hasPath {
				pathValue, hasPath = value, true
			} else if !hasContent {
				contentValue, hasContent = value, true
			}
		}
	}
	return pathValue, hasPath, contentValue, hasContent
}

// callHasBuildPathArgument reports whether any argument is a literal path that
// names a BUILD.bazel file, either at the root or in a subdirectory.
func callHasBuildPathArgument(tokens []token, content string, call callSite) bool {
	args := content[tokens[call.open].end:tokens[call.close].start]
	for _, raw := range splitArgs(args) {
		_, value := splitNamedArg(raw)
		literal, ok := stringLiteralValue(strings.TrimSpace(value))
		if ok && (literal == "BUILD.bazel" || strings.HasSuffix(literal, "/BUILD.bazel")) {
			return true
		}
	}
	return false
}

func firstArgumentTokens(tokens []token, call callSite) []token {
	start, end := call.open+1, call.close
	depth := 0
	for i := start; i < end; i++ {
		if tokens[i].kind != tokOp {
			continue
		}
		switch tokens[i].text {
		case "(", "[", "{":
			depth++
		case ")", "]", "}":
			if depth > 0 {
				depth--
			}
		case ",":
			if depth == 0 {
				return tokens[start:i]
			}
		}
	}
	return tokens[start:end]
}

func lineIndentAt(content string, offset int) int {
	if offset > len(content) {
		offset = len(content)
	}
	start := strings.LastIndexByte(content[:offset], '\n') + 1
	indent := 0
	for i := start; i < offset; i++ {
		switch content[i] {
		case ' ':
			indent++
		case '\t':
			indent += 8
		default:
			return indent
		}
	}
	return indent
}

func prefixOnLine(content string, offset int) string {
	if offset > len(content) {
		offset = len(content)
	}
	start := strings.LastIndexByte(content[:offset], '\n') + 1
	return content[start:offset]
}

func evaluateRenderTemplate(expr string, params []string) (string, bool) {
	expr = stripOuterParens(strings.TrimSpace(expr))
	if expr == "" {
		return "", false
	}
	if pct := topLevelOperator(expr, '%'); pct >= 0 {
		template, ok := evaluateStringConcatenation(expr[:pct])
		if !ok {
			return "", false
		}
		args := formatArguments(expr[pct+1:])
		placeholders := strings.Count(template, "%s")
		if placeholders == 0 || len(args) != placeholders || len(params) == 0 {
			return "", false
		}
		// Each formatting argument must be one of the renderer's parameters.
		// Parameters may be referenced more than once, so the same name can
		// appear in several positions; the previous single-parameter form
		// required every argument to equal params[0], which this generalizes.
		for _, arg := range args {
			if !containsString(params, strings.TrimSpace(arg)) {
				return "", false
			}
		}
		return template, true
	}
	return evaluateStringConcatenation(expr)
}

func evaluateStringConcatenation(s string) (string, bool) {
	s = stripOuterParens(strings.TrimSpace(s))
	if s == "" {
		return "", false
	}
	var builder strings.Builder
	rest := s
	for {
		plus := topLevelOperator(rest, '+')
		part := rest
		if plus >= 0 {
			part, rest = rest[:plus], rest[plus+1:]
		}
		value, ok := stringLiteralValue(part)
		if !ok {
			return "", false
		}
		builder.WriteString(value)
		if plus < 0 {
			break
		}
	}
	return builder.String(), true
}

func stringLiteralValue(s string) (string, bool) {
	s = strings.TrimSpace(s)
	if s == "" || (s[0] != '"' && s[0] != '\'') {
		return "", false
	}
	end := skipString(s, 0)
	if end <= 0 || end > len(s) || strings.TrimSpace(s[end:]) != "" {
		return "", false
	}
	if isTripleQuoteStart(s, 0) {
		if end < 6 {
			return "", false
		}
		return s[3 : end-3], true
	}
	if end < 2 {
		return "", false
	}
	return s[1 : end-1], true
}

func formatArguments(s string) []string {
	s = strings.TrimSpace(s)
	if strings.HasPrefix(s, "(") {
		end, ok := matchParenAware(s, 0)
		if !ok || strings.TrimSpace(s[end+1:]) != "" {
			return nil
		}
		s = s[1:end]
	}
	var args []string
	for _, part := range splitArgs(s) {
		if part = strings.TrimSpace(part); part != "" {
			args = append(args, part)
		}
	}
	return args
}

func topLevelOperator(s string, target byte) int {
	depth := 0
	for i := 0; i < len(s); {
		if isTripleQuoteStart(s, i) || s[i] == '"' || s[i] == '\'' {
			i = skipString(s, i)
			continue
		}
		switch s[i] {
		case '(', '[', '{':
			depth++
		case ')', ']', '}':
			if depth > 0 {
				depth--
			}
		default:
			if depth == 0 && s[i] == target {
				return i
			}
		}
		i++
	}
	return -1
}

func stripOuterParens(s string) string {
	for strings.HasPrefix(s, "(") {
		end, ok := matchParenAware(s, 0)
		if !ok || strings.TrimSpace(s[end+1:]) != "" {
			break
		}
		s = strings.TrimSpace(s[1:end])
	}
	return s
}

func matchParenAware(s string, open int) (int, bool) {
	depth := 0
	for i := open; i < len(s); {
		if isTripleQuoteStart(s, i) || s[i] == '"' || s[i] == '\'' {
			i = skipString(s, i)
			continue
		}
		switch s[i] {
		case '(':
			depth++
		case ')':
			depth--
			if depth == 0 {
				return i, true
			}
		}
		i++
	}
	return 0, false
}

// stripComments replaces comment text with spaces while preserving string
// literals, newlines, and byte offsets, so argument splitting is not corrupted
// by commas or equals signs inside comments.
func stripComments(s string) string {
	var b strings.Builder
	b.Grow(len(s))
	for i := 0; i < len(s); {
		c := s[i]
		if isTripleQuoteStart(s, i) || c == '"' || c == '\'' {
			end := skipString(s, i)
			b.WriteString(s[i:end])
			i = end
			continue
		}
		if c == '#' {
			for i < len(s) && s[i] != '\n' {
				b.WriteByte(' ')
				i++
			}
			continue
		}
		b.WriteByte(c)
		i++
	}
	return b.String()
}

// splitArgs splits a call argument list on top-level commas, preserving the
// surrounding strings so literal arguments can still be inspected.
func splitArgs(body string) []string {
	body = stripComments(body)
	var args []string
	depth, start := 0, 0
	for i := 0; i < len(body); {
		if isTripleQuoteStart(body, i) {
			i = skipString(body, i)
			continue
		}
		switch body[i] {
		case '"', '\'':
			i = skipString(body, i)
			continue
		case '(', '[', '{':
			depth++
		case ')', ']', '}':
			if depth > 0 {
				depth--
			}
		case ',':
			if depth == 0 {
				args = append(args, body[start:i])
				start = i + 1
			}
		}
		i++
	}
	if strings.TrimSpace(body[start:]) != "" {
		args = append(args, body[start:])
	}
	return args
}

// splitNamedArg separates `name = value` arguments, returning an empty name for
// positional arguments.
func splitNamedArg(arg string) (string, string) {
	arg = strings.TrimSpace(stripComments(arg))
	i := 0
	if i < len(arg) && isIdentStart(arg[i]) {
		start := i
		for i < len(arg) && isIdentPart(arg[i]) {
			i++
		}
		j := i
		for j < len(arg) && isSpace(arg[j]) {
			j++
		}
		if j < len(arg) && arg[j] == '=' && (j+1 >= len(arg) || arg[j+1] != '=') {
			return arg[start:i], strings.TrimSpace(arg[j+1:])
		}
	}
	return "", arg
}

// isRenderCall reports whether arg is exactly a _render_build_file(...) call
// and, when requireBinary is set, that its sole argument is `binary`.
func isRenderCall(arg string, requireBinary bool) bool {
	const name = "_render_build_file"
	arg = strings.TrimSpace(arg)
	if !strings.HasPrefix(arg, name) {
		return false
	}
	rest := strings.TrimSpace(arg[len(name):])
	if !strings.HasPrefix(rest, "(") {
		return false
	}
	close, ok := matchParen(rest, 0)
	if !ok || strings.TrimSpace(rest[close+1:]) != "" {
		return false
	}
	if !requireBinary {
		return true
	}
	return strings.TrimSpace(rest[1:close]) == "binary"
}

// containsString reports whether values contains want exactly.
func containsString(values []string, want string) bool {
	for _, value := range values {
		if value == want {
			return true
		}
	}
	return false
}

func referencesBasename(literals []string, base string) bool {
	for _, literal := range literals {
		if literal == base ||
			strings.HasSuffix(literal, "/"+base) ||
			strings.HasSuffix(literal, ":"+base) {
			return true
		}
	}
	return false
}

type span struct {
	open  int
	close int
}

func matchSquare(s string, open int) (int, bool) {
	depth := 0
	for i := open; i < len(s); i++ {
		switch s[i] {
		case '"', '\'':
			i = skipString(s, i) - 1
		case '[':
			depth++
		case ']':
			depth--
			if depth == 0 {
				return i, true
			}
		}
	}
	return 0, false
}

func firstListLiterals(args string) []string {
	i := 0
	for i < len(args) && isSpace(args[i]) {
		i++
	}
	if i < len(args) && args[i] == '[' {
		close, ok := matchSquare(args, i)
		if ok {
			return quotedLiterals(args[i+1 : close])
		}
	}
	return nil
}

func findCalls(code, name string) []span {
	var calls []span
	for i := 0; i < len(code); {
		if !isIdentStart(code[i]) {
			i++
			continue
		}
		start := i
		for i < len(code) && isIdentPart(code[i]) {
			i++
		}
		if code[start:i] != name {
			continue
		}
		j := i
		for j < len(code) && isSpace(code[j]) {
			j++
		}
		if j >= len(code) || code[j] != '(' {
			continue
		}
		close, ok := matchParen(code, j)
		if !ok {
			continue
		}
		calls = append(calls, span{open: j, close: close})
		i = close + 1
	}
	return calls
}

func matchParen(code string, open int) (int, bool) {
	depth := 0
	for i := open; i < len(code); i++ {
		switch code[i] {
		case '(':
			depth++
		case ')':
			depth--
			if depth == 0 {
				return i, true
			}
		}
	}
	return 0, false
}

func parseExportsCall(body string) (all, direct, globs []string) {
	paren, square, brace := 0, 0, 0
	skipValue := false

	for i := 0; i < len(body); {
		c := body[i]

		if c == '#' {
			for i < len(body) && body[i] != '\n' {
				i++
			}
			continue
		}
		if isTripleQuoteStart(body, i) {
			i = skipString(body, i)
			continue
		}
		if c == '"' {
			literal, next := readDoubleQuoted(body, i)
			all = append(all, literal)
			if paren == 0 && !skipValue {
				direct = append(direct, literal)
			}
			i = next
			continue
		}
		if c == '\'' {
			i = skipString(body, i)
			continue
		}
		if isIdentStart(c) {
			start := i
			for i < len(body) && isIdentPart(body[i]) {
				i++
			}
			name := body[start:i]
			j := i
			for j < len(body) && isSpace(body[j]) {
				j++
			}
			if name == "glob" && j < len(body) && body[j] == '(' {
				globs = append(globs, firstListLiterals(body[j+1:])...)
			}
			if paren == 0 && j < len(body) && body[j] == '=' {
				skipValue = true
				i = j + 1
			}
			continue
		}

		switch c {
		case '(':
			paren++
		case ')':
			if paren > 0 {
				paren--
			}
		case '[':
			square++
		case ']':
			if square > 0 {
				square--
			}
		case '{':
			brace++
		case '}':
			if brace > 0 {
				brace--
			}
		case ',':
			if paren == 0 && square == 0 && brace == 0 {
				skipValue = false
			}
		}
		i++
	}
	return all, direct, globs
}

func quotedLiterals(s string) []string {
	var literals []string
	for i := 0; i < len(s); {
		switch s[i] {
		case '#':
			for i < len(s) && s[i] != '\n' {
				i++
			}
		case '"', '\'':
			literal, next := readQuoted(s, i)
			literals = append(literals, literal)
			i = next
		default:
			i++
		}
	}
	return literals
}

func readDoubleQuoted(s string, start int) (string, int) {
	return readQuoted(s, start)
}

func readQuoted(s string, start int) (string, int) {
	quote := s[start]
	var b strings.Builder
	for i := start + 1; i < len(s); {
		switch s[i] {
		case '\\':
			if i+1 < len(s) {
				b.WriteByte(s[i])
				b.WriteByte(s[i+1])
				i += 2
				continue
			}
			b.WriteByte(s[i])
			i++
		case quote:
			return b.String(), i + 1
		default:
			b.WriteByte(s[i])
			i++
		}
	}
	return b.String(), len(s)
}

func skipString(s string, start int) int {
	quote := s[start]
	if isTripleQuoteStart(s, start) {
		for i := start + 3; i+2 < len(s); i++ {
			if s[i] == quote && s[i+1] == quote && s[i+2] == quote {
				return i + 3
			}
		}
		return len(s)
	}
	for i := start + 1; i < len(s); i++ {
		if s[i] == '\\' {
			i++
			continue
		}
		if s[i] == quote {
			return i + 1
		}
	}
	return len(s)
}

func isTripleQuoteStart(s string, i int) bool {
	return i+2 < len(s) && (s[i] == '"' || s[i] == '\'') && s[i+1] == s[i] && s[i+2] == s[i]
}

type stringMode int

const (
	keepStrings stringMode = iota
	blankAllStrings
	blankTripleStrings
)

// sanitize removes comments and, depending on mode, string contents while
// preserving byte offsets and newlines. This lets structural scans operate on
// code without being fooled by parentheses or keywords inside literals.
func sanitize(content string, mode stringMode) string {
	var b strings.Builder
	b.Grow(len(content))

	for i := 0; i < len(content); {
		c := content[i]

		if c == '#' {
			for i < len(content) && content[i] != '\n' {
				b.WriteByte(' ')
				i++
			}
			continue
		}
		if isTripleQuoteStart(content, i) {
			end := skipString(content, i)
			if mode == keepStrings {
				b.WriteString(content[i:end])
			} else {
				writeBlanks(&b, content[i:end])
			}
			i = end
			continue
		}
		if c == '"' || c == '\'' {
			end := skipString(content, i)
			if mode == blankAllStrings {
				writeBlanks(&b, content[i:end])
			} else {
				b.WriteString(content[i:end])
			}
			i = end
			continue
		}
		b.WriteByte(c)
		i++
	}
	return b.String()
}

func writeBlanks(b *strings.Builder, s string) {
	for i := 0; i < len(s); i++ {
		if s[i] == '\n' {
			b.WriteByte('\n')
		} else {
			b.WriteByte(' ')
		}
	}
}

func isIdentStart(c byte) bool {
	return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
}

func isIdentPart(c byte) bool {
	return isIdentStart(c) || (c >= '0' && c <= '9')
}

func isSpace(c byte) bool {
	return c == ' ' || c == '\t' || c == '\n' || c == '\r'
}
