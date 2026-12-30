package httpapi

import (
	"log/slog"
	"net/http"
)

// WebAuthn support in this release is limited to the data model and a
// read-only API: credentials are stored in webauthn_credentials and listed
// here, but registration/assertion verification (CBOR/attestation parsing,
// challenge management) is not implemented yet. The API says so explicitly so
// clients never mistake it for a working second factor.
const webAuthnNotImplementedNote = "WebAuthn/passkey verification is not implemented in this release; only the credential data model and read-only listing are available. Use TOTP or recovery codes as the second factor."

func (s *Server) handleWebAuthn(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	credentials, err := s.store.ListWebAuthnCredentials(r.Context(), user.ID)
	if err != nil {
		slog.Error("listing webauthn credentials failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not list WebAuthn credentials")
		return
	}
	payload := make([]map[string]any, 0, len(credentials))
	for _, credential := range credentials {
		payload = append(payload, map[string]any{
			"id":            credential.ID,
			"credential_id": credential.CredentialID,
			"name":          credential.Name,
			"sign_count":    credential.SignCount,
			"transports":    nonNilStrings(credential.Transports),
			"created_at":    formatTime(credential.CreatedAt),
			"last_used_at":  optionalTime(credential.LastUsedAt),
		})
	}
	writeOK(w, map[string]any{
		"available":   false,
		"supported":   false,
		"credentials": payload,
		"note":        webAuthnNotImplementedNote,
	})
}

func (s *Server) handleWebAuthnRegister(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.authenticate(w, r); !ok {
		return
	}
	writeError(w, http.StatusNotImplemented, "webauthn_not_implemented", webAuthnNotImplementedNote)
}
