package approval

import (
	"encoding/json"
	"testing"
)

func TestComputePlanHashBindsPlan(t *testing.T) {
	payloadA := json.RawMessage(`{"overwrite":true,"target":"a"}`)
	payloadB := json.RawMessage(`{"target":"a","overwrite":true}`)
	hashA := ComputePlanHash(ActionHighRiskTask, `D:\Data`, payloadA)
	hashB := ComputePlanHash(ActionHighRiskTask, `D:\Data`, payloadB)
	if hashA != hashB {
		t.Fatalf("payload key order must not change the plan hash: %s != %s", hashA, hashB)
	}
	if hashA == ComputePlanHash(ActionHighRiskTask, `D:\Other`, payloadA) {
		t.Fatal("changing target_path must change the plan hash")
	}
	if hashA == ComputePlanHash(ActionRetentionCleanup, `D:\Data`, payloadA) {
		t.Fatal("changing action must change the plan hash")
	}
	if hashA == ComputePlanHash(ActionHighRiskTask, `D:\Data`, json.RawMessage(`{"overwrite":false,"target":"a"}`)) {
		t.Fatal("changing payload must change the plan hash")
	}
	// Empty payload hashes as null and is stable.
	if ComputePlanHash(ActionRetentionCleanup, "", nil) != ComputePlanHash(ActionRetentionCleanup, "", json.RawMessage(`null`)) {
		t.Fatal("nil and null payloads should hash identically")
	}
	if len(hashA) != 64 {
		t.Fatalf("expected sha256 hex length 64, got %d", len(hashA))
	}
}

func TestIsHighRisk(t *testing.T) {
	cases := []struct {
		name             string
		riskLevel        string
		requiresApproval bool
		payload          string
		want             bool
	}{
		{"plain rename", "", false, `{"operation":"rename","paths":["D:\\a"]}`, false},
		{"explicit risk", "high", false, `{}`, true},
		{"explicit requires approval", "", true, `{}`, true},
		{"overwrite flag", "", false, `{"overwrite":true}`, true},
		{"delete flag", "", false, `{"delete":true}`, true},
		{"script text", "", false, `{"script":"rm -rf /"}`, true},
		{"script empty", "", false, `{"script":""}`, false},
		{"operation delete", "", false, `{"operation":"delete"}`, true},
		{"operation overwrite", "", false, `{"operation":"OVERWRITE"}`, true},
		{"operation move", "", false, `{"operation":"move"}`, false},
		{"invalid payload", "", false, `not-json`, false},
	}
	for _, testCase := range cases {
		t.Run(testCase.name, func(t *testing.T) {
			got := IsHighRisk(testCase.riskLevel, testCase.requiresApproval, json.RawMessage(testCase.payload))
			if got != testCase.want {
				t.Fatalf("IsHighRisk() = %v, want %v", got, testCase.want)
			}
		})
	}
}
