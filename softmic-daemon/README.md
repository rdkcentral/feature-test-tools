# softmic-daemon PoC

This non-standard PoC streams raw microphone audio from controlMgr to one
application container over plain WebSockets. It is intended to unblock
application testing and community-stack certification work. It is not a
production voice transport.

## Architecture

The following diagram describes the component based architecture:

```mermaid
---
config:
  layout: elk
  elk:
    mergeEdges: true
    nodePlacementStrategy: LINEAR_SEGMENTS
---
flowchart LR
    %% Nodes
    AudioSrc["Audio Source (In)<br>[PTT]"]:::middleware
    CtrlMgr["ControlMgr"]:::middleware
    Router(("Voice Router")):::middleware
    VoiceSDK["Voice SDK"]:::nlp
    Softmic["softmic-daemon"]:::middleware
    YouTube["YouTube"]:::app
    VoiceCtrl["VoiceControl plugin"]:::middleware
    HomeApp["HomeApp"]:::app

    %% Audio Data Path (Solid)
    AudioSrc --> CtrlMgr --> Router --> Softmic --> YouTube

    %% Control & NLP Path (Dashed)
    HomeApp -.-> VoiceCtrl -.-> Router -.-> VoiceSDK

    %% Styling
    classDef middleware fill:#dae8fc,stroke:#6c8ebf,color:#000,rx:6,ry:6
    classDef app fill:#f8cecc,stroke:#b85450,color:#000,rx:6,ry:6
    classDef nlp fill:#fff2cc,stroke:#d6b656,color:#000,rx:6,ry:6

```

Runtime behavior:

```mermaid
%%{init: {
  "theme": "base",
  "themeVariables": {
    "background": "#FFFFFF",
    "mainBkg": "#FFFFFF",
    "primaryColor": "#E0E7FF",
    "primaryBorderColor": "#94A3B8",
    "primaryTextColor": "#1E293B",
    "lineColor": "#4A5568",
    "secondaryColor": "#FFFFFF",
    "tertiaryColor": "#FEF9C3",
    "actorBkg": "#E2E8F0",
    "actorBorder": "#94A3B8",
    "noteBkgColor": "#FEF9C3",
    "noteBorderColor": "#CA8A04"
  }
}}%%
sequenceDiagram
    actor User
    participant ControlMgr as controlMgr
    participant Softmic as softmic-daemon
    participant HomeApp
    participant VoicePlugin as VoiceControl Plugin
    participant LifecycleMgr as LifecycleManager / AppManager
    participant YouTube as YouTube (Container App)

    rect rgb(255, 255, 255)
        Note over Softmic,LifecycleMgr: Initialization & Listener Setup
        Softmic->>LifecycleMgr: Listen to lifecycleStateChanges<br/>(onAppLifecycleStateChanged)
        Softmic->>LifecycleMgr: Get AppState (getLoadedApps)
        Note over Softmic: Ingress WSS listener at 127.0.0.1:9880<br/>Egress WS listener at 127.0.0.1:9881
    end

    rect rgb(255, 255, 255)
        Note over HomeApp,YouTube: Voice Routing & App Launch
        HomeApp->>VoicePlugin: Configure voice routing
        VoicePlugin->>ControlMgr: Change voice routing to ingress endpoint<br/>(aowss://127.0.0.1:9880/)
        HomeApp->>LifecycleMgr: Launch YouTube
        LifecycleMgr->>YouTube: Launch App
        LifecycleMgr->>Softmic: App state ACTIVE (appId, appInstanceId)
    end

    rect rgb(255, 255, 255)
        Note over User,YouTube: Voice Session
        Note over Softmic: Ensures receiver PID validity<br/>(/run/rdk/crun -> /proc/<pid>/net/tcp)

        YouTube->>Softmic: WS client connect to egress 127.0.0.1:9881
        activate Softmic

        User->>YouTube: User holds MIC button
        User->>ControlMgr: Audio Capture
        ControlMgr->>Softmic: Push audio data to ingress port (WSS)
        Softmic->>YouTube: Push data to egress port / Read audio stream (WS)

        User->>YouTube: User releases MIC button<br/>(App stops audio stream reading)
        deactivate Softmic

        LifecycleMgr->>Softmic: App state NOT ACTIVE<br/>(Stops egress streaming & evicts stale instance)
    end
```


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
- `"enforceEgressPeers":true` in `softmic.json` configuration additionally rejects
  egress peers outside the active app container by checking the container PID and UID.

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
  "enforceEgressPeers":true,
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

- `enforceEgressPeers` shall be boolean which shall enable/disable the peer PID validation.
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
endpoint is plain WebSocket and can also be restricted by modifying
the `enforceEgressPeers` in configuration.

When enabled, the daemon:

- rejects app connections while no matching app is active;
- resolves the active app container through `/run/rdk/crun`;
- validates the incoming socket against the container PID and UID; and
- closes and evicts a connection if the active app instance changes.

Without this option, the listener is unauthenticated beyond reachability and
network binding. Bind private interfaces deliberately and do not expose app
ports beyond the local container network.

When `enforceEgressPeers` is enabled, softmic-daemon verifies that incoming WebSocket connections
on each application's egress port originate from the currently active container instance (`appInstanceId`)
before accepting the connection or streaming audio.

Because containerized applications communicate with the host over NAT/loopback (`127.0.0.1`)
without Unix domain socket mounts—and all containers currently run under the shared `ralf` UID (`30000`)
— peer verification isolates applications by their Linux network namespace (`netns`) rather than UID alone.

### Step by step Enforcement
1. Lifecycle & Snapshot Tracking:
 - softmic-daemon seeds initial state via `org.rdk.AppManager.1.getLoadedApps` and tracks
transitions via `org.rdk.LifecycleManager.1.onAppLifecycleStateChanged`.
 - Both `active_app_id` and `active_instance_id` are recorded whenever an application enters `ACTIVE` / `APP_STATE_ACTIVE`.
2. Container Identity Resolution (ResolveContainerIdentity):
 - Scans `/run/rdk/crun/*_<appId>_*/status` for a container whose `bundle` path contains the active `appInstanceId`.
 - Extracts the container's host init `pid` and reads its owner UID via `stat("/proc/<pid>")`.
3. Network Namespace Socket Check (VerifyContainerPeer):
 - Inspects `/proc/<pid>/net/tcp` for an `ESTABLISHED (st == 01)` socket whose remote address matches `127.0.0.1:<outward_port> (0100007F:<port_hex>)` and whose socket UID matches the container UID.
 - Rejects any connection from inactive apps, other containers, or host processes.
4. Instance Binding & Automatic Eviction:
 - Once verified, the connection is bound to `client_instance_id`.
 - Before queuing or writing any audio frame, softmic-daemon re-verifies `client_instance_id == active_instance_id`.
 - If a new instance of the same `appId` becomes `ACTIVE` or the active app changes, MarkSyncPending flags `close_client = true` and disconnects the stale instance immediately.

## One-time TLS Certificate Setup

Control manager by default uses TLS enabled connections over websocket for audio streaming.
Generate a key and self-signed certificate outside the source tree(on device) one time:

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

## One-time runtime user creation for daemon service

softmic-daemon service runs as a non-root mode. Following command execution on device helps to create the required user and permissions
if it is not configured at image build-time.
```sh
addgroup -S softmic
adduser -S -D -H -G softmic -s /sbin/nologin softmic

chown root:softmic /etc/softmic /etc/softmic/server.key
chmod 0750 /etc/softmic
chmod 0640 /etc/softmic/server.key

systemctl restart softmic-daemon.service
```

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

### Using the test app

| Mode | CMake Flag | Behavior |
| -- | -- | -- |
| Development / Host Testing | `-DSOFTMIC_BUILD_TEST_APP=ON` and `enforceEgressPeers` disabled in configuration | Allows local host tools (softmic-test-app) to connect to `127.0.0.1:<port>` without a crun container. |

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
PV = "0.0.1"
PR = "r0"

S = "${WORKDIR}/git/softmic-daemon"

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
