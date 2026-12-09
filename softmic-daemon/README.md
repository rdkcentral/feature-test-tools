# softmic-daemon PoC

This non-standard PoC streams raw microphone audio from controlMgr to one
application container over plain WebSockets. It is intended to unblock
application testing and community-stack certification work. It is not a
production voice transport.

## HLA

The following diagram describes the runtime data and control paths:

```mermaid
flowchart LR
    CM[controlMgr / xr-voice-sdk] -->|WSS binary audio frames| I[Ingress WSS endpoint]
    I -->|AOWS frame payload| D[softmic-daemon]
    LM[LifecycleManager] -->|Lifecycle subscription| D
    AM[AppManager] -->|getLoadedApps startup snapshot| D
    D -->|Plain WS JSON control| L[Larboard app client]
    D -->|Plain WS binary audio| L

    subgraph Device
        CM
        I
        D
        LM
        AM
    end

    subgraph App Container
        L
    end
```

Runtime behavior:

- The ingress endpoint listens on `127.0.0.1:<inward.port>` with TLS.
- Only one controlMgr WebSocket connection is accepted.
- Each configured app has an IPv4 listener and, when libwebsockets is built
  with IPv6 support, an optional IPv6 listener.
- Audio is queued only for the currently ACTIVE configured app instance and
  only while the controlMgr upstream is connected.
- Each app endpoint accepts at most one app client.
- The daemon subscribes to `LifecycleManager.onAppLifecycleStateChanged` and
  seeds its startup state by calling `AppManager.getLoadedApps`.
- The queue is bounded to 256 KB per app. When full, oldest frames are dropped.
- `SOFTMIC_ENFORCE_EGRESS_PEERS=ON` additionally rejects egress peers outside
  the active app container by checking the container PID and UID.

## Data Exchange Protocol

The protocol uses WebSocket subprotocol `softmic-egress`, although the sample
client omits subprotocol negotiation. The implementation reserves the following
message types:

| Direction | Opcode | Meaning |
|---|---|---|
| controlMgr to daemon | Binary | Raw audio frame |
| App to daemon | Text | `SYNC_REQ` request |
| Daemon to app | Text | `SYNC` state |
| Daemon to app | Binary | Raw queued audio frame |

The ingress endpoint is not a JSON control protocol. It forwards each binary
`LWS_CALLBACK_RECEIVE` payload as an app binary WebSocket frame. Clients that
require frame boundaries should treat ingress sends as WebSocket binary
messages and should not assume a fixed PCM frame size. Fragment aggregation
is not performed by the daemon.

### Ingress endpoint schema

```json
{
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "softmic-ingress-audio-frame",
  "title": "SoftmicIngressAudioFrame",
  "description": "One raw binary WebSocket payload received from controlMgr.",
  "type": "string",
  "contentEncoding": "binary",
  "contentMediaType": "application/octet-stream",
  "minLength": 1,
  "maxLength": 16384
}
```

The text opcode is ignored on ingress. The configured endpoint is:

```text
WSS ws://127.0.0.1:<inward.port>/mic
```

For controlMgr, use `aowss://localhost:<inward.port>/mic` or an equivalent
host/SAN. The daemon's server certificate must be trusted by the OpenSSL trust
store used by xr-voice-sdk, and `require_secure_url` must remain enabled.

### Egress `SYNC_REQ` schema

App clients send this text frame after connecting:

```json
{
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "softmic-egress-sync-request",
  "title": "SoftmicSyncRequest",
  "type": "object",
  "required": ["type", "version"],
  "properties": {
    "type": { "const": "SYNC_REQ" },
    "version": { "const": 1 }
  },
  "additionalProperties": false
}
```

Example:

```json
{"type":"SYNC_REQ","version":1}
```

### Egress `SYNC` schema

The daemon replies immediately after a request and sends a new state message
when lifecycle or upstream state changes:

```json
{
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "softmic-egress-sync",
  "title": "SoftmicSync",
  "type": "object",
  "required": ["type", "version", "appId", "active", "streaming", "epoch"],
  "properties": {
    "type": { "const": "SYNC" },
    "version": { "const": 1 },
    "appId": { "type": "string", "minLength": 1 },
    "active": { "type": "boolean" },
    "streaming": { "type": "boolean" },
    "epoch": { "type": "integer", "minimum": 0 }
  },
  "additionalProperties": false
}
```

Example:

```json
{
  "type":"SYNC",
  "version":1,
  "appId":"com.rdkcentral.refui",
  "active":true,
  "streaming":true,
  "epoch":7
}
```

`active` means the configured app and, when peer enforcement is enabled, its
active instance match the daemon state. `streaming` requires both `active` and
an established controlMgr ingress connection.

### Egress audio frame schema

Audio frames are binary WebSocket messages with no JSON header:

```json
{
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "softmic-egress-audio-frame",
  "title": "SoftmicEgressAudioFrame",
  "description": "One raw audio payload delivered to an app. Preserve WebSocket payload boundaries.",
  "type": "string",
  "contentEncoding": "binary",
  "contentMediaType": "application/octet-stream",
  "minLength": 1,
  "maxLength": 262144
}
```

## Configuration

The default configuration is `config/softmic.json` and is installed as
`/etc/softmic/softmic.json`:

```json
{
  "inward": {
    "port": 9880,
    "certificate": "/etc/softmic/server.crt",
    "privateKey": "/etc/softmic/server.key"
  },
  "apps": [
    {
      "appId": "com.rdkcentral.refui",
      "outwardAddress": "::1",
      "outwardAddressV4": "127.0.0.1",
      "outwardPort": 9881
    }
  ]
}
```

Configuration rules:

- `inward.port` must be non-zero and distinct from every app outward port.
- Both TLS file paths must exist when the daemon starts.
- `appId` and `outwardPort` must be unique within the configuration.
- `outwardAddressV4` is required and identifies the IPv4 listener interface.
- `outwardAddress` is required when the libwebsockets build enables IPv6.
- Bind app listeners only to interfaces reachable by their intended containers.

## Lifecycle and Startup State

The daemon waits until both `org.rdk.LifecycleManager` and
`org.rdk.AppManager` are activated. It subscribes to
`onAppLifecycleStateChanged` on LifecycleManager and calls
`AppManager.getLoadedApps` after startup to seed the active app instance.

The AppManager snapshot is parsed directly as an array of loaded app entries:

```json
[
  {
    "appId":"com.rdkcentral.refui",
    "appInstanceId":"4a7570c1-7495-469e-9042-8a1d99fae802",
    "lifecycleState":"APP_STATE_ACTIVE"
  }
]
```

Lifecycle updates may use `ACTIVE` or `APP_STATE_ACTIVE`; non-active updates
clear the active state only when they match the current app and instance.

## Security and Peer Enforcement

The ingress endpoint uses TLS but does not perform client-certificate
authentication. Loopback binding limits local exposure. The app egress
endpoint is plain WebSocket and can also be restricted at build time:

```sh
cmake -S . -B build -DSOFTMIC_ENFORCE_EGRESS_PEERS=ON
```

When enabled, the daemon:

- rejects app connections while no matching app is active;
- resolves the active app container through `/run/rdk/crun`;
- validates the incoming socket against the container PID and UID; and
- closes and evicts a connection if the active app instance changes.

Without this option, the listener is unauthenticated beyond reachability and
network binding. Bind private interfaces deliberately and do not expose app
ports beyond the local container network.

## TLS Certificate Setup

Generate a key and self-signed certificate outside the source tree:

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

Install the files at the configured paths. The systemd unit runs as `softmic`:

```sh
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

systemctl restart softmic-daemon.service
```

The certificate SAN must match the host used by controlMgr. Do not disable
certificate or hostname verification to work around a mismatch.

## Build and Run

Build the daemon:

```sh
cmake -S . -B build
cmake --build build --target softmic-daemon
```

Build the optional test application:

```sh
cmake -S . -B build -DSOFTMIC_BUILD_TEST_APP=ON
cmake --build build --target softmic-test-app
softmic-test-app 127.0.0.1 9881 /mic
```

Run manually:

```sh
THUNDER_ACCESS=127.0.0.1:9998 \
SOFTMIC_DEBUG=1 \
/usr/bin/softmic-daemon /etc/softmic/softmic.json
```

Set `SOFTMIC_DEBUG=1` or `true` to enable daemon debug messages. The systemd
unit can be overridden with:

```ini
[Service]
Environment=SOFTMIC_DEBUG=1
```

The systemd unit already sets `THUNDER_ACCESS=127.0.0.1:9998`. Override it in
a systemd drop-in if the device uses a different Thunder address.

## Larboard Environment

Larboard connects with:

```text
SB_SOFTMIC_URL=ws://<daemon-address>:<outwardPort>/mic
```

Set `SB_SOFTMIC_LOG_LEVEL` to `ERROR`, `WARNING`, `INFO`, or `DEBUG` to control
Larboard microphone-client logs. The default is `WARNING`. Larboard uses POSIX
sockets and has no additional WebSocket-library dependency.

## Sample BitBake Recipe

```bitbake
SUMMARY = "softmic-daemon PoC"
DESCRIPTION = "Stream raw Voice input audio to local application containers"
LICENSE = "CLOSED"

SRC_URI = "${CMF_GITHUB_ROOT}/feature-test-tools;${CMF_GITHUB_SRC_URI_SUFFIX}"
SRCREV = "${AUTOREV}"  <=== Replace with SHA
PV = "0.1.0"
PR = "r0"

S = "${WORKDIR}/git/feature-test-tools/softmic-daemon"

inherit cmake pkgconfig systemd useradd

USERADD_PACKAGES = "${PN}"
GROUPADD_PARAM:${PN} = "--system softmic"
USERADD_PARAM:${PN} = "--system --home-dir /nonexistent --no-create-home --shell /sbin/nologin --gid softmic softmic"
SYSTEMD_SERVICE:${PN} = "softmic-daemon.service"

DEPENDS += "openssl libwebsockets wpeframework"
RDEPENDS:${PN} += "openssl libwebsockets wpeframework"

EXTRA_OECMAKE += "-DCMAKE_BUILD_TYPE=Release -DSOFTMIC_BUILD_TEST_APP=ON"

FILES:${PN} += " /etc/* /lib/systemd/"
```
