// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

//go:build linux && privileged_tests

package gotracer

import (
	"context"
	"crypto/tls"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	osexec "os/exec"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/cilium/ebpf/rlimit"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"golang.org/x/net/http2"

	"go.opentelemetry.io/obi/pkg/appolly/app"
	"go.opentelemetry.io/obi/pkg/appolly/app/request"
	"go.opentelemetry.io/obi/pkg/config"
)

// A server built with golang.org/x/net/http2/h2c runs the handler of every
// stream from http2.(*serverConn).runHandler without going through
// net/http.serverHandler. Each stream must still be a server span of its own
// with the request's method, path and :authority, whether or not the request
// carries a traceparent, and the connection preface must not become a span.
func TestH2CServerSpans(t *testing.T) {
	require.Equal(t, 0, os.Geteuid(), "privileged eBPF test must run as root")
	require.NoError(t, rlimit.RemoveMemlock())

	bin := filepath.Join(t.TempDir(), "h2cserver")
	out, err := osexec.Command("go", "build", "-tags=http2legacy", "-o", bin, "testdata/h2cserver/main.go").CombinedOutput()
	require.NoErrorf(t, err, "go build h2cserver:\n%s", string(out))

	ctx, cancel := context.WithCancel(context.Background())
	cmd := osexec.CommandContext(ctx, bin)
	stdin, err := cmd.StdinPipe()
	require.NoError(t, err)
	stdout, err := cmd.StdoutPipe()
	require.NoError(t, err)
	require.NoError(t, cmd.Start())
	stopTarget := sync.OnceFunc(func() {
		_, _ = io.WriteString(stdin, "EXIT\n")
		cancel()
		_ = cmd.Wait()
	})
	t.Cleanup(stopTarget)

	lines := collectClientLines(t, "target stdout", stdout)
	waitForClientLine(t, lines, "READY", 30*time.Second)
	addr := strings.TrimPrefix(strings.TrimSpace(waitForClientLine(t, lines, "ADDR=", 30*time.Second)), "ADDR=")

	spans, stopTracer := attachGoTracerSpans(t, app.PID(cmd.Process.Pid), config.ContextPropagationHeaders)
	t.Cleanup(func() {
		stopTarget()
		stopTracer()
	})

	var mu sync.Mutex
	var seen []request.Span
	go func() {
		for batch := range spans {
			mu.Lock()
			seen = append(seen, batch...)
			mu.Unlock()
		}
	}()
	serverSpan := func(path string) (request.Span, bool) {
		mu.Lock()
		defer mu.Unlock()
		for i := range seen {
			if seen[i].Type == request.EventTypeHTTP && seen[i].Path == path {
				return seen[i], true
			}
		}
		return request.Span{}, false
	}

	// prior knowledge, one long-lived connection for every request
	transport := &http2.Transport{
		AllowHTTP: true,
		DialTLSContext: func(ctx context.Context, network, _ string, _ *tls.Config) (net.Conn, error) {
			var d net.Dialer
			return d.DialContext(ctx, network, addr)
		},
	}
	defer transport.CloseIdleConnections()
	client := &http.Client{Transport: transport, Timeout: 5 * time.Second}

	const authority = "orders-alias.shop.svc.cluster.local:8090"
	get := func(t require.TestingT, path, traceparent string) {
		req, err := http.NewRequest(http.MethodGet, "http://"+authority+path, nil)
		require.NoError(t, err)
		// ~700 bytes of headers that change on every request
		for i := range 7 {
			req.Header.Set(fmt.Sprintf("x-fresh-%d", i), fmt.Sprintf("%0100d", time.Now().UnixNano()))
		}
		if traceparent != "" {
			req.Header.Set("traceparent", traceparent)
		}
		resp, err := client.Do(req)
		require.NoError(t, err)
		body, err := io.ReadAll(resp.Body)
		require.NoError(t, err)
		require.NoError(t, resp.Body.Close())
		require.Equal(t, http.StatusOK, resp.StatusCode)
		require.Equal(t, 2, resp.ProtoMajor)
		if strings.HasPrefix(path, "/orders/") {
			require.Equal(t, "HTTP/2.0 "+authority, string(body))
		}
	}

	// readiness: the probes are attached once a request shows up as a span.
	// Spans are delivered in batches, so an earlier attempt's span counts.
	n := 0
	require.EventuallyWithT(t, func(c *assert.CollectT) {
		n++
		get(c, fmt.Sprintf("/orders/warmup-%d", n), "")
		mu.Lock()
		defer mu.Unlock()
		assert.NotEmpty(c, seen, "no server span yet")
	}, 30*time.Second, 200*time.Millisecond, "spans seen: %s", describeSpans(&mu, &seen))

	const (
		traceID  = "0af7651916cd43dd8448eb211c80319c"
		parentID = "b7ad6b7169203331"
	)
	cases := []struct {
		path        string
		traceparent string
	}{
		{path: "/orders/plain-1"},
		{path: "/orders/traced-1", traceparent: "00-" + traceID + "-" + parentID + "-01"},
		{path: "/orders/plain-2"},
		// the handler writes nothing: the status is written when the handler is done
		{path: "/silent/1"},
		{path: "/silent/2", traceparent: "00-" + traceID + "-" + parentID + "-01"},
	}
	started := time.Now()
	for _, tc := range cases {
		get(t, tc.path, tc.traceparent)
	}

	for _, tc := range cases {
		t.Run(tc.path, func(t *testing.T) {
			var span request.Span
			require.EventuallyWithT(t, func(c *assert.CollectT) {
				var ok bool
				span, ok = serverSpan(tc.path)
				assert.True(c, ok, "no server span")
			}, 10*time.Second, 100*time.Millisecond)

			assert.Equal(t, http.MethodGet, span.Method)
			assert.Equal(t, http.StatusOK, span.Status)
			// the :authority as sent; the exporters drop the port
			assert.Equal(t, authority, request.HostFromSchemeHost(&span))
			assert.Equal(t, "orders-alias.shop.svc.cluster.local",
				request.HostWithoutPort(request.HostFromSchemeHost(&span)))
			assert.Equal(t, request.ProtoVersionHTTP2, span.ProtoVersion)
			assert.NotZero(t, span.SpanID, "span id")
			assert.NotZero(t, span.TraceID, "trace id")
			// the handler started now, not at boot
			assert.Less(t, time.Duration(span.End-span.Start), time.Since(started)+time.Minute)
			assert.Positive(t, span.Start)
			if tc.traceparent != "" {
				assert.Equal(t, traceID, span.TraceID.String())
				assert.Equal(t, parentID, span.ParentSpanID.String())
			}
		})
	}

	// every stream is its own span, and nothing else is
	time.Sleep(time.Second)
	mu.Lock()
	defer mu.Unlock()
	paths := map[string]int{}
	for i := range seen {
		if seen[i].Type != request.EventTypeHTTP {
			continue
		}
		assert.NotEmpty(t, seen[i].Method, "server span without a method: %+v", seen[i])
		assert.NotEqual(t, "PRI", seen[i].Method, "the connection preface became a span")
		paths[seen[i].Path]++
	}
	for _, tc := range cases {
		assert.Equal(t, 1, paths[tc.path], "server spans for %s", tc.path)
	}
}

type spanList struct {
	mu   *sync.Mutex
	seen *[]request.Span
}

// describeSpans is evaluated when the failure message is formatted, not when the assertion starts
func describeSpans(mu *sync.Mutex, seen *[]request.Span) fmt.Stringer {
	return spanList{mu: mu, seen: seen}
}

func (l spanList) String() string {
	l.mu.Lock()
	defer l.mu.Unlock()
	var sb strings.Builder
	for i := range *l.seen {
		span := &(*l.seen)[i]
		fmt.Fprintf(&sb, "[type=%d %s %s status=%d] ", span.Type, span.Method, span.Path, span.Status)
	}
	return fmt.Sprintf("%d: %s", len(*l.seen), sb.String())
}
