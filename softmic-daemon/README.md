# softmic-daemon PoC

This is a non standard PoC implementation to stream raw audio from Voice input
Source(s) to Application layer for Testing purpose - specifically to unblock
YouTube pre-cert requirements mandatory to community stack. It should not be
used in production.

`softmic-daemon` accepts the controlMgr AOWS stream over WSS on IPv4 and IPv6
loopback, and exposes one plain WebSocket listener per configured app on both
address families. Forwarding is enabled only while the corresponding app ID is
in the LifecycleManager `ACTIVE` state and an upstream WebSocket is connected.

The app listener is intentionally unauthenticated. Each app config must set
both `outwardAddress` (IPv6) and `outwardAddressV4` (IPv4); both listeners use
the configured `outwardPort`. Bind these only to interfaces reachable by the
intended app containers. The supplied configuration uses `::1` and
`127.0.0.1` as safe local defaults; replace them with the private addresses
reachable from the containers when needed.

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

Daemon debug logging is disabled by default. Set `SOFTMIC_DEBUG=1` (or `true`)
to enable `log_debug` messages. For a manual run:

```sh
SOFTMIC_DEBUG=1 /usr/bin/softmic-daemon /etc/softmic/softmic.json
```

For systemd, create an override with `systemctl edit softmic-daemon.service`:

```ini
[Service]
Environment=SOFTMIC_DEBUG=1
```

Then restart the service for the setting to take effect.

## TLS Certificate Setup

Generate the key and self-signed certificate outside the source tree. This
example covers the default `localhost` URL plus loopback IPv4 and IPv6; add a
SAN for the actual host or IP if controlMgr connects using a different name.

Sample steps to run on target platform:
```sh
umask 077
mkdir -p /tmp/softmic-certs
openssl req -x509 -newkey rsa:2048 -sha256 -nodes -days 3650 \
	-keyout /tmp/softmic-certs/server.key \
	-out /tmp/softmic-certs/server.crt \
	-subj "/CN=localhost" \
	-addext "subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1" \
	-addext "basicConstraints=critical,CA:TRUE"
chmod 600 /tmp/softmic-certs/server.key
```

Install the files at the paths configured in `config/softmic.json` (default:
`/etc/softmic/server.crt` and `/etc/softmic/server.key`). The service runs as
`softmic`, so make the key readable by that account but not other users. Also
install `server.crt` as a trust anchor in the device's OpenSSL default trust
store used by xr-voice-sdk. On systems with `update-ca-certificates`, for
example:

```sh
addgroup -S softmic
adduser -S -D -H -G softmic -s /sbin/nologin softmic
systemctl restart softmic-daemon.service

mkdir -p /etc/softmic
cp /tmp/softmic-certs/server.crt /etc/softmic/server.crt
cp /tmp/softmic-certs/server.key /etc/softmic/server.key
chown root:softmic /etc/softmic /etc/softmic/server.crt /etc/softmic/server.key
chmod 0750 /etc/softmic
chmod 0644 /etc/softmic/server.crt
chmod 0640 /etc/softmic/server.key
mkdir -p /usr/local/share/ca-certificates
cp /tmp/softmic-certs/server.crt /usr/local/share/ca-certificates/softmic-local.crt
chmod 0644 /usr/local/share/ca-certificates/softmic-local.crt
update-ca-certificates

ls -ld /etc/softmic
ls -l /etc/softmic/server.key
id softmic

chown root:softmic /etc/softmic /etc/softmic/server.key
chmod 0750 /etc/softmic
chmod 0640 /etc/softmic/server.key
systemctl restart softmic-daemon.service
```

The certificate's SAN must match the host in the configured `aowss://` URL;
do not disable certificate or hostname verification to work around a mismatch.

## Sample Test App

Enable `SOFTMIC_BUILD_TEST_APP` when configuring, then build and run the
console client:

```sh
cmake -S . -B build -DSOFTMIC_BUILD_TEST_APP=ON
cmake --build build --target softmic-test-app
softmic-test-app 127.0.0.1 9881 /mic
```

This matches the sample `outwardAddressV4` and `outwardPort` in
`config/softmic.json`. If you change those settings, pass the matching address
and port. The client sends `SYNC_REQ`, prints returned SYNC/control messages,
and reports the size and cumulative byte count of each binary audio frame.
Stop it with Ctrl-C.

The initial PoC requires a lifecycle transition after daemon startup; querying
the current active-app snapshot and recovery after a daemon crash are not yet
implemented.

The systemd unit connects to Thunder JSON-RPC at `127.0.0.1:9998` using
`THUNDER_ACCESS`. If Thunder uses a different address on the target, override
that environment variable in a systemd drop-in before starting the daemon.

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

inherit cmake pkgconfig systemd useradd

USERADD_PACKAGES = "${PN}"
GROUPADD_PARAM:${PN} = "--system softmic"
USERADD_PARAM:${PN} = "--system --home-dir /nonexistent --no-create-home --shell /sbin/nologin --gid softmic softmic"
SYSTEMD_SERVICE:${PN} = "softmic-daemon.service"

DEPENDS += "openssl nopoll wpeframework"
RDEPENDS:${PN} += "openssl nopoll wpeframework"

EXTRA_OECMAKE += "-DCMAKE_BUILD_TYPE=Release -DSOFTMIC_BUILD_TEST_APP=ON"

FILES:${PN} += " /etc/* /lib/systemd/"
```
