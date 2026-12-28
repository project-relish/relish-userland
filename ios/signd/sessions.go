package main

import (
	"errors"
	"log"
	"os"
	"strconv"
	"strings"

	"github.com/majd/ipatool/v2/internal/sap"
)

// An app's own SAP session (Siri: assistantd talks to its server itself and only has the sums done here).
// How a login can be made. The first works (2026-12-25): no hardware ID, nothing signed. With our hardware ID and the
// phone's Siri name signed, as iOS asks for, the server said InvalidFingerprint. The others are there in case it changes its
// mind: each is used until it is refused, the one that is accepted is kept. From a write-up of a working login
// (zerotistic.blog, "Hey Siri, welcome to my Minecraft server").
var logins = []struct {
	what     string
	hardware []byte
	data     bool
}{
	{"no hardware ID, nothing signed", nil, false},
	{"our hardware ID, nothing signed", config.HardwareID, false},
	{"no hardware ID, name signed", nil, true},
}

const loginFile = "/var/local/signd/siri-login"

var (
	login, kept = readLogin()
	errRefused  = errors.New("the server refused every login this can make; not asking again until the next start")
)

// readLogin returns the login to start with, and whether the server took it before.
func readLogin() (int, bool) {
	b, _ := os.ReadFile(loginFile)
	if n, err := strconv.Atoi(strings.TrimSpace(string(b))); err == nil && n >= 0 && n < len(logins) {
		return n, true
	}
	return 0, false
}

// loginDone hears from Siri whether its server took the login. The one in use may be newer than the answer: the login made
// right after a refusal, before Siri has said so, ends with that connection.
func loginDone(name string, accepted bool, text string) {
	mu.Lock()
	defer mu.Unlock()
	if login >= len(logins) {
		log.Printf("%s: %s", name, text)
		return
	}
	log.Printf("%s: %s [login: %s]", name, text, logins[login].what)
	if accepted {
		kept = true
		if err := os.WriteFile(loginFile, []byte(strconv.Itoa(login)), 0o644); err != nil {
			log.Printf("could not keep that: %v", err)
		}
		return
	}
	if kept { // it was good once: a saved one ran out, or the server changed its mind. A new one of the same kind first
		kept = false
		return
	}
	nextLogin()
}

func nextLogin() {
	_ = os.Remove(loginFile)
	if login++; login < len(logins) {
		log.Printf("next login: %s", logins[login].what)
	} else {
		log.Print(errRefused)
	}
	for len(sessionOrder) > 0 {
		dropSession(sessionOrder[0])
	}
}

type session struct {
	login  int
	engine *sap.Signer // the engine it lives in: gone when that was replaced
	id     uint64
	ready  bool
}

const maxSessions = 8

var (
	sessions     = map[string]*session{} // by the 8 bytes the app chose; mu
	sessionOrder []string
)

func dropSession(key string) {
	if s := sessions[key]; s != nil {
		if s.engine == signer {
			if err := s.engine.CloseSession(s.id); err != nil {
				log.Printf("closing a session: %v", err)
			}
		}
		delete(sessions, key)
	}
	for i, k := range sessionOrder {
		if k == key {
			sessionOrder = append(sessionOrder[:i], sessionOrder[i+1:]...)
			break
		}
	}
}

// exchange returns one byte (1: the server's answer is needed next, 0: set up) and what to send.
func exchange(name, key string, input []byte) ([]byte, error) {
	mu.Lock()
	defer mu.Unlock()
	a, err := get()
	if err != nil {
		return nil, err
	}
	engine, ok := a.(*sap.Signer)
	if !ok {
		return nil, errors.New("this engine has no sessions")
	}
	s := sessions[key]
	if s != nil && s.engine != engine {
		dropSession(key)
		return nil, errors.New("the session is gone (the engine was restarted)")
	}
	if s == nil {
		if login >= len(logins) {
			return nil, errRefused
		}
		if len(sessionOrder) >= maxSessions {
			dropSession(sessionOrder[0])
		}
		id, err := engine.OpenSession(logins[login].hardware)
		if err != nil {
			log.Printf("%s: no session with %s: %v", name, logins[login].what, err)
			nextLogin()
			return nil, err
		}
		s = &session{engine: engine, id: id, login: login}
		sessions[key] = s
		sessionOrder = append(sessionOrder, key)
	}
	output, more, err := engine.Exchange(s.id, logins[s.login].hardware, input)
	if err != nil {
		log.Printf("%s: session setup FAILED with %d bytes from its server: %v", name, len(input), err)
		nextLogin()
		return nil, err
	}
	s.ready = !more
	if more {
		log.Printf("%s: session: %d bytes from its server, %d to send", name, len(input), len(output))
		return append([]byte{1}, output...), nil
	}
	log.Printf("%s: session set up", name)
	return append([]byte{0}, output...), nil
}

func signInSession(key string, input []byte) ([]byte, error) {
	mu.Lock()
	defer mu.Unlock()
	s := sessions[key]
	if s == nil || s.engine != signer || !s.ready {
		return nil, errors.New("no such session, or it is not set up")
	}
	if !logins[s.login].data {
		input = nil
	}
	return s.engine.SignIn(s.id, input)
}
