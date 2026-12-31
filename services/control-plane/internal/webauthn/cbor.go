// Package webauthn implements the subset of the W3C Web Authentication
// (WebAuthn Level 2) ceremony verification used by the RenameHub control
// plane. It only uses the Go standard library: CBOR (RFC 8949) decoding for
// attestation objects and COSE keys (RFC 8152), clientDataJSON validation,
// authenticatorData parsing and ES256 (ECDSA P-256) / RS256 (RSASSA-PKCS1-v1_5)
// signature verification.
//
// Scope and deliberate limitations (see API_ENTERPRISE.md):
//   - supported credential algorithms: ES256 (-7) and RS256 (-257);
//   - supported attestation formats: "none" and "packed" self-attestation
//     (x5c full attestation chains are rejected with an explicit error);
//   - the RP (relying party) id / origin are validated against the configured
//     values; user verification (UV) is recorded but not required;
//   - challenges are generated and consumed by the HTTP layer (one-time,
//     expiring); this package only verifies that clientDataJSON binds the
//     expected challenge.
package webauthn

import (
	"errors"
	"fmt"
	"math"
)

// CBOR major types (RFC 8949 section 3.1).
const (
	cborMajorUint   = 0
	cborMajorNegInt = 1
	cborMajorBytes  = 2
	cborMajorText   = 3
	cborMajorArray  = 4
	cborMajorMap    = 5
	cborMajorTag    = 6
	cborMajorSimple = 7
)

const (
	cborMaxDepth = 32
	cborMaxBytes = 4 << 20 // 4 MiB safety bound for decoded input
)

// ErrInvalidCBOR is returned when CBOR input is malformed or uses a construct
// outside the supported subset.
var ErrInvalidCBOR = errors.New("invalid CBOR")

// decodeCBOR decodes one CBOR data item and returns it together with the
// number of bytes consumed. Supported types: unsigned/negative integers,
// byte strings, text strings, arrays, maps, tags (skipped), booleans, null,
// undefined and IEEE-754 floats. Indefinite-length byte/text strings, arrays
// and maps are supported; duplicate map keys are rejected.
func decodeCBOR(data []byte) (any, int, error) {
	decoder := cborDecoder{data: data}
	value, err := decoder.decode(0)
	if err != nil {
		return nil, 0, err
	}
	return value, decoder.offset, nil
}

// DecodeCBOR decodes one CBOR data item (see decodeCBOR). It is exported for
// tests and smoke tooling that need to inspect or tamper with attestation
// objects.
func DecodeCBOR(data []byte) (any, error) {
	value, consumed, err := decodeCBOR(data)
	if err != nil {
		return nil, err
	}
	if consumed != len(data) {
		return nil, fmt.Errorf("%w: trailing bytes", ErrInvalidCBOR)
	}
	return value, nil
}

type cborDecoder struct {
	data   []byte
	offset int
}

func (d *cborDecoder) remaining() int {
	return len(d.data) - d.offset
}

func (d *cborDecoder) readByte() (byte, error) {
	if d.offset >= len(d.data) {
		return 0, fmt.Errorf("%w: unexpected end of input", ErrInvalidCBOR)
	}
	value := d.data[d.offset]
	d.offset++
	return value, nil
}

func (d *cborDecoder) readN(length int) ([]byte, error) {
	if length < 0 || length > cborMaxBytes || d.remaining() < length {
		return nil, fmt.Errorf("%w: truncated input", ErrInvalidCBOR)
	}
	value := d.data[d.offset : d.offset+length]
	d.offset += length
	return value, nil
}

// readArgument reads the additional-information argument for a head byte.
func (d *cborDecoder) readArgument(additional byte) (uint64, error) {
	switch {
	case additional < 24:
		return uint64(additional), nil
	case additional == 24:
		raw, err := d.readN(1)
		if err != nil {
			return 0, err
		}
		return uint64(raw[0]), nil
	case additional == 25:
		raw, err := d.readN(2)
		if err != nil {
			return 0, err
		}
		return uint64(raw[0])<<8 | uint64(raw[1]), nil
	case additional == 26:
		raw, err := d.readN(4)
		if err != nil {
			return 0, err
		}
		return uint64(raw[0])<<24 | uint64(raw[1])<<16 | uint64(raw[2])<<8 | uint64(raw[3]), nil
	case additional == 27:
		raw, err := d.readN(8)
		if err != nil {
			return 0, err
		}
		var value uint64
		for _, item := range raw {
			value = value<<8 | uint64(item)
		}
		return value, nil
	default:
		return 0, fmt.Errorf("%w: reserved additional information %d", ErrInvalidCBOR, additional)
	}
}

func (d *cborDecoder) decode(depth int) (any, error) {
	if depth > cborMaxDepth {
		return nil, fmt.Errorf("%w: nesting too deep", ErrInvalidCBOR)
	}
	head, err := d.readByte()
	if err != nil {
		return nil, err
	}
	major := head >> 5
	additional := head & 0x1f
	if major == cborMajorSimple {
		return d.decodeSimple(additional)
	}
	if additional == 31 {
		return d.decodeIndefinite(major, depth)
	}
	argument, err := d.readArgument(additional)
	if err != nil {
		return nil, err
	}
	switch major {
	case cborMajorUint:
		return argument, nil
	case cborMajorNegInt:
		if argument > math.MaxInt64 {
			return nil, fmt.Errorf("%w: negative integer out of range", ErrInvalidCBOR)
		}
		return -1 - int64(argument), nil
	case cborMajorBytes:
		if argument > cborMaxBytes {
			return nil, fmt.Errorf("%w: byte string too large", ErrInvalidCBOR)
		}
		raw, err := d.readN(int(argument))
		if err != nil {
			return nil, err
		}
		return append([]byte(nil), raw...), nil
	case cborMajorText:
		if argument > cborMaxBytes {
			return nil, fmt.Errorf("%w: text string too large", ErrInvalidCBOR)
		}
		raw, err := d.readN(int(argument))
		if err != nil {
			return nil, err
		}
		return string(raw), nil
	case cborMajorArray:
		return d.decodeArray(int(argument), depth)
	case cborMajorMap:
		return d.decodeMap(int(argument), depth)
	case cborMajorTag:
		// Tags are not used by WebAuthn structures we inspect; decode and
		// return the tagged value so unexpected tags cannot smuggle data.
		return d.decode(depth + 1)
	default:
		return nil, fmt.Errorf("%w: unsupported major type %d", ErrInvalidCBOR, major)
	}
}

func (d *cborDecoder) decodeSimple(additional byte) (any, error) {
	switch additional {
	case 20:
		return false, nil
	case 21:
		return true, nil
	case 22, 23:
		return nil, nil
	case 24:
		raw, err := d.readN(1)
		if err != nil {
			return nil, err
		}
		return uint64(raw[0]), nil
	case 25:
		raw, err := d.readN(2)
		if err != nil {
			return nil, err
		}
		return float64(decodeFloat16(raw)), nil
	case 26:
		raw, err := d.readN(4)
		if err != nil {
			return nil, err
		}
		bits := uint32(raw[0])<<24 | uint32(raw[1])<<16 | uint32(raw[2])<<8 | uint32(raw[3])
		return float64(math.Float32frombits(bits)), nil
	case 27:
		raw, err := d.readN(8)
		if err != nil {
			return nil, err
		}
		var bits uint64
		for _, item := range raw {
			bits = bits<<8 | uint64(item)
		}
		return math.Float64frombits(bits), nil
	default:
		return nil, fmt.Errorf("%w: unsupported simple value %d", ErrInvalidCBOR, additional)
	}
}

func (d *cborDecoder) decodeIndefinite(major byte, depth int) (any, error) {
	switch major {
	case cborMajorBytes:
		chunks := make([]byte, 0, 64)
		for {
			if d.remaining() <= 0 {
				return nil, fmt.Errorf("%w: unterminated indefinite byte string", ErrInvalidCBOR)
			}
			if d.data[d.offset] == 0xff {
				d.offset++
				return chunks, nil
			}
			value, err := d.decode(depth + 1)
			if err != nil {
				return nil, err
			}
			chunk, ok := value.([]byte)
			if !ok {
				return nil, fmt.Errorf("%w: indefinite byte string chunk is not bytes", ErrInvalidCBOR)
			}
			if len(chunks)+len(chunk) > cborMaxBytes {
				return nil, fmt.Errorf("%w: byte string too large", ErrInvalidCBOR)
			}
			chunks = append(chunks, chunk...)
		}
	case cborMajorText:
		var builder []byte
		for {
			if d.remaining() <= 0 {
				return nil, fmt.Errorf("%w: unterminated indefinite text string", ErrInvalidCBOR)
			}
			if d.data[d.offset] == 0xff {
				d.offset++
				return string(builder), nil
			}
			value, err := d.decode(depth + 1)
			if err != nil {
				return nil, err
			}
			chunk, ok := value.(string)
			if !ok {
				return nil, fmt.Errorf("%w: indefinite text string chunk is not text", ErrInvalidCBOR)
			}
			if len(builder)+len(chunk) > cborMaxBytes {
				return nil, fmt.Errorf("%w: text string too large", ErrInvalidCBOR)
			}
			builder = append(builder, chunk...)
		}
	case cborMajorArray:
		items := make([]any, 0, 8)
		for {
			if d.remaining() <= 0 {
				return nil, fmt.Errorf("%w: unterminated indefinite array", ErrInvalidCBOR)
			}
			if d.data[d.offset] == 0xff {
				d.offset++
				return items, nil
			}
			value, err := d.decode(depth + 1)
			if err != nil {
				return nil, err
			}
			items = append(items, value)
			if len(items) > cborMaxBytes {
				return nil, fmt.Errorf("%w: array too large", ErrInvalidCBOR)
			}
		}
	case cborMajorMap:
		items := map[any]any{}
		for {
			if d.remaining() <= 0 {
				return nil, fmt.Errorf("%w: unterminated indefinite map", ErrInvalidCBOR)
			}
			if d.data[d.offset] == 0xff {
				d.offset++
				return items, nil
			}
			key, err := d.decode(depth + 1)
			if err != nil {
				return nil, err
			}
			value, err := d.decode(depth + 1)
			if err != nil {
				return nil, err
			}
			if !cborKeyUsable(key) {
				return nil, fmt.Errorf("%w: unsupported map key type", ErrInvalidCBOR)
			}
			if _, exists := items[key]; exists {
				return nil, fmt.Errorf("%w: duplicate map key", ErrInvalidCBOR)
			}
			items[key] = value
			if len(items) > cborMaxBytes {
				return nil, fmt.Errorf("%w: map too large", ErrInvalidCBOR)
			}
		}
	default:
		return nil, fmt.Errorf("%w: indefinite length is not valid for major type %d", ErrInvalidCBOR, major)
	}
}

func (d *cborDecoder) decodeArray(length int, depth int) (any, error) {
	if length < 0 || length > cborMaxBytes {
		return nil, fmt.Errorf("%w: array too large", ErrInvalidCBOR)
	}
	items := make([]any, 0, length)
	for index := 0; index < length; index++ {
		value, err := d.decode(depth + 1)
		if err != nil {
			return nil, err
		}
		items = append(items, value)
	}
	return items, nil
}

func (d *cborDecoder) decodeMap(length int, depth int) (any, error) {
	if length < 0 || length > cborMaxBytes {
		return nil, fmt.Errorf("%w: map too large", ErrInvalidCBOR)
	}
	items := make(map[any]any, length)
	for index := 0; index < length; index++ {
		key, err := d.decode(depth + 1)
		if err != nil {
			return nil, err
		}
		value, err := d.decode(depth + 1)
		if err != nil {
			return nil, err
		}
		if !cborKeyUsable(key) {
			return nil, fmt.Errorf("%w: unsupported map key type", ErrInvalidCBOR)
		}
		if _, exists := items[key]; exists {
			return nil, fmt.Errorf("%w: duplicate map key", ErrInvalidCBOR)
		}
		items[key] = value
	}
	return items, nil
}

// cborKeyUsable reports whether a decoded value can be used as a Go map key
// (arrays, maps and byte slices are not comparable and are rejected as keys).
func cborKeyUsable(key any) bool {
	switch key.(type) {
	case uint64, int64, string, bool, nil, float64:
		return true
	default:
		return false
	}
}

// decodeFloat16 converts an IEEE-754 binary16 value to float64.
func decodeFloat16(raw []byte) float64 {
	bits := uint16(raw[0])<<8 | uint16(raw[1])
	sign := bits >> 15
	exponent := int((bits >> 10) & 0x1f)
	fraction := int(bits & 0x3ff)
	var value float64
	switch exponent {
	case 0:
		value = math.Ldexp(float64(fraction), -24)
	case 31:
		if fraction == 0 {
			value = math.Inf(1)
		} else {
			return math.NaN()
		}
	default:
		value = math.Ldexp(float64(fraction+1024), exponent-25)
	}
	if sign == 1 {
		value = -value
	}
	return value
}

/* ------------------------------- encoding -------------------------------- */

// EncodeCBOR serializes a value into deterministic CBOR (definite lengths,
// map keys sorted by their canonical encoding). It is used by the software
// authenticator, tests and smoke tooling; the server itself only decodes
// CBOR from clients.
func EncodeCBOR(value any) ([]byte, error) {
	encoder := cborEncoder{}
	if err := encoder.encode(value, 0); err != nil {
		return nil, err
	}
	return encoder.buffer, nil
}

type cborEncoder struct {
	buffer []byte
}

func (e *cborEncoder) writeHead(major byte, argument uint64) {
	prefix := major << 5
	switch {
	case argument < 24:
		e.buffer = append(e.buffer, prefix|byte(argument))
	case argument <= 0xff:
		e.buffer = append(e.buffer, prefix|24, byte(argument))
	case argument <= 0xffff:
		e.buffer = append(e.buffer, prefix|25, byte(argument>>8), byte(argument))
	case argument <= 0xffffffff:
		e.buffer = append(e.buffer, prefix|26,
			byte(argument>>24), byte(argument>>16), byte(argument>>8), byte(argument))
	default:
		e.buffer = append(e.buffer, prefix|27,
			byte(argument>>56), byte(argument>>48), byte(argument>>40), byte(argument>>32),
			byte(argument>>24), byte(argument>>16), byte(argument>>8), byte(argument))
	}
}

func (e *cborEncoder) encode(value any, depth int) error {
	if depth > cborMaxDepth {
		return fmt.Errorf("%w: nesting too deep", ErrInvalidCBOR)
	}
	switch typed := value.(type) {
	case nil:
		e.buffer = append(e.buffer, 0xf6)
	case bool:
		if typed {
			e.buffer = append(e.buffer, 0xf5)
		} else {
			e.buffer = append(e.buffer, 0xf4)
		}
	case int:
		return e.encode(int64(typed), depth)
	case int64:
		if typed >= 0 {
			e.writeHead(cborMajorUint, uint64(typed))
		} else {
			e.writeHead(cborMajorNegInt, uint64(-1-typed))
		}
	case uint64:
		e.writeHead(cborMajorUint, typed)
	case uint32:
		e.writeHead(cborMajorUint, uint64(typed))
	case uint16:
		e.writeHead(cborMajorUint, uint64(typed))
	case int32:
		return e.encode(int64(typed), depth)
	case []byte:
		e.writeHead(cborMajorBytes, uint64(len(typed)))
		e.buffer = append(e.buffer, typed...)
	case string:
		e.writeHead(cborMajorText, uint64(len(typed)))
		e.buffer = append(e.buffer, typed...)
	case []any:
		e.writeHead(cborMajorArray, uint64(len(typed)))
		for _, item := range typed {
			if err := e.encode(item, depth+1); err != nil {
				return err
			}
		}
	case map[string]any:
		keys := make([]string, 0, len(typed))
		for key := range typed {
			keys = append(keys, key)
		}
		sortStrings(keys)
		e.writeHead(cborMajorMap, uint64(len(keys)))
		for _, key := range keys {
			if err := e.encode(key, depth+1); err != nil {
				return err
			}
			if err := e.encode(typed[key], depth+1); err != nil {
				return err
			}
		}
	case map[int]any:
		// Integer-keyed maps are emitted in ascending numeric order.
		keys := make([]int, 0, len(typed))
		for key := range typed {
			keys = append(keys, key)
		}
		sortInts(keys)
		e.writeHead(cborMajorMap, uint64(len(keys)))
		for _, key := range keys {
			if err := e.encode(int64(key), depth+1); err != nil {
				return err
			}
			if err := e.encode(typed[key], depth+1); err != nil {
				return err
			}
		}
	case map[int64]any:
		keys := make([]int64, 0, len(typed))
		for key := range typed {
			keys = append(keys, key)
		}
		sortInt64s(keys)
		e.writeHead(cborMajorMap, uint64(len(keys)))
		for _, key := range keys {
			if err := e.encode(key, depth+1); err != nil {
				return err
			}
			if err := e.encode(typed[key], depth+1); err != nil {
				return err
			}
		}
	case float64:
		bits := math.Float64bits(typed)
		e.buffer = append(e.buffer, 0xfb,
			byte(bits>>56), byte(bits>>48), byte(bits>>40), byte(bits>>32),
			byte(bits>>24), byte(bits>>16), byte(bits>>8), byte(bits))
	default:
		return fmt.Errorf("%w: cannot encode %T", ErrInvalidCBOR, value)
	}
	return nil
}

func sortStrings(values []string) {
	for i := 1; i < len(values); i++ {
		for j := i; j > 0 && values[j] < values[j-1]; j-- {
			values[j], values[j-1] = values[j-1], values[j]
		}
	}
}

func sortInts(values []int) {
	for i := 1; i < len(values); i++ {
		for j := i; j > 0 && values[j] < values[j-1]; j-- {
			values[j], values[j-1] = values[j-1], values[j]
		}
	}
}

func sortInt64s(values []int64) {
	for i := 1; i < len(values); i++ {
		for j := i; j > 0 && values[j] < values[j-1]; j-- {
			values[j], values[j-1] = values[j-1], values[j]
		}
	}
}
