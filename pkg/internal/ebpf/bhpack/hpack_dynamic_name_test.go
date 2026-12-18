// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

package bhpack

import (
	"bytes"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"golang.org/x/net/http2/hpack"
)

func fieldNamed(fields []HeaderField, name string) []HeaderField {
	var out []HeaderField
	for _, f := range fields {
		if f.Name == name {
			out = append(out, f)
		}
	}
	return out
}

// A decoder that misses one insertion without noticing is off by one entry. A
// later literal that names itself through the dynamic table then gets the
// neighbouring entry's name: here a traceparent comes out as ":authority".
// DynamicName tells the reader the name is not from the wire.
func TestLiteralNamedThroughShiftedTableIsMarked(t *testing.T) {
	var buf bytes.Buffer
	enc := hpack.NewEncoder(&buf)
	authority := hpack.HeaderField{Name: ":authority", Value: "orders.example"}
	tp := func(v string) hpack.HeaderField { return hpack.HeaderField{Name: "traceparent", Value: v} }

	first := encodeFields(t, enc, &buf, authority, tp("00-aaaa-bb-01"))
	unseen := encodeFields(t, enc, &buf, hpack.HeaderField{Name: "x-other", Value: "v"})
	third := encodeFields(t, enc, &buf, tp("00-cccc-dd-01"))

	d := NewDecoder(4096, nil)
	fields := decodeAll(t, d, first)
	require.Equal(t, []HeaderField{{Name: ":authority", Value: "orders.example"}}, fieldNamed(fields, ":authority"))
	_ = unseen // the decoder never sees this block

	misnamed := fieldNamed(decodeAll(t, d, third), ":authority")
	require.Len(t, misnamed, 1, "the shifted table names the traceparent :authority")
	assert.Equal(t, "00-cccc-dd-01", misnamed[0].Value)
	assert.True(t, misnamed[0].DynamicName)
}

// An :authority sent as a literal takes its name from the static table, and
// one sent again whole is an indexed copy of that entry: neither is marked.
func TestAuthorityFromStaticNameIsNotMarked(t *testing.T) {
	var buf bytes.Buffer
	enc := hpack.NewEncoder(&buf)
	authority := hpack.HeaderField{Name: ":authority", Value: "orders.example"}

	d := NewDecoder(4096, nil)
	for range 2 {
		got := fieldNamed(decodeAll(t, d, encodeFields(t, enc, &buf, authority)), ":authority")
		require.Len(t, got, 1)
		assert.Equal(t, "orders.example", got[0].Value)
		assert.False(t, got[0].DynamicName)
	}
}
