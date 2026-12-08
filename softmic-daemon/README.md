# softmic-daemon PoC

This is a non standard PoC implementation to stream raw audio from Voice input
Source(s) to Application layer for Testing purpose - specifically to unblock
YouTube pre-cert requirements mandatory to community stack. It should not be
used in production.

`softmic-daemon` accepts the controlMgr AOWS stream over WSS and exposes one
plain WebSocket listener per configured app. Forwarding is enabled only while
the corresponding app ID is in the LifecycleManager `ACTIVE` state and an
upstream WebSocket is connected.

The app listener is intentionally unauthenticated. Bind `outwardAddress` only
to an interface reachable by the intended app containers. The supplied
configuration uses `::1` as a safe local default; replace it with the private
IPv6 address reachable from the containers.

Configure controlMgr's AOWS destination as
`aowss://localhost:<inward.port>/mic`. The daemon certificate must be trusted
by the device's OpenSSL default trust paths used by xr-voice-sdk. Install the
self-signed certificate as a trust anchor and include a SAN for the configured
host. `require_secure_url` must remain enabled.

Larboard connects with `SB_SOFTMIC_URL=ws://<daemon-address>:<outwardPort>/mic`.
It sends `{"type":"SYNC_REQ","version":1}` after connecting. The daemon
replies with a JSON `SYNC` state message and sends subsequent `SYNC` messages
when lifecycle or upstream state changes. Audio is sent as binary WebSocket
messages. The Larboard client uses POSIX sockets and has no additional
WebSocket-library dependency.

Set `SB_SOFTMIC_LOG_LEVEL` to `ERROR`, `WARNING`, `INFO`, or `DEBUG` to filter
Larboard microphone-client logs independently. The default is `WARNING`.

Enable `SOFTMIC_BUILD_TEST_APP` to build and install `softmic-test-app`, a
console client for exercising an app's outward WebSocket endpoint without
running Larboard:

```sh
cmake -S . -B build -DSOFTMIC_BUILD_TEST_APP=ON
cmake --build build --target softmic-test-app
softmic-test-app <daemon-address> <outward-port> [/mic]
```

It sends `SYNC_REQ`, prints returned SYNC/control messages, and reports the
size and cumulative byte count of each binary audio frame. Stop it with Ctrl-C.

The initial PoC requires a lifecycle transition after daemon startup; querying
the current active-app snapshot and recovery after a daemon crash are not yet
implemented.

### Sample bitbake recipe to build this

```bitbake
SUMMARY = "softmic-daemon PoC"
DESCRIPTION = "Stream raw Voice input audio to local application containers"
LICENSE = "CLOSED"

SRC_URI = "${CMF_GITHUB_ROOT}/feature-test-tools;${CMF_GITHUB_SRC_URI_SUFFIX}"
SRCREV = "${AUTOREV}"  <=== Replace with SHA
PV = "0.0.1"
PR = "r0"

S = "${WORKDIR}/git/softmic-daemon"

inherit cmake pkgconfig

DEPENDS += "openssl nopoll"
RDEPENDS:${PN} += "openssl nopoll"

EXTRA_OECMAKE += "-DCMAKE_BUILD_TYPE=Release -DSOFTMIC_BUILD_TEST_APP=ON"

FILES:${PN} += " /etc/* /lib/systemd/"
```
