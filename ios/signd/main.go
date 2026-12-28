// relish-signd: signs requests to Apple's media services (Stocks, News, Weather) on the phone.
//
// Those requests carry X-Apple-ActionSignature, made by Apple's own CoreFP. The iOS one does not run on these phones
// (error -42184), so this runs Apple's CoreFP from the OS X 10.9 update in ipatool's engine (Unicorn). No sign-in, no
// decryption, no identity of a real device: the hardware ID below is made up and the same on every Relish phone, serial
// numbers are blank, and Apple is told the program's own name. If Apple refuses that, it stops asking.
//
// Built inside a copy of ipatool v2.7.0 by ProjectRelish/scripts/ios/signd-install.sh. The idea and the engine:
// majd/ipatool (MIT); a signer on the phone: HakiOS and Scion (MIT). Project Relish, MIT.
//
// Siri signs in to its own server with the same code, in a session of its own (sessions.go), without a hardware ID.
// There the phone's Siri talks to Apple itself; only the sums are done here.
//
// Protocol on the socket, one request a connection (sign_client.h is the other side):
//
//	ask:    what (1 byte), length of the name (1), length of the data (4, little-endian), name, data
//	        'S' sign; 'H' hello, the text is only logged; 'Y' / 'N' Siri's server took / refused the login;
//	        with 8 bytes that name a session first in the data:
//	        'X' exchange (answer: 1 = more to come / 0 = set up, then what to send), 'Z' sign, 'D' done with it
//	answer: 0 = good / 1 = error, length (4, little-endian), signature or error text
package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"runtime/debug"
	"strings"
	"sync"
	"time"

	"github.com/majd/ipatool/v2/internal/sap"
)

const maxInput = 4 << 20

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0x02, 'R', 'L', 'I', 'S', 'H'}, // 02: "made up, not a real device's"
}

var (
	mu       sync.Mutex
	signer   sap.ActionSigner
	failed   error
	failedAt time.Time
	refused  bool
)

// get returns the signer, making it (a handshake with Apple) if there is none. mu is held.
func get() (sap.ActionSigner, error) {
	if signer != nil {
		return signer, nil
	}
	if refused || (failed != nil && time.Since(failedAt) < 10*time.Second) {
		return nil, failed
	}
	started := time.Now()
	s, err := sap.NewSigner(context.Background(), config)
	if err != nil {
		failed, failedAt = err, time.Now()
		// 4xx: Apple's answer to who we are, not a network problem
		if strings.Contains(err.Error(), "apple returned 4") {
			refused = true
			log.Printf("APPLE REFUSED the setup: %v. Not asking again until the next start.", err)
		}
		return nil, err
	}
	signer, failed = s, nil
	debug.FreeOSMemory()
	log.Printf("ready: setup accepted by Apple (%.1f s)", time.Since(started).Seconds())
	return signer, nil
}

func sign(data []byte) ([]byte, error) {
	mu.Lock()
	defer mu.Unlock()
	s, err := get()
	if err != nil {
		return nil, err
	}
	signature, err := s.Sign(data)
	if err == nil {
		return signature, nil
	}
	log.Printf("signing failed (%v): a new session", err)
	_ = signer.Close()
	signer = nil
	if s, err = get(); err != nil {
		return nil, err
	}
	return s.Sign(data)
}

func answer(c net.Conn, status byte, body []byte) {
	out := make([]byte, 5, 5+len(body))
	out[0] = status
	binary.LittleEndian.PutUint32(out[1:], uint32(len(body)))
	_, _ = c.Write(append(out, body...))
}

func serve(c net.Conn) {
	defer c.Close()
	_ = c.SetReadDeadline(time.Now().Add(10 * time.Second))
	head := make([]byte, 6)
	if _, err := io.ReadFull(c, head); err != nil {
		return
	}
	size := binary.LittleEndian.Uint32(head[2:])
	if size > maxInput {
		answer(c, 1, []byte("too long"))
		return
	}
	body := make([]byte, int(head[1])+int(size))
	if _, err := io.ReadFull(c, body); err != nil {
		return
	}
	name, data := string(body[:head[1]]), body[head[1]:]
	switch head[0] {
	case 'H':
		log.Printf("%s: %q", name, data)
		answer(c, 0, nil)
	case 'S':
		started := time.Now()
		signature, err := sign(data)
		if err != nil {
			log.Printf("%s: %d bytes NOT signed: %v", name, len(data), err)
			answer(c, 1, []byte(err.Error()))
			return
		}
		log.Printf("%s: %d bytes signed (%d) in %d ms", name, len(data), len(signature), time.Since(started).Milliseconds())
		answer(c, 0, signature)
	case 'Y', 'N':
		loginDone(name, head[0] == 'Y', string(data))
		answer(c, 0, nil)
	case 'X', 'Z', 'D':
		if len(data) < 8 {
			answer(c, 1, []byte("no session named"))
			return
		}
		serveSession(c, head[0], name, string(data[:8]), data[8:])
	default:
		answer(c, 1, []byte("unknown request"))
	}
}

func serveSession(c net.Conn, what byte, name, key string, data []byte) {
	var out []byte
	var err error
	switch what {
	case 'X':
		out, err = exchange(name, key, data)
	case 'Z':
		if out, err = signInSession(key, data); err == nil {
			log.Printf("%s: login signed (%d bytes)", name, len(out))
		} else {
			log.Printf("%s: %d bytes NOT signed in its session: %v", name, len(data), err)
		}
	case 'D':
		mu.Lock()
		dropSession(key)
		mu.Unlock()
	}
	if err != nil {
		answer(c, 1, []byte(err.Error()))
		return
	}
	answer(c, 0, out)
}

// useRoots checks Apple's certificates against a file of root certificates, in Go, without iOS's trustd.
func useRoots(path string) error {
	pem, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(pem) {
		return errors.New("no certificates in " + path)
	}
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.TLSClientConfig = &tls.Config{RootCAs: pool, MinVersion: tls.VersionTLS12}
	http.DefaultTransport = transport
	return nil
}

func main() {
	check := flag.Bool("check", false, "set up with Apple once, sign a test, say how it went")
	socket := flag.String("socket", "/var/run/relish-signd.sock", "where apps ask")
	home := flag.String("home", "", "folder with Library/Caches/ipatool/sap (Apple's files)")
	roots := flag.String("roots", "", "root certificates (PEM) instead of the system's")
	flag.Parse()
	if *home != "" {
		_ = os.Setenv("HOME", *home)
	}
	if *roots != "" {
		if err := useRoots(*roots); err != nil {
			log.Fatal(err)
		}
	}
	if *check {
		signature, err := sign([]byte("relish"))
		if err != nil {
			fmt.Println("NOT WORKING:", err)
			os.Exit(1)
		}
		fmt.Printf("WORKS: a signature of %d bytes\n", len(signature))
		return
	}
	log.Printf("started, pid %d; %s", os.Getpid(), raiseMemoryLimit(512))
	if c, err := net.Dial("unix", *socket); err == nil {
		c.Close()
		log.Fatal("another one is running already")
	}
	_ = os.Remove(*socket)
	listener, err := net.Listen("unix", *socket)
	if err != nil {
		log.Fatal(err)
	}
	if err := os.Chmod(*socket, 0o666); err != nil {
		log.Fatal(err)
	}
	go func() { // ready before the first app asks; at boot this waits for Wi-Fi
		for try := 1; try <= 40; try++ {
			mu.Lock()
			_, err := get()
			stop := err == nil || refused
			mu.Unlock()
			if stop {
				return
			}
			if try <= 2 || try%10 == 0 {
				log.Printf("not ready yet (try %d): %v", try, err)
			}
			time.Sleep(15 * time.Second)
		}
	}()
	for {
		c, err := listener.Accept()
		if err != nil {
			log.Fatal(err)
		}
		go serve(c)
	}
}
