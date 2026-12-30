package pathscope

import (
	"errors"
	"testing"
)

func TestValidateRoot(t *testing.T) {
	cases := []struct {
		raw        string
		wantNorm   string
		wantErr    error
	}{
		{`D:\Data\Projects`, `d:/data/projects`, nil},
		{`C:/Users/Alice/`, `c:/users/alice`, nil},
		{`/srv/renamehub/data`, `/srv/renamehub/data`, nil},
		{`/`, `/`, nil},
		{`\\fileserver\share\docs`, `//fileserver/share/docs`, nil},
		{`D:\Data\..\Windows`, ``, ErrTraversal},
		{`../data`, ``, ErrNotAbsolute},
		{`relative/path`, ``, ErrNotAbsolute},
		{`   `, ``, ErrEmpty},
		{`D:\Data` + "\x00", ``, ErrInvalid},
	}
	for _, testCase := range cases {
		display, normalized, err := ValidateRoot(testCase.raw)
		if testCase.wantErr != nil {
			if !errors.Is(err, testCase.wantErr) {
				t.Errorf("ValidateRoot(%q): expected %v, got %v", testCase.raw, testCase.wantErr, err)
			}
			continue
		}
		if err != nil {
			t.Errorf("ValidateRoot(%q): unexpected error %v", testCase.raw, err)
			continue
		}
		if normalized != testCase.wantNorm {
			t.Errorf("ValidateRoot(%q): normalized=%q, want %q", testCase.raw, normalized, testCase.wantNorm)
		}
		if display == "" {
			t.Errorf("ValidateRoot(%q): empty display", testCase.raw)
		}
	}
}

func TestWithinBoundaries(t *testing.T) {
	cases := []struct {
		target string
		root   string
		want   bool
	}{
		{`D:\Data`, `D:\Data`, true},
		{`D:\Data\Sub\File.txt`, `D:\Data`, true},
		{`D:\Data2\File.txt`, `D:\Data`, false},
		{`d:\data\sub`, `D:\DATA`, true},
		{`/srv/data/file`, `/srv/data`, true},
		{`/srv/data2/file`, `/srv/data`, false},
		{`/srv/data`, `/`, true},
		{`/srv/../etc/passwd`, `/srv`, false},
	}
	for _, testCase := range cases {
		target, targetErr := Normalize(testCase.target)
		if targetErr != nil {
			// Traversal inputs are rejected before matching; they must never be
			// considered within any root.
			if testCase.want {
				t.Errorf("Normalize(%q) unexpectedly failed: %v", testCase.target, targetErr)
			}
			continue
		}
		root, rootErr := Normalize(testCase.root)
		if rootErr != nil {
			t.Fatalf("Normalize root %q: %v", testCase.root, rootErr)
		}
		if got := Within(target, root); got != testCase.want {
			t.Errorf("Within(%q, %q) = %v, want %v", testCase.target, testCase.root, got, testCase.want)
		}
	}
}

func TestCheckAndCheckAll(t *testing.T) {
	roots := []string{`D:\Data`, `/srv/renamehub`}
	if result, err := Check(`D:\Data\a.txt`, roots); err != nil || !result.Allowed || result.MatchedRoot != `D:\Data` {
		t.Fatalf("expected allowed result, got %+v err=%v", result, err)
	}
	if result, err := Check(`D:\Other\a.txt`, roots); err != nil || result.Allowed {
		t.Fatalf("expected denied result, got %+v err=%v", result, err)
	}
	if _, err := Check(`D:\Data\..\Secret`, roots); !errors.Is(err, ErrTraversal) {
		t.Fatalf("expected traversal error, got %v", err)
	}
	// Empty roots mean unrestricted.
	if result, err := Check(`/anything`, nil); err != nil || !result.Allowed {
		t.Fatalf("empty roots should allow any absolute path, got %+v err=%v", result, err)
	}
	denied, err := CheckAll([]string{`D:\Data\ok.txt`, `/etc/passwd`}, roots)
	if err != nil || denied == nil || denied.Path != "/etc/passwd" {
		t.Fatalf("expected /etc/passwd to be denied, got %+v err=%v", denied, err)
	}
	if denied, err := CheckAll([]string{`D:\Data\ok.txt`}, roots); err != nil || denied != nil {
		t.Fatalf("expected all allowed, got %+v err=%v", denied, err)
	}
}

func TestValidateRootsDeduplicates(t *testing.T) {
	roots, err := ValidateRoots([]string{`D:\Data`, `d:\data`, `/srv/a`, `D:\Data\Sub`})
	if err != nil {
		t.Fatalf("ValidateRoots: %v", err)
	}
	if len(roots) != 3 {
		t.Fatalf("expected 3 deduplicated roots, got %v", roots)
	}
}
