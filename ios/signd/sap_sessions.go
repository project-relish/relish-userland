// Added to ipatool's package internal/sap by signd-install.sh: more SAP sessions in the engine that NewSigner started, for
// apps that do the setup with their own server (Siri). Project Relish, MIT.
package sap

import "errors"

const sessionVersion = supportedVersion // assistantd and Osprey ask for 200 as well

// OpenSession makes a session that has not talked to a server yet. hardware may be empty: no hardware ID.
func (s *Signer) OpenSession(hardware []byte) (uint64, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return 0, errSignerClosed
	}
	return s.machine.Initialize(hardware)
}

// Exchange takes the server's certificate or answer and returns what to send; more says whether another answer is due.
func (s *Signer) Exchange(session uint64, hardware, input []byte) (output []byte, more bool, err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return nil, false, errSignerClosed
	}
	output, state, err := s.machine.Exchange(sessionVersion, hardware, session, input)
	if err != nil {
		return nil, false, err
	}
	if state != 0 && state != 1 {
		return nil, false, errors.New("SAP exchange ended in an unknown state")
	}
	return output, state == 1, nil
}

// SignIn signs with a session that is set up.
func (s *Signer) SignIn(session uint64, input []byte) ([]byte, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return nil, errSignerClosed
	}
	return s.machine.Sign(session, input)
}

func (s *Signer) CloseSession(session uint64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return nil
	}
	return s.machine.Teardown(session)
}
