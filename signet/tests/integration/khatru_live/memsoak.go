// SPDX-License-Identifier: MIT
//
// Request-correlated retention gate: successful sign_event requests run
// through reply publication and relay OK (plus the CAS audit publish that
// sign_event performs), sampling the measured daemon's /proc memory against
// the count of successful replies. Linux only; it fails visibly elsewhere.
package main

import (
	"bufio"
	"encoding/json"
	"strings"

	"fiatjaf.com/nostr"
	"fiatjaf.com/nostr/nip44"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"strconv"
	"time"
)

type memSample struct {
	replies        int
	rssKiB, hwmKiB int64
	threads, fds   int64
}

// daemonPID resolves the measured signetd process: the child itself, or the
// process a -wrap prefix (heaptrack) eventually execs. signetd makes itself
// non-dumpable, so /proc/<pid>/exe is unreadable; match the command name.
func daemonPID(child int, bin string, wrapped bool) int {
	if !wrapped {
		return child
	}
	want := filepath.Base(bin)
	if len(want) > 15 {
		want = want[:15]
	}
	for deadline := time.Now().Add(10 * time.Second); time.Now().Before(deadline); time.Sleep(100 * time.Millisecond) {
		dirs, _ := os.ReadDir("/proc")
		for _, d := range dirs {
			pid, err := strconv.Atoi(d.Name())
			if err != nil || pid == child {
				continue
			}
			if comm, _ := os.ReadFile(fmt.Sprintf("/proc/%d/comm", pid)); strings.TrimSpace(string(comm)) == want {
				return pid
			}
		}
	}
	log.Fatalf("measured %s process not found under /proc", want)
	return 0
}

func sampleProc(pid, replies int) memSample {
	f, err := os.Open(fmt.Sprintf("/proc/%d/status", pid))
	must(err)
	defer f.Close()
	s := memSample{replies: replies}
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		k, v, ok := strings.Cut(sc.Text(), ":")
		if !ok {
			continue
		}
		n, _ := strconv.ParseInt(strings.Fields(v + " 0")[0], 10, 64)
		switch k {
		case "VmRSS":
			s.rssKiB = n
		case "VmHWM":
			s.hwmKiB = n
		case "Threads":
			s.threads = n
		}
	}
	s.fds = -1 // unreadable without CAP_SYS_PTRACE: the daemon is non-dumpable
	if fds, err := os.ReadDir(fmt.Sprintf("/proc/%d/fd", pid)); err == nil {
		s.fds = int64(len(fds))
	}
	return s
}

// slope is the least-squares KiB-per-reply fit of y against replies.
func slope(xs []memSample, y func(memSample) int64) float64 {
	var n, sx, sy, sxx, sxy float64
	for _, s := range xs {
		x, v := float64(s.replies), float64(y(s))
		n, sx, sy, sxx, sxy = n+1, sx+x, sy+v, sxx+x*x, sxy+x*v
	}
	if n < 2 || n*sxx == sx*sx {
		return 0
	}
	return (n*sxy - sx*sy) / (n*sxx - sx*sx)
}

// soakConnect is the setup pairing's [bunker pubkey, secret]: a restarted
// client re-sends it, and signet accepts it as the client's own former secret.
var soakConnect []string

// soakRequest builds one request and checks its successful result.
type soakRequest struct {
	params func(n int) []string
	check  func(result string) bool
}

func newSoakRequest(method string, payload int,
	publish func(string, ...string) (string, chan struct{}),
	await func(string, chan struct{}) bool, track *tracker) soakRequest {
	text := func(n int) string {
		s := fmt.Sprintf("memsoak %d ", n)
		return s + strings.Repeat("x", max(payload-len(s), 0))
	}
	switch method {
	case "sign_event":
		return soakRequest{
			params: func(n int) []string {
				unsigned, _ := json.Marshal(map[string]any{"kind": 1, "content": text(n),
					"tags": [][]string{}, "created_at": time.Now().Unix()})
				return []string{string(unsigned)}
			},
			check: func(res string) bool {
				var ev struct{ Sig string }
				return json.Unmarshal([]byte(res), &ev) == nil && len(ev.Sig) == 128
			},
		}
	case "connect":
		return soakRequest{params: func(int) []string { return soakConnect },
			check: func(res string) bool { return res == "ack" }}
	case "get_public_key":
		return soakRequest{params: func(int) []string { return nil },
			check: func(res string) bool { return len(res) == 64 }}
	case "nip44_encrypt", "nip44_decrypt":
		id, ch := publish("get_public_key")
		if !await(id, ch) {
			log.Fatal("soak setup: get_public_key got no reply")
		}
		track.Lock()
		agentHex, _, _ := strings.Cut(track.result[id], "|")
		track.Unlock()
		agent, err := nostr.PubKeyFromHex(agentHex)
		must(err)
		peerSK := nostr.Generate()
		conv, err := nip44.GenerateConversationKey(agent, peerSK)
		must(err)
		peer := peerSK.Public().Hex()
		if method == "nip44_encrypt" {
			return soakRequest{params: func(n int) []string { return []string{peer, text(n)} },
				check: func(res string) bool {
					plain, err := nip44.Decrypt(res, conv)
					return err == nil && strings.HasPrefix(plain, "memsoak ")
				}}
		}
		return soakRequest{
			params: func(n int) []string {
				ct, err := nip44.Encrypt(text(n), conv)
				must(err)
				return []string{peer, ct}
			},
			check: func(res string) bool { return strings.HasPrefix(res, "memsoak ") },
		}
	}
	log.Fatalf("unknown -soak-method %q", method)
	return soakRequest{}
}

func memorySoak(pid, total, warmup, every int, maxSlope float64, interval time.Duration,
	method string, payload int,
	publish func(string, ...string) (string, chan struct{}),
	await func(string, chan struct{}) bool, track *tracker, done chan error, probe func(n int)) bool {
	if every < 1 || warmup < 0 || warmup >= total {
		log.Fatalf("soak needs sample-every >= 1 and 0 <= sign-warmup < sign-requests")
	}
	req := newSoakRequest(method, payload, publish, await, track)
	var fit []memSample
	first := sampleProc(pid, 0)
	log.Printf("MEM replies=0 rss_kib=%d hwm_kib=%d threads=%d fds=%d", first.rssKiB, first.hwmKiB, first.threads, first.fds)
	t0 := time.Now()
	for ok := 1; ok <= total; ok++ {
		select {
		case err := <-done:
			log.Fatalf("signetd exited mid-soak: %v", err)
		case <-time.After(time.Until(t0.Add(time.Duration(ok-1) * interval))):
		}
		probe(ok)
		id, ch := publish(method, req.params(ok)...)
		if !await(id, ch) {
			log.Printf("FAIL soak %s: no reply after %d successful", id, ok-1)
			return false
		}
		track.Lock()
		res := track.result[id]
		track.Unlock()
		result, errText, _ := strings.Cut(res, "|")
		if errText != "" || !req.check(result) {
			log.Printf("FAIL soak %s: %s did not succeed (%.120q)", id, method, res)
			return false
		}
		if ok%every == 0 || ok == total {
			s := sampleProc(pid, ok)
			log.Printf("MEM replies=%d rss_kib=%d hwm_kib=%d threads=%d fds=%d", s.replies, s.rssKiB, s.hwmKiB, s.threads, s.fds)
			if ok > warmup {
				fit = append(fit, s)
			}
		}
	}
	if len(fit) < 2 {
		log.Printf("FAIL soak: %d post-warm-up samples; lower -sample-every", len(fit))
		return false
	}
	rss := slope(fit, func(s memSample) int64 { return s.rssKiB })
	mid, last := fit[len(fit)/2], fit[len(fit)-1]
	log.Printf("SOAK method=%s payload=%d replies=%d warmup=%d elapsed=%v rss_slope_kib_per_reply=%.3f threads_slope=%.4f fds_slope=%.4f hwm_mid=%d hwm_end=%d bound=%.3f",
		method, payload, total, warmup, time.Since(t0).Round(time.Second), rss,
		slope(fit, func(s memSample) int64 { return s.threads }), slope(fit, func(s memSample) int64 { return s.fds }),
		mid.hwmKiB, last.hwmKiB, maxSlope)
	if rss > maxSlope {
		log.Printf("FAIL soak: RSS retains %.3f KiB per successful reply (bound %.3f)", rss, maxSlope)
		return false
	}
	return true
}

// idleSoak samples a relay-connected daemon that receives no requests. Pool
// workers, timers and relay keepalives run on their own; growth here is
// time-driven, not request-driven. The first quarter is warm-up.
func idleSoak(pid int, length time.Duration, everySec int, maxPerMin float64, done chan error) bool {
	if everySec < 1 {
		everySec = 1
	}
	step := time.Duration(everySec) * time.Second
	t0 := time.Now()
	var fit []memSample
	for at := time.Duration(0); at <= length; at += step {
		select {
		case err := <-done:
			log.Fatalf("signetd exited mid-idle: %v", err)
		case <-time.After(time.Until(t0.Add(at))):
		}
		s := sampleProc(pid, int(at/time.Second))
		log.Printf("IDLE t=%ds rss_kib=%d hwm_kib=%d threads=%d fds=%d", s.replies, s.rssKiB, s.hwmKiB, s.threads, s.fds)
		if at >= length/4 {
			fit = append(fit, s)
		}
	}
	if len(fit) < 2 {
		log.Printf("FAIL idle: %d post-warm-up samples; lower -sample-every", len(fit))
		return false
	}
	perMin := slope(fit, func(s memSample) int64 { return s.rssKiB }) * 60
	log.Printf("IDLE-SOAK length=%v rss_slope_kib_per_min=%.2f threads_slope_per_min=%.3f bound=%.2f",
		length, perMin, slope(fit, func(s memSample) int64 { return s.threads })*60, maxPerMin)
	if perMin > maxPerMin {
		log.Printf("FAIL idle: RSS grows %.2f KiB/min with no requests (bound %.2f)", perMin, maxPerMin)
		return false
	}
	return true
}
