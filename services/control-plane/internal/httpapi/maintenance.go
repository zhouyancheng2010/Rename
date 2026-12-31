package httpapi

import (
	"net"
	"net/http"
	"strings"
	"time"
)

// parseTrustedProxies parses RH_AGENT_MTLS_TRUSTED_PROXIES entries (IPs or
// CIDRs). When the list is empty every peer is trusted for the proxy header and
// anyPeer is true so the server can warn about the weaker configuration.
func parseTrustedProxies(entries []string) ([]*net.IPNet, bool) {
	if len(entries) == 0 {
		return nil, true
	}
	nets := make([]*net.IPNet, 0, len(entries))
	for _, entry := range entries {
		trimmed := strings.TrimSpace(entry)
		if trimmed == "" {
			continue
		}
		if ip := net.ParseIP(trimmed); ip != nil {
			if ipv4 := ip.To4(); ipv4 != nil {
				nets = append(nets, &net.IPNet{IP: ipv4, Mask: net.CIDRMask(32, 32)})
			} else {
				nets = append(nets, &net.IPNet{IP: ip, Mask: net.CIDRMask(128, 128)})
			}
			continue
		}
		if _, cidr, err := net.ParseCIDR(trimmed); err == nil {
			nets = append(nets, cidr)
		}
	}
	return nets, len(nets) == 0
}

// beginMaintenance enters the maintenance window. It returns false when a
// maintenance window (for example a restore) is already active.
func (s *Server) beginMaintenance(reason string) bool {
	s.maintenanceMu.Lock()
	defer s.maintenanceMu.Unlock()
	if s.maintenanceActive {
		return false
	}
	s.maintenanceActive = true
	s.maintenanceReason = reason
	s.maintenanceStartedAt = s.nowTime()
	return true
}

// endMaintenance leaves the maintenance window and returns the start/end
// instants and the reason for the audit trail and response payload.
func (s *Server) endMaintenance() (reason string, startedAt, endedAt time.Time) {
	s.maintenanceMu.Lock()
	defer s.maintenanceMu.Unlock()
	reason = s.maintenanceReason
	startedAt = s.maintenanceStartedAt
	endedAt = s.nowTime()
	s.maintenanceActive = false
	s.maintenanceReason = ""
	s.maintenanceStartedAt = time.Time{}
	return reason, startedAt, endedAt
}

// maintenanceSnapshot returns the current maintenance window state.
func (s *Server) maintenanceSnapshot() (active bool, reason string, startedAt time.Time) {
	s.maintenanceMu.RLock()
	defer s.maintenanceMu.RUnlock()
	return s.maintenanceActive, s.maintenanceReason, s.maintenanceStartedAt
}

// isMutatingMethod reports whether an HTTP method changes state.
func isMutatingMethod(method string) bool {
	switch method {
	case http.MethodPost, http.MethodPut, http.MethodPatch, http.MethodDelete:
		return true
	default:
		return false
	}
}

// isBackupRestorePath matches POST /api/v1/backups/{id}/restore, the only
// mutating request allowed while the maintenance window is open.
func isBackupRestorePath(path string) bool {
	return strings.HasPrefix(path, "/api/v1/backups/") && strings.HasSuffix(path, "/restore")
}

// maintenanceMiddleware rejects mutating requests with 503 maintenance_mode
// while a backup restore holds the maintenance window. Read-only requests
// (health, audit verification, listings) stay available so operators can
// observe the restore.
func (s *Server) maintenanceMiddleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if isMutatingMethod(r.Method) && !isBackupRestorePath(r.URL.Path) {
			if active, reason, startedAt := s.maintenanceSnapshot(); active {
				retryAfter := 5
				w.Header().Set("Retry-After", "5")
				writeJSON(w, http.StatusServiceUnavailable, map[string]any{
					"ok":      false,
					"code":    "maintenance_mode",
					"message": "the control plane is in a maintenance window (" + reason + "); retry shortly",
					"maintenance": map[string]any{
						"active":              true,
						"reason":              reason,
						"started_at":          startedAt.UTC().Format(time.RFC3339),
						"retry_after_seconds": retryAfter,
					},
				})
				return
			}
		}
		next.ServeHTTP(w, r)
	})
}
