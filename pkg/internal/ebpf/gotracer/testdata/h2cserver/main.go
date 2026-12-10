// Copyright The OpenTelemetry Authors
// SPDX-License-Identifier: Apache-2.0

//go:build ignore

// A plaintext HTTP/2 server the way golang.org/x/net/http2/h2c builds one: the
// net/http server only sees the client preface (or the upgrade request), and
// h2c hands the hijacked connection to http2.Server.ServeConn, which runs the
// handler of every stream itself.
package main

import (
	"bufio"
	"fmt"
	"net"
	"net/http"
	"os"

	"golang.org/x/net/http2"
	"golang.org/x/net/http2/h2c"
)

func main() {
	mux := http.NewServeMux()
	mux.HandleFunc("/orders/", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprintf(w, "%s %s", r.Proto, r.Host)
	})
	mux.HandleFunc("/silent/", func(http.ResponseWriter, *http.Request) {})

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		panic(err)
	}
	go func() {
		server := &http.Server{Handler: h2c.NewHandler(mux, &http2.Server{})}
		panic(server.Serve(listener))
	}()

	fmt.Println("READY")
	fmt.Println("ADDR=" + listener.Addr().String())

	scanner := bufio.NewScanner(os.Stdin)
	for scanner.Scan() {
		if scanner.Text() == "EXIT" {
			return
		}
	}
}
