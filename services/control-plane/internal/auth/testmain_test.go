package auth

import (
	"os"
	"testing"

	"golang.org/x/crypto/bcrypt"
)

// TestMain lowers the bcrypt work factor for the package tests. Production
// hashing keeps cost 12; see SetBcryptCostForTesting.
func TestMain(m *testing.M) {
	SetBcryptCostForTesting(bcrypt.MinCost)
	os.Exit(m.Run())
}
