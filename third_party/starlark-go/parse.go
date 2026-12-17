// Package starlark parses Starlark source into a syntax tree.
package starlark

import (
	"fmt"

	"go.starlark.net/syntax"
)

// sourceName is the filename recorded in positions and errors. Parse accepts
// only source text, so there is no real file name to report.
const sourceName = "<input>"

// Parse parses src as a Starlark file and returns its syntax tree.
//
// The parser uses the default (strict) Starlark dialect and retains comments.
// It returns a nil tree and a non-nil error if src is not valid Starlark.
func Parse(src string) (*syntax.File, error) {
	file, err := (&syntax.FileOptions{}).Parse(sourceName, src, syntax.RetainComments)
	if err != nil {
		return nil, fmt.Errorf("parse starlark: %w", err)
	}
	return file, nil
}
