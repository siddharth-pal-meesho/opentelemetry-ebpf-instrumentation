// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

package request

import (
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	"go.opentelemetry.io/obi/pkg/appolly/app/svc"
	attr "go.opentelemetry.io/obi/pkg/export/attributes/names"
)

// A call through CoreDNS to a proxy dials the proxy's address, which the name
// resolver names after the proxy's Service, or after any hostname that shares
// the address. The name of a client call's server is only ever what the call
// carried on the wire, or else the address it dialed (Meesho fork).
func lookedUpClientSpan(t EventType) *Span {
	return &Span{
		Type:           t,
		Host:           "10.1.98.192",
		HostName:       "gke-mcs-qg0vedu0a4",
		OtherNamespace: "contour-internal-1-dataengg-prd",
		Service:        svc.Attrs{UID: svc.UID{Name: "caller", Namespace: "prd-caller"}},
	}
}

func serverAddrAttr(t *testing.T, span *Span) string {
	t.Helper()
	getter, ok := spanOTELGetters(attr.ServerAddr)
	require.True(t, ok)
	return getter(span).Value.AsString()
}

func TestWireHost_HTTPClient(t *testing.T) {
	t.Run("no host on the wire names the dialed address", func(t *testing.T) {
		span := lookedUpClientSpan(EventTypeHTTPClient)
		span.Statement = "http" + SchemeHostSeparator
		assert.Equal(t, "10.1.98.192", HTTPClientServerAddr(span))
		assert.Equal(t, "10.1.98.192", serverAddrAttr(t, span))
	})
	t.Run("Host header wins", func(t *testing.T) {
		span := lookedUpClientSpan(EventTypeHTTPClient)
		span.Statement = "http" + SchemeHostSeparator + "ab.prd.mrouter.int:80"
		assert.Equal(t, "ab.prd.mrouter.int", HTTPClientServerAddr(span))
		assert.Equal(t, "ab.prd.mrouter.int", serverAddrAttr(t, span))
	})
	t.Run(":authority wins", func(t *testing.T) {
		span := lookedUpClientSpan(EventTypeHTTPClient)
		span.RequestAuthority = "orders.prd.meesho.int:8080"
		assert.Equal(t, "orders.prd.meesho.int", HTTPClientServerAddr(span))
	})
}

func TestWireHost_GRPCClient(t *testing.T) {
	span := lookedUpClientSpan(EventTypeGRPCClient)
	assert.Equal(t, "10.1.98.192", GRPCServerAddr(span))
	assert.Equal(t, "10.1.98.192", serverAddrAttr(t, span))

	span.RequestAuthority = "segment-store.prd.meesho.int:443"
	assert.Equal(t, "segment-store.prd.meesho.int", GRPCServerAddr(span))
	assert.Equal(t, "segment-store.prd.meesho.int", serverAddrAttr(t, span))
}

// Protocols that carry no host keep the resolved name of the address: there is
// no wire name to prefer.
func TestWireHost_DatabaseClientKeepsResolvedName(t *testing.T) {
	span := lookedUpClientSpan(EventTypeRedisClient)
	assert.Equal(t, HostAsServer(span), serverAddrAttr(t, span))
	assert.NotEqual(t, "10.1.98.192", serverAddrAttr(t, span))
}
