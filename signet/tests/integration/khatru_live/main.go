// SPDX-License-Identifier: MIT
//
// Loopback-only acceptance fixture for nostrc-c8rjw: a real Khatru relay plus
// an independent go-nostr NIP-46 client drive ONE signetd process. Nothing on
// the client side shares code with libnostr.
package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"flag"
	"fmt"
	"io"
	"iter"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"fiatjaf.com/nostr"
	"fiatjaf.com/nostr/khatru"
	"fiatjaf.com/nostr/nip44"
)

const bunkerSK = "0101010101010101010101010101010101010101010101010101010101010101"
const provisionerSK = "0202020202020202020202020202020202020202020202020202020202020202"

type store struct {
	sync.Mutex
	events []nostr.Event
}

func (s *store) add(e nostr.Event) { s.Lock(); s.events = append(s.events, e); s.Unlock() }
func (s *store) clear()            { s.Lock(); s.events = nil; s.Unlock() }
func (s *store) query(_ context.Context, f nostr.Filter) iter.Seq[nostr.Event] {
	s.Lock()
	var out []nostr.Event
	for _, e := range s.events {
		if f.Matches(e) {
			out = append(out, e)
		}
	}
	s.Unlock()
	sort.SliceStable(out, func(i, j int) bool { return out[i].CreatedAt > out[j].CreatedAt })
	if f.Limit > 0 && len(out) > f.Limit {
		out = out[:f.Limit]
	}
	return func(yield func(nostr.Event) bool) {
		for _, e := range out {
			if !yield(e) {
				return
			}
		}
	}
}

// selfSigned makes a loopback certificate; its PEM is trusted only by the
// child signetd via SSL_CERT_FILE.
func selfSigned() (tls.Certificate, []byte) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	must(err)
	tmpl := &x509.Certificate{SerialNumber: big.NewInt(1), IsCA: true, BasicConstraintsValid: true,
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(24 * time.Hour),
		KeyUsage:    x509.KeyUsageDigitalSignature | x509.KeyUsageCertSign,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:    []string{"localhost"}, IPAddresses: []net.IP{net.IPv4(127, 0, 0, 1)}}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	must(err)
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key},
		pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
}

// tracker counts replies to each request, decrypted independently.
type tracker struct {
	sync.Mutex
	conv    [32]byte
	client  string
	bunker  string
	replies map[string]int
	result  map[string]string
	waiters map[string]chan struct{}
	seen    map[string]bool
}

func (t *tracker) observe(e nostr.Event) {
	if e.Kind != 24133 || e.PubKey.Hex() != t.bunker || !e.Tags.ContainsAny("p", []string{t.client}) {
		return
	}
	plain, err := nip44.Decrypt(e.Content, t.conv)
	if err != nil {
		log.Fatalf("undecryptable reply %s: %v", e.ID, err)
	}
	var r struct{ ID, Result, Error string }
	if err := json.Unmarshal([]byte(plain), &r); err != nil {
		log.Fatalf("bad reply: %v", err)
	}
	t.Lock()
	defer t.Unlock()
	t.replies[r.ID]++
	t.result[r.ID] = r.Result + "|" + r.Error
	if c := t.waiters[r.ID]; c != nil && t.replies[r.ID] == 1 {
		close(c)
	}
}

// proxy forwards signetd's connections to the relay. freeze() black-holes the
// connections open at that moment in both directions without closing them (a
// half-open path); later connections are forwarded normally.
type proxy struct {
	sync.Mutex
	target string
	frozen []*atomic.Bool
	conns  []net.Conn
}

func (p *proxy) cut() {
	p.Lock()
	defer p.Unlock()
	for _, c := range p.conns {
		c.Close()
	}
	p.conns = nil
}

func (p *proxy) serve(ln net.Listener) {
	for {
		in, err := ln.Accept()
		if err != nil {
			return
		}
		out, err := net.Dial("tcp", p.target)
		if err != nil {
			in.Close()
			continue
		}
		flag := &atomic.Bool{}
		p.Lock()
		p.frozen = append(p.frozen, flag)
		p.conns = append(p.conns, in, out)
		p.Unlock()
		pump := func(dst, src net.Conn) {
			buf := make([]byte, 65536)
			for {
				n, err := src.Read(buf)
				if flag.Load() {
					if err != nil {
						return // swallow the close too: the peer must not learn
					}
					continue
				}
				if n > 0 {
					if _, werr := dst.Write(buf[:n]); werr != nil {
						break
					}
				}
				if err != nil {
					break
				}
			}
			in.Close()
			out.Close()
		}
		go pump(in, out)
		go pump(out, in)
	}
}

func (p *proxy) freeze() {
	p.Lock()
	defer p.Unlock()
	for _, f := range p.frozen {
		f.Store(true)
	}
}

var (
	requestNo atomic.Int64
	opens     atomic.Int64
	reqs      atomic.Int64
	closes    atomic.Int64
)

func must(err error) {
	if err != nil {
		log.Fatal(err)
	}
}

func main() {
	signetd := flag.String("signetd", "", "signetd binary")
	signetctl := flag.String("signetctl", "", "signetctl binary")
	duration := flag.Duration("duration", 6*time.Minute, "live phase length")
	count := flag.Int("requests", 8, "live requests")
	backlog := flag.Int("backlog", 3, "stored requests before startup")
	ping := flag.Duration("ping", 30*time.Second, "Khatru ping period")
	pong := flag.Duration("pong", 60*time.Second, "Khatru read deadline")
	replyWait := flag.Duration("reply-wait", 15*time.Second, "per-request bound")
	auth := flag.Bool("auth", false, "relay requires NIP-42 AUTH for REQ")
	useTLS := flag.Bool("tls", false, "signetd connects over wss:// to a self-signed loopback certificate")
	closeAt := flag.String("close-before", "", "comma-separated live requests (1-based) before which signetd's TCP connection is cut")
	skew := flag.Duration("backlog-skew", 0, "clock offset of the client that wrote the backlog")
	freezeAt := flag.Int("freeze-before", 0, "black-hole signetd's connection just before this live request (1-based)")
	signs := flag.Int("sign-requests", 0, "memory soak: successful sign_event requests after the live phase")
	warmup := flag.Int("sign-warmup", 200, "soak replies excluded from the retention fit")
	every := flag.Int("sample-every", 50, "soak replies between /proc samples")
	maxSlope := flag.Float64("max-kib-per-reply", 1.0, "fail when the post-warm-up RSS slope exceeds this")
	wrap := flag.String("wrap", "", "space-separated command prefix for the measured daemon only (e.g. heaptrack)")
	interval := flag.Duration("sign-interval", 0, "minimum spacing between soak requests (stay inside the per-client replay quota)")
	probe := flag.String("soak-probe", "", "health server path also requested once per soak iteration (e.g. /health)")
	dual := flag.Bool("dual-relay", false, "configure a second relay URL fronting the same Khatru (production names two aliases)")
	method := flag.String("soak-method", "sign_event", "soak method: sign_event, nip44_encrypt, nip44_decrypt, get_public_key or connect (reconnect with the pairing secret)")
	payload := flag.Int("payload-bytes", 64, "soak plaintext size for the nip44 methods")
	cutEvery := flag.Int("soak-cut-every", 0, "cut signetd's relay TCP connections every N soak replies, then wait for readiness")
	idle := flag.Duration("idle", 0, "idle gate: skip pairing and requests; sample the relay-connected daemon for this long")
	maxPerMin := flag.Float64("max-kib-per-min", 16, "idle gate: fail when RSS grows faster than this after warm-up")
	identities := flag.Int("identities", 1, "provisioned identities (production edge-01 runs 52)")
	replayTTL := flag.Int("replay-ttl", 0, "[replay] ttl_seconds for the daemon (0 = daemon default); skew is half of it")
	flag.Parse()
	log.SetFlags(log.Ltime | log.Lmicroseconds)

	db := &store{}
	clientSK := nostr.Generate()
	clientPK := clientSK.Public().Hex()
	bunker := nostr.MustSecretKeyFromHex(bunkerSK).Public()
	bunkerPK := bunker.Hex()
	provPK := nostr.MustSecretKeyFromHex(provisionerSK).Public().Hex()
	conv, err := nip44.GenerateConversationKey(bunker, clientSK)
	must(err)
	track := &tracker{conv: conv, client: clientPK, bunker: bunkerPK, replies: map[string]int{},
		result: map[string]string{}, waiters: map[string]chan struct{}{}}

	rl := khatru.NewRelay()
	rl.PingPeriod, rl.PongWait = *ping, *pong
	keep := func(_ context.Context, e nostr.Event) { db.add(e); track.observe(e) }
	rl.OnEphemeralEvent = keep
	rl.StoreEvent = func(c context.Context, e nostr.Event) error { keep(c, e); return nil }
	rl.QueryStored = db.query
	rl.OnConnect = func(c context.Context) { opens.Add(1) }
	rl.OnRequest = func(c context.Context, f nostr.Filter) (bool, string) {
		if _, ok := khatru.GetAuthed(c); *auth && !ok {
			log.Printf("relay: REQ refused auth-required")
			return true, "auth-required: NIP-46 relay"
		}
		log.Printf("relay: REQ #%d %s", reqs.Add(1), f)
		return false, ""
	}
	rl.OnListenerAdded = func(ws *khatru.WebSocket, ssid int, id string, f nostr.Filter) {
		log.Printf("relay: listener added ssid=%d sid=%s since=%d", ssid, id, f.Since)
	}
	rl.OnListenerRemoved = func(ws *khatru.WebSocket, ssid int, id string, f nostr.Filter) {
		log.Printf("relay: listener removed ssid=%d sid=%s", ssid, id)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	must(err)
	go http.Serve(ln, rl)
	url := "ws://" + ln.Addr().String()
	target, scheme := ln.Addr().String(), "ws://"
	var certPEM []byte
	if *useTLS {
		var cert tls.Certificate
		cert, certPEM = selfSigned()
		tln, err := net.Listen("tcp", "127.0.0.1:0")
		must(err)
		go http.Serve(tls.NewListener(tln, &tls.Config{Certificates: []tls.Certificate{cert}}), rl)
		target, scheme = tln.Addr().String(), "wss://"
	}
	pln, err := net.Listen("tcp", "127.0.0.1:0")
	must(err)
	px := &proxy{target: target}
	go px.serve(pln)
	if *auth {
		rl.ServiceURL = strings.Replace(scheme, "ws", "http", 1) + pln.Addr().String()
	}
	daemonURL := scheme + pln.Addr().String()
	if *dual {
		daemonURL += "," + scheme + target
	}

	dir, err := os.MkdirTemp("", "signet-khatru-")
	must(err)
	defer os.RemoveAll(dir)
	write := func(name, body string, mode os.FileMode) string {
		p := filepath.Join(dir, name)
		must(os.WriteFile(p, []byte(body), mode))
		return p
	}
	hl, err := net.Listen("tcp", "127.0.0.1:0")
	must(err)
	healthPort := hl.Addr().(*net.TCPAddr).Port
	hl.Close()
	replayCfg := ""
	if *replayTTL > 0 {
		replayCfg = fmt.Sprintf("[replay]\nttl_seconds=%d\nskew_seconds=%d\n", *replayTTL, *replayTTL/2)
	}
	cfg := write("signet.conf", replayCfg+fmt.Sprintf("[server]\nhealth_port=%d\n[store]\ndb_path=%s/signet.db\n"+
		"[nostr]\nrelays=%s\nbunker_pubkey=%s\nprovisioner_pubkeys=%s\n[policy_defaults]\ndefault_decision=deny\npolicy_file=%s\n"+
		"[bootstrap]\nport=0\n[dbus]\nunix_enabled=false\n[nip5l]\nenabled=false\n[ssh_agent]\nenabled=false\n[audit]\nstdout=false\n",
		healthPort, dir, daemonURL, bunkerPK, provPK, write("policy.ini", "", 0600)), 0600)
	var env []string
	for _, kv := range os.Environ() {
		if !strings.HasPrefix(kv, "SIGNET_") {
			env = append(env, kv)
		}
	}
	env = append(env, "HOME="+dir,
		"SIGNET_DB_KEY_FILE="+write("master", strings.Repeat("0123456789abcdef", 4)+"\n", 0400),
		"SIGNET_BUNKER_NSEC_FILE="+write("bunker", bunkerSK+"\n", 0600),
		"SIGNET_PROVISIONER_NSEC_FILE="+write("prov", provisionerSK+"\n", 0600))
	if *useTLS {
		env = append(env, "SSL_CERT_FILE="+write("ca.pem", string(certPEM), 0644))
	}
	daemonLog, err := os.Create(filepath.Join(os.TempDir(), "signetd-khatru-live.log"))
	must(err)
	log.Printf("daemon log: %s", daemonLog.Name())

	start := func(wrapped bool) (*exec.Cmd, chan error) {
		argv := []string{*signetd, "-c", cfg}
		if wrapped && *wrap != "" {
			argv = append(strings.Fields(*wrap), argv...)
		}
		c := exec.Command(argv[0], argv[1:]...)
		c.Env, c.Stdout, c.Stderr = env, daemonLog, daemonLog
		must(c.Start())
		done := make(chan error, 1)
		go func() { done <- c.Wait() }()
		return c, done
	}
	status := func(path string) int {
		r, err := http.Get(fmt.Sprintf("http://127.0.0.1:%d%s", healthPort, path))
		if err != nil {
			return 0
		}
		io.Copy(io.Discard, r.Body)
		r.Body.Close()
		return r.StatusCode
	}
	ready := func(done chan error) {
		for deadline := time.Now().Add(30 * time.Second); status("/ready") != 200; time.Sleep(100 * time.Millisecond) {
			select {
			case err := <-done:
				log.Fatalf("signetd exited: %v", err)
			default:
			}
			if time.Now().After(deadline) {
				log.Fatal("signetd never ready")
			}
		}
	}
	ctl := func(args ...string) string {
		c := exec.Command(*signetctl, append([]string{"-c", cfg}, args...)...)
		c.Env = env
		out, err := c.CombinedOutput()
		if err != nil {
			log.Fatalf("signetctl %v: %v\n%s", args[0], err, out)
		}
		return string(out)
	}
	offset := time.Duration(0)
	publish := func(method string, params ...string) (string, chan struct{}) {
		id := fmt.Sprintf("req-%d", requestNo.Add(1))
		if params == nil {
			params = []string{}
		}
		body, _ := json.Marshal(map[string]any{"id": id, "method": method, "params": params})
		ct, err := nip44.Encrypt(string(body), conv)
		must(err)
		ev := nostr.Event{Kind: 24133, CreatedAt: nostr.Now() + nostr.Timestamp(offset/time.Second), Content: ct, Tags: nostr.Tags{{"p", bunkerPK}}}
		must(ev.Sign(clientSK))
		ch := make(chan struct{})
		track.Lock()
		track.waiters[id] = ch
		track.Unlock()
		// A fresh, short-lived publisher per request: never holds signetd's
		// connection open and cannot itself go stale.
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		r, err := nostr.RelayConnect(ctx, url, nostr.RelayOptions{})
		must(err)
		defer r.Close()
		if err := r.Publish(ctx, ev); err != nil {
			log.Fatalf("publish %s: %v", id, err)
		}
		return id, ch
	}
	await := func(id string, ch chan struct{}) bool {
		select {
		case <-ch:
			return true
		case <-time.After(*replyWait):
			return false
		}
	}

	if *idle > 0 {
		daemon, done := start(true)
		ready(done)
		pid := daemonPID(daemon.Process.Pid, *signetd, *wrap != "")
		ok := idleSoak(pid, *idle, *every, *maxPerMin, done)
		must(syscall.Kill(pid, syscall.SIGTERM))
		<-done
		if !ok {
			os.Exit(1)
		}
		return
	}

	// Setup run: provision and pair, then stop. Not the measured daemon.
	setup, setupDone := start(false)
	ready(setupDone)
	ctl("provision", "agent1")
	for i := 2; i <= *identities; i++ {
		ctl("provision", fmt.Sprintf("agent%d", i))
	}
	ctl("set-policy", "agent1", `{"default":"deny","allow_methods":["connect","ping","sign_event","get_public_key","nip44_encrypt","nip44_decrypt"],"allow_kinds":[1]}`)
	secretFile := filepath.Join(dir, "connect-secret")
	ctl("reissue-connect", "agent1", "--out", secretFile)
	secret, err := os.ReadFile(secretFile)
	must(err)
	id, ch := publish("connect", bunkerPK, strings.TrimSpace(string(secret)))
	if !await(id, ch) {
		log.Fatal("setup connect got no reply")
	}
	if track.result[id] != "ack|" {
		log.Fatalf("setup connect refused: %q", track.result[id])
	}
	soakConnect = []string{bunkerPK, strings.TrimSpace(string(secret))}
	must(setup.Process.Signal(syscall.SIGTERM))
	must(<-setupDone)
	db.clear()

	// Stored backlog, then the one measured daemon.
	type item struct {
		id string
		ch chan struct{}
	}
	var all []item
	offset = *skew
	for i := 0; i < *backlog; i++ {
		id, ch := publish("ping")
		all = append(all, item{id, ch})
	}
	offset = 0
	daemon, done := start(true)
	t0 := time.Now()
	ready(done)
	pid := daemonPID(daemon.Process.Pid, *signetd, *wrap != "")
	log.Printf("measured signetd pid=%d ready after %v", pid, time.Since(t0))
	failed := 0
	for _, it := range all {
		if !await(it.id, it.ch) {
			log.Printf("FAIL backlog %s: no reply", it.id)
			failed++
		}
	}
	log.Printf("backlog drained; live phase %v, %d requests", *duration, *count)
	live0 := time.Now()
	for i := 0; i < *count; i++ {
		gap := time.Duration(0)
		if i > 0 {
			gap = *duration / time.Duration(*count-1)
		}
		select {
		case <-time.After(gap): // deliberate idle: the relay's ping/read-deadline cycle runs
		case err := <-done:
			log.Fatalf("signetd exited mid-run: %v", err)
		}
		if i+1 == *freezeAt {
			log.Printf("fault: black-holing signetd's connection")
			px.freeze()
		}
		if strings.Contains(","+*closeAt+",", fmt.Sprintf(",%d,", i+1)) {
			log.Printf("fault: cutting signetd's TCP connection")
			px.cut()
			// Wait (bounded) for the observable outage end: readiness restored
			// after the reconnect, so the request is a live one.
			time.Sleep(time.Second)
			ready(done)
		}
		id, ch := publish("ping")
		all = append(all, item{id, ch})
		ok := await(id, ch)
		log.Printf("live %d/%d %s at +%v replied=%v ready=%d health=%d", i+1, *count, id,
			time.Since(live0).Round(time.Second), ok, status("/ready"), status("/health"))
		if !ok {
			failed++
		}
	}
	if *signs > 0 && !memorySoak(pid, *signs, *warmup, *every, *maxSlope, *interval, *method, *payload, publish, await, track, done,
		func(n int) {
			if *cutEvery > 0 && n > 1 && (n-1)%*cutEvery == 0 {
				px.cut()
				time.Sleep(time.Second) // let the loss register before polling readiness
				ready(done)
			}
			if *probe != "" && status(*probe) != 200 {
				log.Printf("soak probe %s not 200", *probe)
			}
		}) {
		failed++
	}
	for _, it := range all {
		track.Lock()
		n, res := track.replies[it.id], track.result[it.id]
		track.Unlock()
		if n != 1 || res != "pong|" {
			log.Printf("FAIL %s replies=%d result=%q", it.id, n, res)
			failed++
		}
	}
	select {
	case err := <-done:
		log.Fatalf("signetd exited: %v", err)
	default:
	}
	log.Printf("SUMMARY requests=%d failed=%d pid=%d same_pid=%v live=%v opens=%d reqs=%d", len(all), failed, pid,
		daemon.Process.Signal(syscall.Signal(0)) == nil, time.Since(live0).Round(time.Second), opens.Load(), reqs.Load())
	must(syscall.Kill(pid, syscall.SIGTERM))
	<-done
	if failed > 0 {
		os.Exit(1)
	}
}
