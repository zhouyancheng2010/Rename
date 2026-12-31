package httpapi

import (
	"os"
	"testing"

	"golang.org/x/crypto/bcrypt"

	"renamehub.local/control-plane/internal/auth"
)

// TestMain lowers the bcrypt work factor for the package tests so the large
// HTTP handler suite fits comfortably inside the default timeout.
func TestMain(m *testing.M) {
	auth.SetBcryptCostForTesting(bcrypt.MinCost)
	os.Exit(m.Run())
}
