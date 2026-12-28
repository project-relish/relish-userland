# relish-signd

Stocks (prices and news), the Weather widget and the App Store sign their requests to Apple with code (CoreFP) that does not run on these
phones: `AMSFairPlayGetHardwareInfo ... -42184`. `relish-signd` makes that signature on the phone, `relishsign.dylib` makes the
apps ask it.

- `main.go`, `memory_*.go`: the service. Runs Apple's CoreFP from the OS X 10.9 update in ipatool's engine (x86 code in Unicorn).
- `relishsign.m`, `sign_client.h`: in the apps, the two places where AppleMediaServices signs ask the service. For the App Store's
  pages: one store token is kept instead of a new one for every request, and 429 (too many requests) is waited out.
- Siri: `assistantd` logs in to Apple's Siri server with the same kind of session (`ADDeviceAuthenticationSessionV1`), which iOS cannot
  start here (-42184). `sessions.go` and `sap_sessions.go` keep such sessions; `assistantd` does the talking.
- Build, install, test: `ProjectRelish/scripts/ios/signd-install.sh`.

What Apple is told: the program's own name (`Relish/1.0`), a made-up hardware ID that is the same on every Relish phone, blank
serial numbers. If Apple refuses that, it stops and says so in `/var/local/signd/log`. Siri's login to its server names no hardware at
all and is good for about three days, then Siri makes a new one; the rest of what Siri sends is iOS's own (as iOS on these phones
always does, it names an iPhone model). No Apple Account, no decryption, no attestation, no serial number of a real device; the checks
of Apple's own signatures are not touched.

Apple's files come from Apple's server to the builder's Mac and are never in a repository.

Credits: [ipatool](https://github.com/majd/ipatool) (MIT) for the engine; HakiOS and Scion (MIT) for running it on a phone; zerotistic.blog's
write-up of Siri's login.
[Unicorn](https://github.com/unicorn-engine/unicorn) is GPL-2.0: a built `relish-signd` is a GPL-2.0 program (our source here is MIT).
