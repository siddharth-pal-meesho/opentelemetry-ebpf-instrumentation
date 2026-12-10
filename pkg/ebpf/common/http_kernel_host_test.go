// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

package ebpfcommon

import (
	"strings"
	"testing"

	"github.com/stretchr/testify/assert"

	"go.opentelemetry.io/obi/pkg/appolly/app/request"
	"go.opentelemetry.io/obi/pkg/internal/largebuf"
)

// truncatedEvent is a request whose Host header sits past the Buf copy, as a
// Java or Node client writes it after its own headers.
func truncatedEvent(t request.EventType) *BPFHTTPInfo {
	event := &BPFHTTPInfo{Type: uint8(t)}
	event.ConnInfo.S_addr[12], event.ConnInfo.S_addr[13], event.ConnInfo.S_addr[14], event.ConnInfo.S_addr[15] = 10, 4, 0, 13
	event.ConnInfo.D_addr[12], event.ConnInfo.D_addr[13], event.ConnInfo.D_addr[14], event.ConnInfo.D_addr[15] = 10, 1, 98, 192
	event.ConnInfo.S_port = 40000
	event.ConnInfo.D_port = 80
	req := "POST /api/v1/events HTTP/1.1\r\n" + strings.Repeat("X-Pad: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n", 10)
	copy(event.Buf[:], req)
	return event
}

func setKernelHost(event *BPFHTTPInfo, result uint8, host string) {
	event.HostScan.Result = result
	event.HostScan.ValueLength = uint8(len(host))
	copy(event.HostScan.Host[:], host)
}

func spanHost(event *BPFHTTPInfo) string {
	span := httpRequestToSpan(event, largebuf.NewLargeBufferFrom(event.Buf[:]))
	return request.HostFromSchemeHost(&span)
}

func TestKernelHost_FillsHostPastTheCopy(t *testing.T) {
	for _, typ := range []request.EventType{request.EventTypeHTTPClient, request.EventTypeHTTP} {
		event := truncatedEvent(typ)
		assert.Empty(t, spanHost(event), "the copy alone has no Host")

		setKernelHost(event, http1HostFound, "segment-store.prd.meesho.int:80")
		assert.Equal(t, "segment-store.prd.meesho.int:80", spanHost(event))
	}
}

func TestKernelHost_OnlyAFoundHostCounts(t *testing.T) {
	for _, result := range []uint8{0, 2, 3, 4, 5} {
		event := truncatedEvent(request.EventTypeHTTPClient)
		setKernelHost(event, result, "partial.example")
		assert.Empty(t, spanHost(event), "result %d", result)
	}
}

func TestKernelHost_RejectsAnImpossibleLength(t *testing.T) {
	event := truncatedEvent(request.EventTypeHTTPClient)
	setKernelHost(event, http1HostFound, "a.example")
	event.HostScan.ValueLength = 200
	assert.Empty(t, kernelHost(event))
}
