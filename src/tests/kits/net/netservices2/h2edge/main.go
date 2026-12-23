// SPDX-License-Identifier: MIT
//
// h2edge: an HTTP/2 server built from raw frames, for testing how a client
// handles the less common parts of RFC 9113. Each request path selects a
// behaviour:
//
//	/ok            200, body "ok"
//	/refuse        first request: RST_STREAM REFUSED_STREAM; later ones: /ok
//	/goaway        first request: GOAWAY (last stream 0), close; later: /ok
//	/reset         HEADERS, then RST_STREAM INTERNAL_ERROR
//	/info          103 Early Hints, then 200
//	/trailers      200, body, trailer HEADERS with END_STREAM
//	/continuation  response header split over HEADERS and CONTINUATION
//	/padded        DATA frames with padding
//	/badstatus     ":status: abc"
//	/push          PUSH_PROMISE although the client disabled push
//	/close         HEADERS and part of the body, then the TCP connection closes
//	/short         content-length 100, 50 bytes, END_STREAM
//	/echo          body of the request (POST), checked against the window
//	/big           1 MiB of 'x' in 16 KiB frames (respects the client's window)
//	/conn          200, body "h2 conn=<n> stream=<id>": which connection (counted
//	               from 1 per server) and stream carried the request
//	/pattern?n=N   N bytes, byte i is i%251, flow controlled
//	/stall         no response at all
//	/stallbody     HEADERS (content-length 1000), 100 bytes, then nothing
//	/slow?ms=M&n=N N chunks of 1 KiB, one every M milliseconds
//	/late?ms=M     nothing for M milliseconds, then 200, body "late"
//	/longheader?n=N  a response field "x-long" with a value of N bytes
//	/redirect?to=U 302 with "location: U"
//	/resetmid      HEADERS, 100 bytes, then RST_STREAM INTERNAL_ERROR
//	/goawaymid     HEADERS and half of the body, GOAWAY (NO_ERROR, last stream is
//	               this one), then the rest of the body: a graceful shutdown
//	/goawaylost    HEADERS and half of the body, GOAWAY (last stream 0), close
//
// -window sets SETTINGS_INITIAL_WINDOW_SIZE for the client's DATA (to test
// that the client honours it), -maxstreams sets SETTINGS_MAX_CONCURRENT_STREAMS
// and makes more concurrent streams a PROTOCOL_ERROR.
//
// Other modes, for HttpSessionHttp2Test:
//
//	-std     Go's own server instead: HTTP/2 or HTTP/1.1, whichever ALPN
//	         chooses. /proto answers "<protocol> conn=<n>", /slow as above,
//	         /redirect?to=U answers 302 with "Location: U".
//	-noh2    with -std: do not offer HTTP/2
//	-proxy   an HTTP proxy that only does CONNECT (no TLS, no certificate)
//	-stallTLS  accept TCP connections and never answer (a TLS handshake
//	         that stalls)
//
// This is the HTTP/2 client conformance test for BHttpSession (libnetservices2).
// h2spec cannot do that job: it only tests servers.
//
// It is a host-side tool, not part of the Jam build. It needs Go 1.26 and
// golang.org/x/net (BSD-3-Clause), the HPACK encoder and frame codec.
//
// Running it
//
// On the host, with a certificate the guest trusts for the name used below:
//
//	cd src/tests/kits/net/netservices2/h2edge
//	go build -o h2edge .
//	./h2edge -addr 192.168.122.1:9450 -cert good.pem -key good.key &
//	./h2edge -addr 192.168.122.1:9451 -cert good.pem -key good.key -window 1000 &
//	./h2edge -addr 192.168.122.1:9452 -cert good.pem -key good.key -maxstreams 1 &
//
// In the guest, with the name resolving to the host (/etc/hosts) and the CA in
// SSL_CERT_FILE, use http_session_fetch (built by jam from this directory's
// parent):
//
//	E=https://good.renku.test:9450
//	for p in ok refuse goaway info trailers continuation padded \
//		reset badstatus push close short big; do
//		http_session_fetch $E/$p
//	done
//	http_session_fetch -p 200000 https://good.renku.test:9451/echo
//	http_session_fetch -q https://good.renku.test:9451/big
//	L=""; for i in $(seq 1 20); do L="$L https://good.renku.test:9452/big"; done
//	http_session_fetch -q $L
//
// Expected client results:
//
//	ok, refuse, goaway, info, trailers, continuation, padded:
//	        200 and the body (refuse and goaway are sent again, once)
//	reset, badstatus, short:
//	        error "Stream reset by the server" (the client resets the stream
//	        for badstatus and short itself, as RFC 9113 8.1.1 requires)
//	push:   error "The HTTP/2 connection was ended" (PROTOCOL_ERROR)
//	close:  error "Connection closed by the server"
//	big:    200, 1048576 bytes
//	echo with window 1000: 200, 200000 bytes back
//	big with window 1000: 200, 1048576 bytes
//	20 x big with maxstreams 1: 20 x 200 and no failures; the server log
//	        shows refused streams only before the client acknowledged
//	        SETTINGS and no PROTOCOL_ERROR
package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"golang.org/x/net/http2"
	"golang.org/x/net/http2/hpack"
)

var (
	addr       = flag.String("addr", "192.168.122.1:9450", "listen address")
	certFile   = flag.String("cert", "", "certificate")
	keyFile    = flag.String("key", "", "key")
	window     = flag.Uint("window", 65535, "initial stream window for client DATA")
	maxStreams = flag.Uint("maxstreams", 100, "max concurrent streams")

	std      = flag.Bool("std", false, "serve with Go's net/http (HTTP/2 and HTTP/1.1)")
	noH2     = flag.Bool("noh2", false, "with -std: HTTP/1.1 only")
	proxy    = flag.Bool("proxy", false, "be a CONNECT proxy")
	stallTLS = flag.Bool("stallTLS", false, "accept connections and never answer")

	mu    sync.Mutex
	first = map[string]bool{}

	connCount atomic.Int64
)

func firstTime(path string) bool {
	mu.Lock()
	defer mu.Unlock()
	if first[path] {
		return false
	}
	first[path] = true
	return true
}

type conn struct {
	c       net.Conn
	number  int64
	fr      *http2.Framer
	wmu     sync.Mutex
	open    map[uint32]*stream
	sendWin int64 // our window for sending DATA (connection)
	peerInitialWin int64
	winCond *sync.Cond
	acked   bool // the client acknowledged our SETTINGS: they apply from now on
}

type stream struct {
	id      uint32
	path    string
	query   url.Values
	reset   chan struct{} // closed when the client resets the stream
	gone    bool          // reset by the client, or the connection ended
	method  string
	body    bytes.Buffer
	recvWin int64 // what the client may still send
	sendWin int64
	ended   bool
}

func (c *conn) headers(id uint32, endStream bool, fields ...string) {
	var buf bytes.Buffer
	enc := hpack.NewEncoder(&buf)
	for i := 0; i+1 < len(fields); i += 2 {
		enc.WriteField(hpack.HeaderField{Name: fields[i], Value: fields[i+1]})
	}
	c.wmu.Lock()
	defer c.wmu.Unlock()
	// A header block larger than a frame (16 KiB) continues in CONTINUATION frames
	block := buf.Bytes()
	const max = 16384
	if len(block) <= max {
		c.fr.WriteHeaders(http2.HeadersFrameParam{StreamID: id, BlockFragment: block,
			EndStream: endStream, EndHeaders: true})
		return
	}
	c.fr.WriteHeaders(http2.HeadersFrameParam{StreamID: id, BlockFragment: block[:max],
		EndStream: endStream})
	for block = block[max:]; len(block) > 0; {
		n := min(len(block), max)
		c.fr.WriteContinuation(id, n == len(block), block[:n])
		block = block[n:]
	}
}

func (c *conn) data(id uint32, end bool, p []byte) {
	c.wmu.Lock()
	defer c.wmu.Unlock()
	c.fr.WriteData(id, end, p)
}

func (c *conn) respond(s *stream) {
	defer func() {
		c.wmu.Lock()
		delete(c.open, s.id)
		c.wmu.Unlock()
	}()
	switch s.path {
	case "/ok":
		c.headers(s.id, false, ":status", "200", "content-length", "2")
		c.data(s.id, true, []byte("ok"))
	case "/refuse":
		if firstTime(s.path) {
			c.wmu.Lock()
			c.fr.WriteRSTStream(s.id, http2.ErrCodeRefusedStream)
			c.wmu.Unlock()
			return
		}
		s.path = "/ok"
		c.respond(s)
	case "/goaway":
		if firstTime(s.path) {
			c.wmu.Lock()
			c.fr.WriteGoAway(0, http2.ErrCodeNo, nil)
			c.wmu.Unlock()
			c.c.Close()
			return
		}
		s.path = "/ok"
		c.respond(s)
	case "/reset":
		c.headers(s.id, false, ":status", "200")
		c.wmu.Lock()
		c.fr.WriteRSTStream(s.id, http2.ErrCodeInternal)
		c.wmu.Unlock()
	case "/info":
		c.headers(s.id, false, ":status", "103", "link", "</style.css>; rel=preload")
		c.headers(s.id, false, ":status", "200", "content-length", "4")
		c.data(s.id, true, []byte("info"))
	case "/trailers":
		c.headers(s.id, false, ":status", "200")
		c.data(s.id, false, []byte("trailers"))
		c.headers(s.id, true, "x-checksum", "1234")
	case "/continuation":
		var buf bytes.Buffer
		enc := hpack.NewEncoder(&buf)
		enc.WriteField(hpack.HeaderField{Name: ":status", Value: "200"})
		for i := 0; i < 40; i++ {
			enc.WriteField(hpack.HeaderField{Name: fmt.Sprintf("x-long-%d", i),
				Value: strings.Repeat("v", 100)})
		}
		block := buf.Bytes()
		c.wmu.Lock()
		c.fr.WriteHeaders(http2.HeadersFrameParam{StreamID: s.id, BlockFragment: block[:1000]})
		c.fr.WriteContinuation(s.id, false, block[1000:2000])
		c.fr.WriteContinuation(s.id, true, block[2000:])
		c.fr.WriteData(s.id, true, []byte("continued"))
		c.wmu.Unlock()
	case "/padded":
		c.headers(s.id, false, ":status", "200")
		c.wmu.Lock()
		c.fr.WriteDataPadded(s.id, false, []byte("pad"), make([]byte, 200))
		c.fr.WriteDataPadded(s.id, true, []byte("ded"), make([]byte, 17))
		c.wmu.Unlock()
	case "/badstatus":
		c.headers(s.id, true, ":status", "abc")
	case "/push":
		var buf bytes.Buffer
		enc := hpack.NewEncoder(&buf)
		for _, f := range [][2]string{{":method", "GET"}, {":scheme", "https"},
			{":authority", "good.renku.test"}, {":path", "/pushed"}} {
			enc.WriteField(hpack.HeaderField{Name: f[0], Value: f[1]})
		}
		c.wmu.Lock()
		c.fr.WritePushPromise(http2.PushPromiseParam{StreamID: s.id, PromiseID: 2,
			BlockFragment: buf.Bytes(), EndHeaders: true})
		c.wmu.Unlock()
		c.headers(s.id, false, ":status", "200")
		c.data(s.id, true, []byte("push"))
	case "/close":
		c.headers(s.id, false, ":status", "200", "content-length", "1000")
		c.data(s.id, false, make([]byte, 100))
		c.c.Close()
	case "/short":
		c.headers(s.id, false, ":status", "200", "content-length", "100")
		c.data(s.id, true, make([]byte, 50))
	case "/echo":
		c.headers(s.id, false, ":status", "200",
			"content-length", strconv.Itoa(s.body.Len()))
		c.sendFlowControlled(s, s.body.Bytes())
	case "/big":
		c.headers(s.id, false, ":status", "200", "content-length", strconv.Itoa(1<<20))
		c.sendFlowControlled(s, bytes.Repeat([]byte("x"), 1<<20))
	case "/conn":
		body := fmt.Sprintf("h2 conn=%d stream=%d", c.number, s.id)
		c.headers(s.id, false, ":status", "200", "content-length", strconv.Itoa(len(body)))
		c.data(s.id, true, []byte(body))
	case "/pattern":
		n, _ := strconv.Atoi(s.query.Get("n"))
		p := make([]byte, n)
		for i := range p {
			p[i] = byte(i % 251)
		}
		c.headers(s.id, false, ":status", "200", "content-length", strconv.Itoa(n))
		c.sendFlowControlled(s, p)
	case "/stall":
		<-s.reset
	case "/stallbody":
		c.headers(s.id, false, ":status", "200", "content-length", "1000")
		c.data(s.id, false, make([]byte, 100))
		<-s.reset
	case "/slow":
		ms, _ := strconv.Atoi(s.query.Get("ms"))
		n, _ := strconv.Atoi(s.query.Get("n"))
		c.headers(s.id, false, ":status", "200", "content-length", strconv.Itoa(n*1024))
		for i := 0; i < n; i++ {
			select {
			case <-s.reset:
				log.Printf("conn %d stream %d: reset by the client after %d of %d chunks",
					c.number, s.id, i, n)
				return
			case <-time.After(time.Duration(ms) * time.Millisecond):
			}
			c.data(s.id, i == n-1, bytes.Repeat([]byte{byte('a' + i%26)}, 1024))
		}
	case "/late":
		ms, _ := strconv.Atoi(s.query.Get("ms"))
		select {
		case <-s.reset:
			return
		case <-time.After(time.Duration(ms) * time.Millisecond):
		}
		c.headers(s.id, false, ":status", "200", "content-length", "4")
		c.data(s.id, true, []byte("late"))
	case "/longheader":
		n, _ := strconv.Atoi(s.query.Get("n"))
		c.headers(s.id, false, ":status", "200", "x-long", strings.Repeat("h", n),
			"content-length", "4")
		c.data(s.id, true, []byte("long"))
	case "/redirect":
		c.headers(s.id, true, ":status", "302", "location", s.query.Get("to"))
	case "/resetmid":
		c.headers(s.id, false, ":status", "200", "content-length", "1000")
		c.data(s.id, false, make([]byte, 100))
		c.wmu.Lock()
		c.fr.WriteRSTStream(s.id, http2.ErrCodeInternal)
		c.wmu.Unlock()
	case "/goawaymid":
		c.headers(s.id, false, ":status", "200", "content-length", "1000")
		c.data(s.id, false, bytes.Repeat([]byte("g"), 500))
		c.wmu.Lock()
		c.fr.WriteGoAway(s.id, http2.ErrCodeNo, nil)
		c.wmu.Unlock()
		time.Sleep(300 * time.Millisecond)
		c.data(s.id, true, bytes.Repeat([]byte("g"), 500))
	case "/goawaylost":
		c.headers(s.id, false, ":status", "200", "content-length", "1000")
		c.data(s.id, false, make([]byte, 500))
		c.wmu.Lock()
		c.fr.WriteGoAway(0, http2.ErrCodeNo, nil)
		c.wmu.Unlock()
		c.c.Close()
	default:
		c.headers(s.id, true, ":status", "404")
	}
}

// sendFlowControlled sends p in frames of at most 16 KiB, waiting for the
// client's WINDOW_UPDATEs.
func (c *conn) sendFlowControlled(s *stream, p []byte) {
	if len(p) == 0 {
		c.data(s.id, true, nil)
		return
	}
	for len(p) > 0 {
		n := 16384
		if n > len(p) {
			n = len(p)
		}
		c.wmu.Lock()
		for (c.sendWin < int64(n) || s.sendWin < int64(n)) && !s.gone {
			c.winCond.Wait()
		}
		if s.gone {
			// reset by the client, or the connection is gone
			c.wmu.Unlock()
			return
		}
		c.sendWin -= int64(n)
		s.sendWin -= int64(n)
		c.fr.WriteData(s.id, n == len(p), p[:n])
		c.wmu.Unlock()
		p = p[n:]
	}
}

func serve(nc net.Conn) {
	defer nc.Close()
	preface := make([]byte, len(http2.ClientPreface))
	if _, err := io.ReadFull(nc, preface); err != nil || string(preface) != http2.ClientPreface {
		log.Printf("bad preface")
		return
	}
	c := &conn{c: nc, fr: http2.NewFramer(nc, nc), open: map[uint32]*stream{},
		sendWin: 65535, peerInitialWin: 65535, number: connCount.Add(1)}
	log.Printf("conn %d: HTTP/2 from %s", c.number, nc.RemoteAddr())
	defer log.Printf("conn %d: closed", c.number)
	c.winCond = sync.NewCond(&c.wmu)
	c.fr.ReadMetaHeaders = hpack.NewDecoder(4096, nil)
	c.fr.MaxHeaderListSize = 1 << 20
	c.wmu.Lock()
	c.fr.WriteSettings(http2.Setting{ID: http2.SettingInitialWindowSize, Val: uint32(*window)},
		http2.Setting{ID: http2.SettingMaxConcurrentStreams, Val: uint32(*maxStreams)})
	c.wmu.Unlock()

	// When the connection ends, so do the responses that wait for something
	defer func() {
		c.wmu.Lock()
		for _, st := range c.open {
			st.gone = true
			select {
			case <-st.reset:
			default:
				close(st.reset)
			}
		}
		c.winCond.Broadcast()
		c.wmu.Unlock()
	}()

	connRecvWin := int64(65535)
	for {
		f, err := c.fr.ReadFrame()
		if err != nil {
			return
		}
		switch f := f.(type) {
		case *http2.SettingsFrame:
			if f.IsAck() {
				// RFC 9113, 6.9.2: the new initial window applies to open streams
				// as a delta once the client has acknowledged it.
				c.wmu.Lock()
				c.acked = true
				for _, st := range c.open {
					st.recvWin += int64(*window) - 65535
				}
				c.wmu.Unlock()
				continue
			}
			f.ForeachSetting(func(s http2.Setting) error {
				if s.ID == http2.SettingInitialWindowSize {
					c.wmu.Lock()
					delta := int64(s.Val) - c.peerInitialWin
					c.peerInitialWin = int64(s.Val)
					for _, st := range c.open {
						st.sendWin += delta
					}
					c.winCond.Broadcast()
					c.wmu.Unlock()
				}
				if s.ID == http2.SettingEnablePush && s.Val != 0 {
					log.Printf("client enabled push")
				}
				return nil
			})
			c.wmu.Lock()
			c.fr.WriteSettingsAck()
			c.wmu.Unlock()
		case *http2.MetaHeadersFrame:
			s := &stream{id: f.StreamID, recvWin: 65535, reset: make(chan struct{})}
			c.wmu.Lock()
			acked := c.acked
			if acked {
				s.recvWin = int64(*window)
			}
			s.sendWin = c.peerInitialWin
			active := len(c.open)
			c.wmu.Unlock()
			if uint(active) >= *maxStreams && !acked {
				// The client could not know the limit yet: refuse the stream, as
				// RFC 9113, 5.1.2 allows; the client may retry it.
				log.Printf("refused stream %d before SETTINGS ACK (%d open)", f.StreamID, active)
				c.wmu.Lock()
				c.fr.WriteRSTStream(f.StreamID, http2.ErrCodeRefusedStream)
				c.wmu.Unlock()
				continue
			}
			if uint(active) >= *maxStreams {
				log.Printf("PROTOCOL_ERROR: %d streams open, limit %d", active+1, *maxStreams)
				c.wmu.Lock()
				c.fr.WriteGoAway(f.StreamID, http2.ErrCodeProtocol, []byte("too many streams"))
				c.wmu.Unlock()
				return
			}
			for _, hf := range f.Fields {
				switch hf.Name {
				case ":path":
					s.path = hf.Value
					if u, err := url.ParseRequestURI(hf.Value); err == nil {
						s.path = u.Path
						s.query = u.Query()
					}
				case ":method":
					s.method = hf.Value
				}
				if strings.ToLower(hf.Name) != hf.Name {
					log.Printf("upper case header name %q", hf.Name)
				}
				if hf.Name == "connection" || hf.Name == "host" || hf.Name == "transfer-encoding" {
					log.Printf("connection-specific header %q", hf.Name)
				}
			}
			c.wmu.Lock()
			c.open[s.id] = s
			c.wmu.Unlock()
			if f.StreamEnded() {
				s.ended = true
				go c.respond(s)
			}
		case *http2.DataFrame:
			c.wmu.Lock()
			s := c.open[f.StreamID]
			c.wmu.Unlock()
			n := int64(len(f.Data()))
			if s == nil {
				continue
			}
			s.recvWin -= int64(f.Length)
			connRecvWin -= int64(f.Length)
			if s.recvWin < 0 || connRecvWin < 0 {
				log.Printf("FLOW_CONTROL_ERROR: client sent beyond the window on stream %d", s.id)
				c.wmu.Lock()
				c.fr.WriteGoAway(f.StreamID, http2.ErrCodeFlowControl, nil)
				c.wmu.Unlock()
				return
			}
			s.body.Write(f.Data())
			// Give the window back in small steps, to make the client wait.
			c.wmu.Lock()
			if n > 0 {
				c.fr.WriteWindowUpdate(0, uint32(f.Length))
				c.fr.WriteWindowUpdate(s.id, uint32(f.Length))
			}
			c.wmu.Unlock()
			s.recvWin += int64(f.Length)
			connRecvWin += int64(f.Length)
			if f.StreamEnded() {
				s.ended = true
				go c.respond(s)
			}
		case *http2.WindowUpdateFrame:
			c.wmu.Lock()
			if f.StreamID == 0 {
				c.sendWin += int64(f.Increment)
			} else if s := c.open[f.StreamID]; s != nil {
				s.sendWin += int64(f.Increment)
			}
			c.winCond.Broadcast()
			c.wmu.Unlock()
		case *http2.RSTStreamFrame:
			c.wmu.Lock()
			if s := c.open[f.StreamID]; s != nil {
				s.ended = true
				s.gone = true
				select {
				case <-s.reset:
				default:
					close(s.reset)
				}
			}
			c.winCond.Broadcast()
			c.wmu.Unlock()
		case *http2.PingFrame:
			if !f.IsAck() {
				c.wmu.Lock()
				c.fr.WritePing(true, f.Data)
				c.wmu.Unlock()
			}
		case *http2.GoAwayFrame:
			log.Printf("client GOAWAY %v", f.ErrCode)
			return
		}
	}
}

type connKey struct{}

// serveStd is Go's HTTP server: HTTP/2 or HTTP/1.1 as negotiated.
func serveStd(cert tls.Certificate) {
	mux := http.NewServeMux()
	mux.HandleFunc("/proto", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprintf(w, "%s conn=%d", r.Proto, r.Context().Value(connKey{}))
	})
	mux.HandleFunc("/redirect", func(w http.ResponseWriter, r *http.Request) {
		// 302 to everything after "to=", taken as it is
		_, target, _ := strings.Cut(r.URL.RawQuery, "to=")
		w.Header().Set("Location", target)
		w.WriteHeader(http.StatusFound)
	})
	mux.HandleFunc("/slow", func(w http.ResponseWriter, r *http.Request) {
		ms, _ := strconv.Atoi(r.URL.Query().Get("ms"))
		n, _ := strconv.Atoi(r.URL.Query().Get("n"))
		w.Header().Set("Content-Length", strconv.Itoa(n*1024))
		for i := 0; i < n; i++ {
			select {
			case <-r.Context().Done():
				return
			case <-time.After(time.Duration(ms) * time.Millisecond):
			}
			w.Write(bytes.Repeat([]byte{byte('a' + i%26)}, 1024))
			w.(http.Flusher).Flush()
		}
	})
	server := &http.Server{
		Addr:      *addr,
		Handler:   mux,
		TLSConfig: &tls.Config{Certificates: []tls.Certificate{cert}},
		ConnContext: func(ctx context.Context, c net.Conn) context.Context {
			n := connCount.Add(1)
			log.Printf("conn %d: from %s", n, c.RemoteAddr())
			return context.WithValue(ctx, connKey{}, n)
		},
	}
	if *noH2 {
		// A non-nil, empty map turns HTTP/2 off
		server.TLSNextProto = map[string]func(*http.Server, *tls.Conn, http.Handler){}
	}
	log.Printf("listening on %s, net/http, HTTP/2 %v", *addr, !*noH2)
	log.Fatal(server.ListenAndServeTLS("", ""))
}

// serveProxy is an HTTP proxy for CONNECT only.
func serveProxy() {
	ln, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("listening on %s, CONNECT proxy", *addr)
	for {
		client, err := ln.Accept()
		if err != nil {
			log.Fatal(err)
		}
		go func() {
			defer client.Close()
			// The request header, a byte at a time: what follows is the client's TLS
			var header []byte
			one := make([]byte, 1)
			for !bytes.HasSuffix(header, []byte("\r\n\r\n")) && len(header) < 8192 {
				if _, err := io.ReadFull(client, one); err != nil {
					return
				}
				header = append(header, one[0])
			}
			fields := strings.Fields(string(header))
			if len(fields) < 3 || fields[0] != "CONNECT" {
				io.WriteString(client, "HTTP/1.1 405 Method Not Allowed\r\n\r\n")
				return
			}
			log.Printf("CONNECT %s", fields[1])
			_, port, _ := net.SplitHostPort(fields[1])
			// The origins of the tests are on this machine, under names only the guest knows
			origin, err := net.Dial("tcp", net.JoinHostPort("127.0.0.1", port))
			if err != nil {
				io.WriteString(client, "HTTP/1.1 502 Bad Gateway\r\n\r\n")
				return
			}
			defer origin.Close()
			io.WriteString(client, "HTTP/1.1 200 Connection established\r\n\r\n")
			go io.Copy(origin, client)
			io.Copy(client, origin)
		}()
	}
}

// serveStall accepts connections and never sends anything.
func serveStall() {
	ln, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("listening on %s, never answering", *addr)
	for {
		c, err := ln.Accept()
		if err != nil {
			log.Fatal(err)
		}
		log.Printf("accepted %s", c.RemoteAddr())
		go func() {
			io.Copy(io.Discard, c)
			log.Printf("closed %s", c.RemoteAddr())
			c.Close()
		}()
	}
}

func main() {
	flag.Parse()
	if *proxy {
		serveProxy()
	}
	if *stallTLS {
		serveStall()
	}
	cert, err := tls.LoadX509KeyPair(*certFile, *keyFile)
	if err != nil {
		log.Fatal(err)
	}
	if *std {
		serveStd(cert)
	}
	ln, err := tls.Listen("tcp", *addr, &tls.Config{Certificates: []tls.Certificate{cert},
		NextProtos: []string{"h2"}})
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("listening on %s, window %d, max streams %d", *addr, *window, *maxStreams)
	for {
		c, err := ln.Accept()
		if err != nil {
			log.Fatal(err)
		}
		go serve(c)
	}
}
