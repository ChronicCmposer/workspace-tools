package main

import (
	"strings"

	"go.starlark.net/syntax"

	starlark "workspace-tools/third_party/starlark-go"
)

// parseStarlarkSource parses Starlark source into its syntax tree. Keeping this
// wrapper in one place makes every caller use the same dialect and parser.
func parseStarlarkSource(src string) (*syntax.File, error) {
	return starlark.Parse(src)
}

// walkSyntaxNodes visits every non-nil node in the tree. syntax.Walk signals the
// end of a node's children with a nil visit, which is skipped here.
func walkSyntaxNodes(file *syntax.File, visit func(syntax.Node)) {
	syntax.Walk(file, func(node syntax.Node) bool {
		if node != nil {
			visit(node)
		}
		return true
	})
}

// syntaxCalls returns every call expression in the file, including nested calls.
func syntaxCalls(file *syntax.File) []*syntax.CallExpr {
	var calls []*syntax.CallExpr
	walkSyntaxNodes(file, func(node syntax.Node) {
		if call, ok := node.(*syntax.CallExpr); ok {
			calls = append(calls, call)
		}
	})
	return calls
}

// dottedName renders an identifier or dotted selector as a single exact name,
// such as "ctx.read" or "json.decode". Anything more complex yields "".
func dottedName(expr syntax.Expr) string {
	switch node := expr.(type) {
	case *syntax.Ident:
		return node.Name
	case *syntax.ParenExpr:
		return dottedName(node.X)
	case *syntax.DotExpr:
		prefix := dottedName(node.X)
		if prefix == "" {
			return ""
		}
		return prefix + "." + node.Name.Name
	default:
		return ""
	}
}

// findSyntaxCalls returns calls whose callee resolves to exactly name. A prefix
// such as "ctx.read_file" never matches "ctx.read".
func findSyntaxCalls(file *syntax.File, name string) []*syntax.CallExpr {
	var matches []*syntax.CallExpr
	for _, call := range syntaxCalls(file) {
		if dottedName(call.Fn) == name {
			matches = append(matches, call)
		}
	}
	return matches
}

// hasSyntaxCall reports whether the file contains a call to exactly name.
func hasSyntaxCall(file *syntax.File, name string) bool {
	return len(findSyntaxCalls(file, name)) > 0
}

// namedArgument returns the value expression of a named argument in a call.
func namedArgument(call *syntax.CallExpr, name string) (syntax.Expr, bool) {
	for _, arg := range call.Args {
		key, value, ok := namedArgumentPair(arg)
		if ok && key == name {
			return value, true
		}
	}
	return nil, false
}

// namedArguments maps each named argument to its value, keeping the first
// occurrence so duplicate keywords cannot silently override the check.
func namedArguments(call *syntax.CallExpr) map[string]syntax.Expr {
	arguments := make(map[string]syntax.Expr)
	for _, arg := range call.Args {
		name, value, ok := namedArgumentPair(arg)
		if !ok {
			continue
		}
		if _, exists := arguments[name]; !exists {
			arguments[name] = value
		}
	}
	return arguments
}

// namedArgumentPair decodes a `name = value` argument node.
func namedArgumentPair(arg syntax.Expr) (string, syntax.Expr, bool) {
	binary, ok := arg.(*syntax.BinaryExpr)
	if !ok || binary.Op != syntax.EQ {
		return "", nil, false
	}
	ident, ok := binary.X.(*syntax.Ident)
	if !ok {
		return "", nil, false
	}
	return ident.Name, binary.Y, true
}

// unwrapParens removes redundant parentheses around an expression.
func unwrapParens(expr syntax.Expr) syntax.Expr {
	for {
		paren, ok := expr.(*syntax.ParenExpr)
		if !ok {
			return expr
		}
		expr = paren.X
	}
}

// stringLiteral returns the value of a string literal expression.
func stringLiteral(expr syntax.Expr) (string, bool) {
	literal, ok := unwrapParens(expr).(*syntax.Literal)
	if !ok || literal.Token != syntax.STRING {
		return "", false
	}
	value, ok := literal.Value.(string)
	return value, ok
}

// stringList returns the values of a list whose elements are all string
// literals.
func stringList(expr syntax.Expr) ([]string, bool) {
	list, ok := unwrapParens(expr).(*syntax.ListExpr)
	if !ok {
		return nil, false
	}
	values := make([]string, 0, len(list.List))
	for _, item := range list.List {
		value, ok := stringLiteral(item)
		if !ok {
			return nil, false
		}
		values = append(values, value)
	}
	return values, true
}

// listContainsString reports whether expr is a literal list containing want.
func listContainsString(expr syntax.Expr, want string) bool {
	values, ok := stringList(expr)
	if !ok {
		return false
	}
	for _, value := range values {
		if value == want {
			return true
		}
	}
	return false
}

// fileContainsUnresolvedToken scans string and bytes literal values for an
// unresolved {{...}} template token.
func fileContainsUnresolvedToken(file *syntax.File) bool {
	found := false
	walkSyntaxNodes(file, func(node syntax.Node) {
		literal, ok := node.(*syntax.Literal)
		if !ok || (literal.Token != syntax.STRING && literal.Token != syntax.BYTES) {
			return
		}
		if value, ok := literal.Value.(string); ok && hasUnresolvedToken(value) {
			found = true
		}
	})
	return found
}

// hasUnresolvedToken reports whether value contains a {{...}} token whose body
// has no intervening closing brace, matching the historical token shape.
func hasUnresolvedToken(value string) bool {
	for offset := 0; offset < len(value); {
		start := strings.Index(value[offset:], "{{")
		if start < 0 {
			return false
		}
		start += offset
		rest := value[start+2:]
		end := strings.Index(rest, "}}")
		if end < 0 {
			return false
		}
		if !strings.Contains(rest[:end], "}") {
			return true
		}
		offset = start + 2
	}
	return false
}

// srcsPatterns interprets a srcs value as either a literal list or a glob(...)
// call, returning the include/exclude patterns and whether a glob was used.
func srcsPatterns(expr syntax.Expr) (includes, excludes []string, hasGlob, ok bool) {
	switch node := unwrapParens(expr).(type) {
	case *syntax.ListExpr:
		values, ok := stringList(node)
		if !ok {
			return nil, nil, false, false
		}
		return values, nil, false, true
	case *syntax.CallExpr:
		if dottedName(node.Fn) != "glob" {
			return nil, nil, false, false
		}
		// Bazel's glob signature is glob(include, exclude=[], ...), so map the
		// first two positional arguments by index. Any further positional
		// arguments are not include patterns and are ignored.
		positional := 0
		for _, arg := range node.Args {
			name, value, isNamed := namedArgumentPair(arg)
			if !isNamed {
				value = arg
				switch positional {
				case 0:
					name = "include"
				case 1:
					name = "exclude"
				default:
					positional++
					continue
				}
				positional++
			}
			if name != "include" && name != "exclude" {
				continue
			}
			patterns, isList := stringList(value)
			if !isList {
				return nil, nil, true, false
			}
			if name == "exclude" {
				excludes = append(excludes, patterns...)
			} else {
				includes = append(includes, patterns...)
			}
		}
		return includes, excludes, true, true
	default:
		return nil, nil, false, false
	}
}
