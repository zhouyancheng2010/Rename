// Package pathscope validates and enforces filesystem path scopes (roots) for
// RenameHub users and agents. Roots are absolute paths; a target path is
// allowed when it equals a root or is a descendant of one. Both POSIX and
// Windows path forms are accepted because the control plane may run in a Linux
// container while managing Windows endpoints.
package pathscope

import (
	"errors"
	"strings"
)

const (
	// MaxRoots is the maximum number of roots accepted per user or agent.
	MaxRoots = 100
	// MaxPathLength bounds a single path or root.
	MaxPathLength = 1024
)

var (
	// ErrEmpty is returned for an empty path.
	ErrEmpty = errors.New("path is empty")
	// ErrNotAbsolute is returned when a path is not absolute.
	ErrNotAbsolute = errors.New("path must be absolute")
	// ErrTraversal is returned when a path contains a ".." segment.
	ErrTraversal = errors.New("path must not contain '..' segments")
	// ErrInvalid is returned for control characters or other malformed input.
	ErrInvalid = errors.New("path is invalid")
)

// ValidateRoot validates one configured root and returns the trimmed display
// value together with its normalized comparison form.
func ValidateRoot(raw string) (display string, normalized string, err error) {
	display = strings.TrimSpace(raw)
	if display == "" {
		return "", "", ErrEmpty
	}
	if len(display) > MaxPathLength {
		return "", "", ErrInvalid
	}
	normalized, err = Normalize(display)
	if err != nil {
		return "", "", err
	}
	return display, normalized, nil
}

// ValidateRoots validates a list of roots, rejecting invalid entries and
// duplicates. It returns the trimmed display values in input order.
func ValidateRoots(raw []string) ([]string, error) {
	if len(raw) > MaxRoots {
		return nil, ErrInvalid
	}
	seen := make(map[string]struct{}, len(raw))
	roots := make([]string, 0, len(raw))
	for _, entry := range raw {
		display, normalized, err := ValidateRoot(entry)
		if err != nil {
			return nil, err
		}
		if _, exists := seen[normalized]; exists {
			continue
		}
		seen[normalized] = struct{}{}
		roots = append(roots, display)
	}
	return roots, nil
}

// Normalize returns a canonical comparison form for an absolute path. POSIX
// paths are cleaned and kept case-sensitive; Windows drive and UNC paths are
// lower-cased because NTFS is case-insensitive. Relative paths and any path
// containing a ".." segment are rejected.
func Normalize(raw string) (string, error) {
	value := strings.TrimSpace(raw)
	if value == "" {
		return "", ErrEmpty
	}
	if len(value) > MaxPathLength {
		return "", ErrInvalid
	}
	for _, character := range value {
		if character < 0x20 || character == 0x7f {
			return "", ErrInvalid
		}
	}
	slashed := strings.ReplaceAll(value, "\\", "/")

	// Windows drive form: C:/...
	if len(slashed) >= 3 && isASCIILetter(slashed[0]) && slashed[1] == ':' && slashed[2] == '/' {
		drive := strings.ToLower(slashed[:2])
		rest, err := cleanSegments(slashed[3:])
		if err != nil {
			return "", err
		}
		if rest == "" {
			return drive + "/", nil
		}
		return drive + "/" + strings.ToLower(rest), nil
	}

	// UNC form: //server/share[/...]
	if strings.HasPrefix(slashed, "//") {
		rest, err := cleanSegments(slashed[2:])
		if err != nil {
			return "", err
		}
		segments := strings.Split(rest, "/")
		if rest == "" || len(segments) < 2 || segments[0] == "" || segments[1] == "" {
			return "", ErrNotAbsolute
		}
		return "//" + strings.ToLower(rest), nil
	}

	// POSIX form: /...
	if strings.HasPrefix(slashed, "/") {
		rest, err := cleanSegments(slashed[1:])
		if err != nil {
			return "", err
		}
		if rest == "" {
			return "/", nil
		}
		return "/" + rest, nil
	}
	return "", ErrNotAbsolute
}

// cleanSegments collapses separators, resolves "." segments, rejects ".." and
// returns the joined remainder without leading or trailing slashes.
func cleanSegments(rest string) (string, error) {
	parts := strings.Split(rest, "/")
	cleaned := make([]string, 0, len(parts))
	for _, part := range parts {
		switch part {
		case "", ".":
			continue
		case "..":
			return "", ErrTraversal
		default:
			cleaned = append(cleaned, part)
		}
	}
	return strings.Join(cleaned, "/"), nil
}

func isASCIILetter(character byte) bool {
	return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')
}

// Within reports whether normalized target is equal to or below normalized
// root. Both arguments must already be normalized with Normalize.
func Within(normalizedTarget, normalizedRoot string) bool {
	if normalizedTarget == "" || normalizedRoot == "" {
		return false
	}
	if normalizedTarget == normalizedRoot {
		return true
	}
	if normalizedRoot == "/" {
		return strings.HasPrefix(normalizedTarget, "/")
	}
	return strings.HasPrefix(normalizedTarget, normalizedRoot+"/")
}

// CheckResult describes a path-scope decision.
type CheckResult struct {
	Path       string `json:"path"`
	Normalized string `json:"normalized_path"`
	Allowed    bool   `json:"allowed"`
	MatchedRoot string `json:"matched_root,omitempty"`
}

// Check validates rawPath and decides whether it falls within roots. An empty
// roots list means "unrestricted" and allows every valid absolute path.
func Check(rawPath string, roots []string) (CheckResult, error) {
	normalized, err := Normalize(rawPath)
	if err != nil {
		return CheckResult{Path: rawPath}, err
	}
	result := CheckResult{Path: strings.TrimSpace(rawPath), Normalized: normalized}
	if len(roots) == 0 {
		result.Allowed = true
		return result, nil
	}
	for _, root := range roots {
		normalizedRoot, normalizeErr := Normalize(root)
		if normalizeErr != nil {
			continue
		}
		if Within(normalized, normalizedRoot) {
			result.Allowed = true
			result.MatchedRoot = root
			return result, nil
		}
	}
	return result, nil
}

// CheckAll validates every path against roots and returns the first path that
// is out of scope together with its result. Invalid paths return an error.
func CheckAll(paths []string, roots []string) (denied *CheckResult, err error) {
	for _, path := range paths {
		result, checkErr := Check(path, roots)
		if checkErr != nil {
			return nil, checkErr
		}
		if !result.Allowed {
			copy := result
			return &copy, nil
		}
	}
	return nil, nil
}
