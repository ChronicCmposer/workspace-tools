package starlark_test

import (
	"testing"

	"go.starlark.net/syntax"

	starlark "workspace-tools/third_party/starlark-go"
)

func TestParseAssignment(t *testing.T) {
	file, err := starlark.Parse("x = 1\n")
	if err != nil {
		t.Fatalf("Parse() error = %v", err)
	}
	if file.Path != "<input>" {
		t.Errorf("Path = %q, want %q", file.Path, "<input>")
	}
	if len(file.Stmts) != 1 {
		t.Fatalf("len(Stmts) = %d, want 1", len(file.Stmts))
	}
	assign, ok := file.Stmts[0].(*syntax.AssignStmt)
	if !ok {
		t.Fatalf("Stmts[0] = %T, want *syntax.AssignStmt", file.Stmts[0])
	}
	if _, ok := assign.LHS.(*syntax.Ident); !ok {
		t.Errorf("LHS = %T, want *syntax.Ident", assign.LHS)
	}
}

func TestParseRetainsComments(t *testing.T) {
	file, err := starlark.Parse("# hello\nx = 1\n")
	if err != nil {
		t.Fatalf("Parse() error = %v", err)
	}
	if len(file.Stmts) != 1 {
		t.Fatalf("len(Stmts) = %d, want 1", len(file.Stmts))
	}
	comments := file.Stmts[0].Comments()
	if comments == nil || len(comments.Before) != 1 {
		t.Fatalf("Stmts[0].Comments().Before = %v, want one comment", comments)
	}
	if comments.Before[0].Text != "# hello" {
		t.Errorf("comment text = %q, want %q", comments.Before[0].Text, "# hello")
	}
}

func TestParseError(t *testing.T) {
	file, err := starlark.Parse("x =\n")
	if err == nil {
		t.Fatal("Parse() error = nil, want non-nil")
	}
	if file != nil {
		t.Errorf("Parse() file = %v, want nil", file)
	}
}

func TestParseEmpty(t *testing.T) {
	file, err := starlark.Parse("")
	if err != nil {
		t.Fatalf("Parse() error = %v", err)
	}
	if len(file.Stmts) != 0 {
		t.Errorf("len(Stmts) = %d, want 0", len(file.Stmts))
	}
}
