package httpapi

import (
	"log/slog"
	"net/http"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// handleAuditVerify walks the append-only audit hash chain and reports whether
// it is intact together with the first anomalous position, if any.
func (s *Server) handleAuditVerify(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor); !ok {
		return
	}
	result, err := s.store.VerifyAuditChain(r.Context())
	if err != nil {
		slog.Error("audit chain verification failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not verify audit chain")
		return
	}
	writeOK(w, map[string]any{
		"valid":               result.Valid,
		"total":               result.Total,
		"verified":            result.Verified,
		"head_hash":           result.HeadHash,
		"first_invalid_id":    result.FirstInvalidID,
		"first_invalid_index": result.FirstInvalidIndex,
		"reason":              result.Reason,
		"algorithm":           "sha256",
		"genesis_hash":        store.GenesisAuditHash,
		"checked_at":          s.nowTime().Format(time.RFC3339),
	})
}
