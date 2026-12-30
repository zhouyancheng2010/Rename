// Package approval holds the four-eyes approval policy shared by the HTTP
// handlers and the store: action names, plan hashing and high-risk detection.
package approval

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"strings"
)

const (
	// ActionHighRiskTask is the approval action required before a high-risk
	// task may be queued.
	ActionHighRiskTask = "high_risk_task"
	// ActionRetentionCleanup is the approval action required before retention
	// cleanup physically deletes records.
	ActionRetentionCleanup = "retention_cleanup"
	// ActionBackupRestore is the approval action required for a four-eyes
	// metadata restore. The approval target_path must be the backup id.
	ActionBackupRestore = "backup_restore"
)

// Status values for approvals.
const (
	StatusPending  = "pending"
	StatusApproved = "approved"
	StatusRejected = "rejected"
	StatusExpired  = "expired"
)

type planMaterial struct {
	Action     string          `json:"action"`
	TargetPath string          `json:"target_path"`
	Payload    json.RawMessage `json:"payload"`
}

// ComputePlanHash binds an approval to the exact plan it authorised. The
// payload is canonicalised (object keys sorted) so semantically identical
// plans produce the same hash; any change to the action, target path or
// payload produces a different hash and invalidates the approval.
func ComputePlanHash(action, targetPath string, payload json.RawMessage) string {
	material := planMaterial{
		Action:     strings.TrimSpace(action),
		TargetPath: strings.TrimSpace(targetPath),
		Payload:    canonicalPayload(payload),
	}
	encoded, err := json.Marshal(material)
	if err != nil {
		// The material only contains strings and JSON, so this cannot fail.
		panic("encode approval plan material: " + err.Error())
	}
	digest := sha256.Sum256(encoded)
	return hex.EncodeToString(digest[:])
}

func canonicalPayload(payload json.RawMessage) json.RawMessage {
	trimmed := bytes.TrimSpace(payload)
	if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
		return nil
	}
	var decoded any
	if err := json.Unmarshal(trimmed, &decoded); err != nil {
		// Store callers validate JSON before hashing; fall back to the raw
		// bytes so a malformed payload can never silently hash like a valid one.
		return append(json.RawMessage(nil), trimmed...)
	}
	encoded, err := json.Marshal(decoded)
	if err != nil {
		return append(json.RawMessage(nil), trimmed...)
	}
	return encoded
}

// IsHighRisk reports whether a task plan must be approved before execution.
// Explicit risk markers win; otherwise the payload is inspected for
// destructive or scripted operations.
func IsHighRisk(riskLevel string, requiresApproval bool, payload json.RawMessage) bool {
	if requiresApproval {
		return true
	}
	switch strings.ToLower(strings.TrimSpace(riskLevel)) {
	case "high", "critical":
		return true
	}
	trimmed := bytes.TrimSpace(payload)
	if len(trimmed) == 0 {
		return false
	}
	var decoded map[string]any
	if err := json.Unmarshal(trimmed, &decoded); err != nil {
		return false
	}
	if truthy(decoded["overwrite"]) || truthy(decoded["delete"]) || truthy(decoded["remove"]) {
		return true
	}
	if script, exists := decoded["script"]; exists && script != nil {
		switch value := script.(type) {
		case string:
			if strings.TrimSpace(value) != "" {
				return true
			}
		case bool:
			if value {
				return true
			}
		case map[string]any:
			if len(value) > 0 {
				return true
			}
		case []any:
			if len(value) > 0 {
				return true
			}
		default:
			return true
		}
	}
	if operation, ok := decoded["operation"].(string); ok {
		switch strings.ToLower(strings.TrimSpace(operation)) {
		case "delete", "overwrite", "script", "remove":
			return true
		}
	}
	return false
}

func truthy(value any) bool {
	switch typed := value.(type) {
	case bool:
		return typed
	case string:
		switch strings.ToLower(strings.TrimSpace(typed)) {
		case "true", "1", "yes":
			return true
		}
	}
	return false
}
